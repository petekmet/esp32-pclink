#include "sio.h"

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

static void IRAM_ATTR cmd_isr(void *arg)
{
    BaseType_t woken = pdFALSE;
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

void sio_init(const sio_pins_t *pins)
{
    s_pins = *pins;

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

    gpio_config_t cmd = {
        .pin_bit_mask = 1ULL << s_pins.cmd,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .intr_type = GPIO_INTR_NEGEDGE,
    };
    ESP_ERROR_CHECK(gpio_config(&cmd));

    hold_released(s_pins.proc);
    hold_released(s_pins.intr);
    hold_released(s_pins.cki);

    if (s_pins.led != GPIO_NUM_NC) {
        gpio_config_t io = {.pin_bit_mask = 1ULL << s_pins.led, .mode = GPIO_MODE_OUTPUT};
        gpio_config(&io);
        led(false);
    }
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
        ESP_LOGD(TAG, "short command frame (%d bytes)", n);
        return false;
    }
    if (!wait_cmd_released()) {
        ESP_LOGD(TAG, "COMMAND stuck low");
        return false;
    }
    if (checksum(frame, 4) != frame[4]) {
        ESP_LOGD(TAG, "command checksum mismatch");
        return false;
    }

    cmd->device = frame[0];
    cmd->command = frame[1];
    cmd->aux1 = frame[2];
    cmd->aux2 = frame[3];
    return true;
}

void sio_run(uint8_t device, sio_handler_t handler)
{
    s_task = xTaskGetCurrentTaskHandle();
    ESP_ERROR_CHECK(gpio_install_isr_service(ESP_INTR_FLAG_IRAM));
    ESP_ERROR_CHECK(gpio_isr_handler_add(s_pins.cmd, cmd_isr, NULL));

    ESP_LOGI(TAG, "listening for device $%02X at %d baud", device, SIO_BAUD);

    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (gpio_get_level(s_pins.cmd) != 0)
            continue;

        // Anything before the command frame is noise from other devices' traffic
        uart_flush_input(SIO_UART);

        sio_cmd_t cmd;
        if (!read_command(&cmd) || cmd.device != device)
            continue;

        ESP_LOGD(TAG, "cmd %02X %c aux %02X %02X", cmd.device, cmd.command, cmd.aux1, cmd.aux2);
        led(true);
        handler(&cmd);
        led(false);
    }
}

static void put(uint8_t b)
{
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
        ESP_LOGD(TAG, "data frame: got %d of %u bytes", n, (unsigned)len);
        return false;
    }
    uint8_t chk;
    if (uart_read_bytes(SIO_UART, &chk, 1, pdMS_TO_TICKS(50)) != 1)
        return false;
    return chk == checksum(data, len);
}

uint8_t sio_speed_index(void)
{
    return SIO_STANDARD_INDEX;
}
