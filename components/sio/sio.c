#include "sio.h"

#include <stdarg.h>
#include <stdio.h>

#include "driver/uart.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define SIO_UART UART_NUM_2
#define SIO_BAUD 19200
#define SIO_RX_BUF 2048

// POKEY divisor for ~19200 baud; '?' reports this, so the Atari stays at standard speed
#define SIO_STANDARD_INDEX 0x28

#define DELAY_T2_US 100     // COMMAND high to ACK
#define DELAY_T5_US 250     // ACK to COMPLETE
#define CMD_FRAME_TIMEOUT_MS 20
#define CMD_RELEASE_TIMEOUT_US 5000

static const char *TAG = "sio";

static sio_pins_t s_pins;
static TaskHandle_t s_task;

// Per-command trace, printed after the reply so logging can't upset SIO timing
static char s_trace[256];
static size_t s_trace_len;
static int64_t s_t0;

void sio_trace(const char *fmt, ...)
{
    if (s_trace_len >= sizeof(s_trace) - 1)
        return;
    int n = snprintf(s_trace + s_trace_len, sizeof(s_trace) - s_trace_len, " %lld:",
                     (long long)(esp_timer_get_time() - s_t0));
    if (n > 0)
        s_trace_len += n;
    if (s_trace_len >= sizeof(s_trace) - 1)
        return;
    va_list ap;
    va_start(ap, fmt);
    n = vsnprintf(s_trace + s_trace_len, sizeof(s_trace) - s_trace_len, fmt, ap);
    va_end(ap);
    if (n > 0)
        s_trace_len += n;
    if (s_trace_len > sizeof(s_trace) - 1)
        s_trace_len = sizeof(s_trace) - 1;
}

static uint8_t checksum(const uint8_t *buf, size_t len)
{
    unsigned sum = 0;
    for (size_t i = 0; i < len; i++) {
        sum += buf[i];
        sum = (sum >> 8) + (sum & 0xff);
    }
    return (uint8_t)sum;
}

static void led(bool on)
{
    if (s_pins.led != GPIO_NUM_NC)
        gpio_set_level(s_pins.led, on ? 0 : 1);
}

static volatile uint32_t s_cmd_edges;
static volatile bool s_busy;
static volatile int64_t s_last_end; // when the last handled command finished

static void IRAM_ATTR cmd_isr(void *arg)
{
    BaseType_t woken = pdFALSE;
    s_cmd_edges++;
    vTaskNotifyGiveFromISR(s_task, &woken);
    portYIELD_FROM_ISR(woken);
}

static void hold_released(gpio_num_t pin)
{
    if (pin == GPIO_NUM_NC)
        return;
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << pin,
        .mode = GPIO_MODE_OUTPUT_OD,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&io);
    gpio_set_level(pin, 1);
}

static volatile bool s_proceed;

static void proceed_init(void)
{
    if (s_pins.proc == GPIO_NUM_NC)
        return;
    if (!s_pins.proc_invert) {
        hold_released(s_pins.proc); // open drain, released
        return;
    }
    // Set the level first so the NPN never turns on while the pin is configured;
    // the board's base pull-down keeps it off before this runs
    gpio_set_level(s_pins.proc, 0);
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << s_pins.proc,
        .mode = GPIO_MODE_OUTPUT,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
    };
    gpio_config(&io);
    gpio_set_level(s_pins.proc, 0);
    ESP_LOGI(TAG, "PROCEED on GPIO%d (inverted, push-pull)", s_pins.proc);
}

void sio_proceed(bool asserted)
{
    if (s_pins.proc == GPIO_NUM_NC)
        return;
    s_proceed = asserted;
    // Inverted: high turns the NPN on (line low). Direct: low pulls the line.
    gpio_set_level(s_pins.proc, s_pins.proc_invert ? asserted : !asserted);
}

bool sio_proceed_asserted(void)
{
    return s_proceed;
}

void sio_init(const sio_pins_t *pins)
{
    s_pins = *pins;

    gpio_config_t cmd = {
        .pin_bit_mask = 1ULL << s_pins.cmd,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .intr_type = GPIO_INTR_NEGEDGE,
    };
    ESP_ERROR_CHECK(gpio_config(&cmd));

    proceed_init();
    hold_released(s_pins.intr);
    hold_released(s_pins.cki);

    if (s_pins.led != GPIO_NUM_NC) {
        gpio_config_t io = {.pin_bit_mask = 1ULL << s_pins.led, .mode = GPIO_MODE_OUTPUT};
        gpio_config(&io);
        led(false);
    }
}

static volatile bool s_uart_ready;

// Installed from the SIO task, so the UART interrupt runs on the SIO core and
// not on core 0 next to WiFi, USB and the display
static void uart_setup(void)
{
    uart_config_t cfg = {
        .baud_rate = SIO_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_ERROR_CHECK(uart_driver_install(SIO_UART, SIO_RX_BUF, 0, 0, NULL, 0));
    ESP_ERROR_CHECK(uart_param_config(SIO_UART, &cfg));
    ESP_ERROR_CHECK(uart_set_pin(SIO_UART, s_pins.tx, s_pins.rx, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));
    // With an NPN between TX and DATA IN, a high pin pulls the line low, so TX is
    // inverted: idle (mark) leaves the transistor off and DATA IN released
    if (s_pins.tx_invert)
        ESP_ERROR_CHECK(uart_set_line_inverse(SIO_UART, UART_SIGNAL_TXD_INV));
    // Hand received bytes to the driver after 2 idle symbols, not the default 10,
    // so the command frame is read well inside the ACK deadline
    ESP_ERROR_CHECK(uart_set_rx_timeout(SIO_UART, 2));
    s_uart_ready = true;
}

static bool wait_cmd_released(void)
{
    int64_t start = esp_timer_get_time();
    while (gpio_get_level(s_pins.cmd) == 0) {
        if (esp_timer_get_time() - start > CMD_RELEASE_TIMEOUT_US)
            return false;
        esp_rom_delay_us(10);
    }
    return true;
}

static bool read_command(sio_cmd_t *cmd)
{
    uint8_t frame[5];

    int n = uart_read_bytes(SIO_UART, frame, sizeof(frame), pdMS_TO_TICKS(CMD_FRAME_TIMEOUT_MS));
    if (n != sizeof(frame)) {
        ESP_LOGW(TAG, "short command frame (%d bytes)", n);
        return false;
    }
    sio_trace("frame");
    if (!wait_cmd_released()) {
        ESP_LOGW(TAG, "COMMAND stuck low");
        return false;
    }
    sio_trace("cmd-hi");
    if (checksum(frame, 4) != frame[4]) {
        ESP_LOGW(TAG, "command checksum mismatch: %02X %02X %02X %02X %02X",
                 frame[0], frame[1], frame[2], frame[3], frame[4]);
        return false;
    }

    cmd->device = frame[0];
    cmd->command = frame[1];
    cmd->aux1 = frame[2];
    cmd->aux2 = frame[3];
    return true;
}

void sio_run(const sio_device_t *devices, size_t count)
{
    s_task = xTaskGetCurrentTaskHandle();
    uart_setup();
    ESP_ERROR_CHECK(gpio_install_isr_service(ESP_INTR_FLAG_IRAM));
    ESP_ERROR_CHECK(gpio_isr_handler_add(s_pins.cmd, cmd_isr, NULL));

    for (size_t i = 0; i < count; i++)
        ESP_LOGI(TAG, "listening for device $%02X at %d baud (TX %s)", devices[i].device, SIO_BAUD,
                 s_pins.tx_invert ? "inverted" : "normal");

    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (gpio_get_level(s_pins.cmd) != 0) {
            ESP_LOGW(TAG, "COMMAND already high when the task woke");
            continue;
        }

        s_t0 = esp_timer_get_time();
        s_trace_len = 0;
        s_trace[0] = 0;

        // Anything before the command frame is noise from other devices' traffic
        uart_flush_input(SIO_UART);

        sio_cmd_t cmd;
        if (!read_command(&cmd))
            continue;
        const sio_device_t *dev = NULL;
        for (size_t i = 0; i < count && dev == NULL; i++)
            if (devices[i].device == cmd.device && (devices[i].enabled == NULL || devices[i].enabled()))
                dev = &devices[i];
        if (dev == NULL) {
            ESP_LOGD(TAG, "ignored device $%02X cmd %02X", cmd.device, cmd.command);
            continue;
        }

        led(true);
        s_busy = true;
        dev->handler(&cmd);
        s_last_end = esp_timer_get_time();
        s_busy = false;
        led(false);
        ESP_LOGI(TAG, "$%02X '%c' aux %02X %02X:%s", cmd.device, cmd.command, cmd.aux1, cmd.aux2, s_trace);
    }
}

static void put(uint8_t b)
{
    sio_trace("%c", b);
    uart_write_bytes(SIO_UART, &b, 1);
    uart_wait_tx_done(SIO_UART, pdMS_TO_TICKS(100));
}

void sio_ack(void)
{
    esp_rom_delay_us(DELAY_T2_US);
    put('A');
}

void sio_nak(void)
{
    esp_rom_delay_us(DELAY_T2_US);
    put('N');
}

void sio_complete(void)
{
    esp_rom_delay_us(DELAY_T5_US);
    put('C');
}

void sio_error(void)
{
    esp_rom_delay_us(DELAY_T5_US);
    put('E');
}

void sio_data_ack(void)
{
    put('A');
}

void sio_data_nak(void)
{
    put('N');
}

void sio_send_frame(const uint8_t *data, size_t len)
{
    uint8_t chk = checksum(data, len);
    sio_trace("tx%u", (unsigned)len);
    uart_write_bytes(SIO_UART, data, len);
    uart_write_bytes(SIO_UART, &chk, 1);
    // ~0.52 ms per byte at 19200 baud, plus slack
    uart_wait_tx_done(SIO_UART, pdMS_TO_TICKS(len + 100));
}

bool sio_recv_frame(uint8_t *data, size_t len)
{
    TickType_t timeout = pdMS_TO_TICKS(len + 200);
    int n = uart_read_bytes(SIO_UART, data, len, timeout);
    if (n != (int)len) {
        sio_trace("rx%d/%u", n, (unsigned)len);
        return false;
    }
    uint8_t chk;
    if (uart_read_bytes(SIO_UART, &chk, 1, pdMS_TO_TICKS(50)) != 1) {
        sio_trace("rx-nochk");
        return false;
    }
    bool ok = chk == checksum(data, len);
    sio_trace("rx%u%s", (unsigned)len, ok ? "" : "-badchk");
    return ok;
}

const char *sio_busy_trace(int64_t *busy_us)
{
    if (!s_busy)
        return NULL;
    *busy_us = esp_timer_get_time() - s_t0;
    return s_trace;
}

void sio_line_stats(uint32_t *cmd_edges, size_t *rx_pending, int *cmd_level, int *rx_level)
{
    *cmd_edges = s_cmd_edges;
    *rx_pending = 0;
    if (s_uart_ready)
        uart_get_buffered_data_len(SIO_UART, rx_pending);
    *cmd_level = gpio_get_level(s_pins.cmd);
    *rx_level = gpio_get_level(s_pins.rx);
}

int64_t sio_idle_us(void)
{
    if (s_busy)
        return 0;
    return esp_timer_get_time() - s_last_end;
}

uint8_t sio_speed_index(void)
{
    return SIO_STANDARD_INDEX;
}
