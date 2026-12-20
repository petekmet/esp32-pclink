/*
 * PCLINK for the ESP32-S3 carrier: serves a USB flash stick (or an SD card)
 * to SpartaDOS X as PCL1: over SIO ($6F), and the same volumes to the
 * pclink-ng H: handler as H1: ($6E), which it can also boot as D1:.
 */
#include <string.h>
#include "driver/gpio.h"
#include "esp_log.h"
#include "ng.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "oled.h"
#include "pclink.h"
#include "sio.h"
#if CONFIG_PCL_STORAGE_USB
#include "ufidisk.h"
#include "usbdisk.h"
#else
#include "sdcard.h"
#endif

#define CARD_POLL_MS 2000

static const char *TAG = "main";

static void storage_led(bool on)
{
    if (CONFIG_PCL_PIN_LED_SD >= 0)
        gpio_set_level(CONFIG_PCL_PIN_LED_SD, on ? 0 : 1);
}

// Units are handed out as devices mount: the first one is PCL1:, the next
// PCL2:. A unit is freed when its device goes away and reused by the next.
#define UNITS 2
static const char *s_unit_mount[UNITS + 1]; // [1..UNITS], NULL = free

static const char *unit_name(const char *mount_point)
{
    if (mount_point == NULL)
        return "-";
    return strcmp(mount_point, "/fd") == 0 ? "floppy" : strcmp(mount_point, "/usb") == 0 ? "stick" : "sd";
}

static void show_units(void)
{
    oled_line(1, "A:%s B:%s", unit_name(s_unit_mount[1]), unit_name(s_unit_mount[2]));
}

static void show_boot(void)
{
    oled_line(0, "PCL+NG D1:%s", !ng_boot_setting() ? "off" : ng_boot_image_present() ? "on" : "no img");
}

// A volume to look for a new hng.boot / menu.xex on, done off the USB task
static const char *volatile s_update_from;

static void storage_changed(bool mounted, const char *mount_point)
{
    int unit = 0;
    for (int u = 1; u <= UNITS; u++) {
        if (mounted ? s_unit_mount[u] == NULL : (s_unit_mount[u] && strcmp(s_unit_mount[u], mount_point) == 0)) {
            unit = u;
            break;
        }
    }
    if (unit == 0) {
        if (mounted)
            ESP_LOGW(TAG, "no free PCL unit for %s", mount_point);
        return;
    }
    // set/reset_link take the PCLINK lock themselves, so a running SIO command finishes first
    if (mounted) {
        pclink_set_link(unit, mount_point);
        ng_set_unit(unit, mount_point);
        if (strcmp(mount_point, "/fd") != 0)
            s_update_from = mount_point;
    } else {
        pclink_reset_link(unit);
        ng_reset_unit(unit);
    }
    s_unit_mount[unit] = mounted ? mount_point : NULL;
    storage_led(s_unit_mount[1] || s_unit_mount[2]);
    show_units();
    ESP_LOGI(TAG, "PCL%d: %s", unit, mounted ? mount_point : "unlinked");
}

#if CONFIG_PCL_STORAGE_SD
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
                storage_changed(true, SDCARD_MOUNT_POINT);
            }
        } else if (!card_answers()) {
            ESP_LOGW(TAG, "SD card stopped answering");
            storage_changed(false, SDCARD_MOUNT_POINT);
            sdcard_unmount();
        }
        vTaskDelay(pdMS_TO_TICKS(CARD_POLL_MS));
    }
}
#endif

static int atari_on(void)
{
    if (CONFIG_PCL_PIN_ATARI_SENSE < 0)
        return -1;
    return gpio_get_level(CONFIG_PCL_PIN_ATARI_SENSE);
}

// Prints SIO line activity, to tell wiring faults from protocol ones, and
// keeps the display's Atari and SIO lines current
static void line_task(void *arg)
{
    uint32_t last = 0;
    int last_atari = -2;
    for (int tick = 0;; tick++) {
        uint32_t edges;
        size_t rx;
        int cmd, data;
        sio_line_stats(&edges, &rx, &cmd, &data);
        int atari = atari_on();

        if (atari != last_atari) {
            ESP_LOGI(TAG, "Atari %s", atari < 0 ? "sense not fitted" : atari ? "on" : "off");
            last_atari = atari;
#if CONFIG_PCL_STORAGE_USB
            ufidisk_set_quiet(atari == 0);
#endif
        }
        // Once a second while the lines move, every 10 s when idle
        if (edges != last || tick % 10 == 0)
            ESP_LOGI(TAG, "lines: COMMAND edges %lu (+%lu), RX pending %u, COMMAND=%d DATA OUT=%d",
                     (unsigned long)edges, (unsigned long)(edges - last), (unsigned)rx, cmd, data);
        oled_line(2, "Atari %s", atari < 0 ? "?" : atari ? "on" : "off");
        oled_line(3, "SIO cmds %lu", (unsigned long)edges);
        last = edges;

        const char *update = s_update_from;
        if (update) {
            s_update_from = NULL;
            ng_files_update_from(update);
            show_boot();
        }

        int64_t busy;
        const char *t = sio_busy_trace(&busy);
        if (t)
            ESP_LOGW(TAG, "handler busy for %lld ms:%s", (long long)(busy / 1000), t);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

// The BOOT button turns the D1: boot of the H: handler on and off
static void button_task(void *arg)
{
    int last = 1;
    for (;;) {
        int level = gpio_get_level(CONFIG_PCL_PIN_BOOT_BUTTON);
        if (level == 0 && last == 1) {
            ng_boot_set(!ng_boot_setting());
            show_boot();
        }
        last = level;
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

static void sio_task(void *arg)
{
    static const sio_device_t devices[] = {
        {PCLINK_CDEVIC, pclink_handle, NULL},
        {NG_DEVICE, ng_handle, NULL},
        {NG_DISK1, ng_boot_handle, ng_boot_enabled},
    };
    sio_run(devices, sizeof(devices) / sizeof(devices[0]));
}

void app_main(void)
{
#if CONFIG_PCL_PIN_LED_SD >= 0
    gpio_config_t led = {.pin_bit_mask = 1ULL << CONFIG_PCL_PIN_LED_SD, .mode = GPIO_MODE_OUTPUT};
    gpio_config(&led);
#endif
    storage_led(false);

#if CONFIG_PCL_PIN_ATARI_SENSE >= 0
    // The divider pulls it to GND when the Atari is off or unplugged
    gpio_config_t sense = {.pin_bit_mask = 1ULL << CONFIG_PCL_PIN_ATARI_SENSE, .mode = GPIO_MODE_INPUT};
    gpio_config(&sense);
#endif

    esp_err_t nvs = nvs_flash_init();
    if (nvs == ESP_ERR_NVS_NO_FREE_PAGES || nvs == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }

    pclink_init();
    ng_init();
    ng_files_init();

    if (oled_init(CONFIG_PCL_PIN_OLED_SDA, CONFIG_PCL_PIN_OLED_SCL) == ESP_OK) {
        show_boot();
        show_units();
    }

    sio_pins_t sio = {
        .tx = CONFIG_PCL_PIN_SIO_TX,
        .rx = CONFIG_PCL_PIN_SIO_RX,
        .cmd = CONFIG_PCL_PIN_SIO_CMD,
        .proc = CONFIG_PCL_PIN_SIO_PROC,
        .intr = CONFIG_PCL_PIN_SIO_INT,
        .cki = CONFIG_PCL_PIN_SIO_CKI,
        .led = CONFIG_PCL_PIN_LED_SIO,
#if CONFIG_PCL_SIO_TX_INVERT
        .tx_invert = true,
#endif
    };
    sio_init(&sio);

#if CONFIG_PCL_STORAGE_USB
    ESP_ERROR_CHECK(usbdisk_init(storage_changed));
    ESP_ERROR_CHECK(ufidisk_init(storage_changed));
#else
    sdcard_pins_t sd = {
        .miso = CONFIG_PCL_PIN_SD_MISO,
        .mosi = CONFIG_PCL_PIN_SD_MOSI,
        .sck = CONFIG_PCL_PIN_SD_SCK,
        .cs = CONFIG_PCL_PIN_SD_CS,
    };
    ESP_ERROR_CHECK(sdcard_init(&sd));
    xTaskCreatePinnedToCore(card_task, "card", 4096, NULL, 5, NULL, 0);
#endif

    xTaskCreatePinnedToCore(line_task, "lines", 4096, NULL, 3, NULL, 0);
#if CONFIG_PCL_PIN_BOOT_BUTTON >= 0
    gpio_config_t button = {
        .pin_bit_mask = 1ULL << CONFIG_PCL_PIN_BOOT_BUTTON,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&button);
    xTaskCreatePinnedToCore(button_task, "button", 2048, NULL, 3, NULL, 0);
#endif
    // SIO has hard response deadlines, so it gets the other core and a higher priority
    xTaskCreatePinnedToCore(sio_task, "sio", 8192, NULL, 10, NULL, 1);
}
