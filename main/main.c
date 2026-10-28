/*
 * PCLINK for the atari-franken FujiNet board: serves the SD card to
 * SpartaDOS X as PCL1: over SIO.
 */
#include "driver/gpio.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "pclink.h"
#include "sdcard.h"
#include "sio.h"

#define CARD_POLL_MS 2000

static const char *TAG = "main";

static void sd_led(bool on)
{
    gpio_set_level(CONFIG_PCL_PIN_LED_SD, on ? 0 : 1);
}

// The probe shares the SPI bus with file I/O, so it waits for any SIO command to finish
static bool card_answers(void)
{
    pclink_lock();
    bool ok = sdcard_present();
    pclink_unlock();
    return ok;
}

// Mounts the card when it shows up and drops PCL1: when it goes away.
static void card_task(void *arg)
{
    for (;;) {
        if (!sdcard_is_mounted()) {
            if (sdcard_mount() == ESP_OK) {
                sdcard_benchmark();
                pclink_set_link(1, SDCARD_MOUNT_POINT);
                sd_led(true);
            }
        } else if (!card_answers()) {
            ESP_LOGW(TAG, "SD card stopped answering");
            pclink_reset_link(1);
            sdcard_unmount();
            sd_led(false);
        }
        vTaskDelay(pdMS_TO_TICKS(CARD_POLL_MS));
    }
}

// Prints SIO line activity once a second, to tell wiring faults from protocol ones
static void line_task(void *arg)
{
    uint32_t last = 0;
    for (;;) {
        uint32_t edges;
        size_t rx;
        int cmd, data;
        sio_line_stats(&edges, &rx, &cmd, &data);
        ESP_LOGI(TAG, "lines: COMMAND edges %lu (+%lu), RX pending %u, COMMAND=%d DATA OUT=%d",
                 (unsigned long)edges, (unsigned long)(edges - last), (unsigned)rx, cmd, data);
        last = edges;
        int64_t busy;
        const char *t = sio_busy_trace(&busy);
        if (t)
            ESP_LOGW(TAG, "handler busy for %lld ms:%s", (long long)(busy / 1000), t);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

static void sio_task(void *arg)
{
    sio_run(PCLINK_CDEVIC, pclink_handle);
}

void app_main(void)
{
    gpio_config_t led = {.pin_bit_mask = 1ULL << CONFIG_PCL_PIN_LED_SD, .mode = GPIO_MODE_OUTPUT};
    gpio_config(&led);
    sd_led(false);

    pclink_init();

    sdcard_pins_t sd = {
        .miso = CONFIG_PCL_PIN_SD_MISO,
        .mosi = CONFIG_PCL_PIN_SD_MOSI,
        .sck = CONFIG_PCL_PIN_SD_SCK,
        .cs = CONFIG_PCL_PIN_SD_CS,
    };
    ESP_ERROR_CHECK(sdcard_init(&sd));

    sio_pins_t sio = {
        .tx = CONFIG_PCL_PIN_SIO_TX,
        .rx = CONFIG_PCL_PIN_SIO_RX,
        .cmd = CONFIG_PCL_PIN_SIO_CMD,
        .proc = CONFIG_PCL_PIN_SIO_PROC,
        .intr = CONFIG_PCL_PIN_SIO_INT,
        .cki = CONFIG_PCL_PIN_SIO_CKI,
        .led = CONFIG_PCL_PIN_LED_SIO,
    };
    sio_init(&sio);

    xTaskCreatePinnedToCore(line_task, "lines", 3072, NULL, 3, NULL, 0);
    xTaskCreatePinnedToCore(card_task, "card", 4096, NULL, 5, NULL, 0);
    // SIO has hard response deadlines, so it gets the other core and a higher priority
    xTaskCreatePinnedToCore(sio_task, "sio", 8192, NULL, 10, NULL, 1);
}
