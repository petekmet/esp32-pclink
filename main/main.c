/*
 * PCLINK for the ESP32-S3 carrier: serves a USB flash stick (or an SD card)
 * to SpartaDOS X as PCL1: over SIO ($6F), and the same volumes to the
 * pclink-ng H: handler as H1: ($6E), which it can also boot as D1:.
 * With WiFi set up, it also keeps the time from the internet, serves it as an
 * APE clock ($45) and answers FujiNet's network setup commands ($70).
 */
#include <string.h>
#include <strings.h>
#include <time.h>
#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_system.h"
#include "fujinet.h"
#include "netwifi.h"
#include "ng.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "oled.h"
#include "pclink.h"
#include "sio.h"
#include "status.h"
#include "webui.h"
#if CONFIG_PCL_STORAGE_USB
#include "ufidisk.h"
#include "usbdisk.h"
#else
#include "sdcard.h"
#endif

#define CARD_POLL_MS 2000
// Written files are committed to the disk once SIO has been quiet this long,
// so a burst of writes isn't slowed down and a pulled device loses little
#define SYNC_IDLE_US (2 * 1000 * 1000)

static const char *TAG = "main";

/*
 * Resets the board did to itself (a crash, a watchdog, a brownout), counted in
 * RTC memory across them. After two in a row WiFi is not started, so SIO, the
 * disks and the display keep working whatever WiFi does. A power cycle or a
 * minute up clears the count; a changed WIFI.TXT starts WiFi anyway.
 */
#define RESET_MAGIC 0x5043524Cu
#define RESETS_HOLD_WIFI 2
#define STABLE_AFTER_S 60
static RTC_NOINIT_ATTR uint32_t s_reset_magic, s_bad_resets;
static const char *s_reset_text; // what reset the board, NULL after a normal start

static bool count_resets(void)
{
    esp_reset_reason_t r = esp_reset_reason();
    switch (r) {
        case ESP_RST_PANIC:
            s_reset_text = "crash";
            break;
        case ESP_RST_INT_WDT:
        case ESP_RST_TASK_WDT:
        case ESP_RST_WDT:
            s_reset_text = "watchdog";
            break;
        case ESP_RST_BROWNOUT:
            s_reset_text = "brownout";
            break;
        default:
            s_reset_text = NULL;
    }
    if (s_reset_magic != RESET_MAGIC || s_reset_text == NULL) {
        s_reset_magic = RESET_MAGIC;
        s_bad_resets = 0;
    }
    if (s_reset_text) {
        s_bad_resets++;
        ESP_LOGW(TAG, "reset by %s (%lu in a row)", s_reset_text, (unsigned long)s_bad_resets);
    }
    return s_bad_resets < RESETS_HOLD_WIFI;
}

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

// A volume to look for a new hng.boot / menu.xex on, done off the USB task
static const char *volatile s_update_from;
// Volumes to look for a WIFI.TXT on, by unit
static const char *volatile s_wifi_from[UNITS + 1];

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
    if (!mounted)
        webui_volume_changed(false, mount_point, unit); // closes a web transfer to it first
    if (mounted) {
        pclink_set_link(unit, mount_point);
        ng_set_unit(unit, mount_point);
        s_wifi_from[unit] = mount_point;
        if (strcmp(mount_point, "/fd") != 0)
            s_update_from = mount_point;
    } else {
        pclink_reset_link(unit);
        ng_reset_unit(unit);
    }
    s_unit_mount[unit] = mounted ? mount_point : NULL;
    if (mounted)
        webui_volume_changed(true, mount_point, unit);
    storage_led(s_unit_mount[1] || s_unit_mount[2]);
    ESP_LOGI(TAG, "PCL%d: %s", unit, mounted ? mount_point : "unlinked");
}

// A WIFI.TXT saved to the root of a disk from the web page is read like one saved through H:
static void web_file_written(const char *path)
{
    const char *name = strrchr(path, '/');
    if (name == NULL || strcasecmp(name + 1, NETWIFI_CONFIG_FILE) != 0)
        return;
    for (int u = 1; u <= UNITS; u++) {
        const char *m = s_unit_mount[u];
        if (m && strlen(m) == (size_t)(name - path) && strncmp(path, m, name - path) == 0)
            s_wifi_from[u] = m;
    }
}

// Before a restart into new firmware, what the Atari wrote goes to the disks
static void web_before_restart(void)
{
    pclink_sync();
    ng_sync();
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

// Prints SIO line activity, to tell wiring faults from protocol ones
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
        last = edges;

        const char *update = s_update_from;
        if (update) {
            s_update_from = NULL;
            ng_files_update_from(update);
        }

        if (sio_idle_us() >= SYNC_IDLE_US) {
            pclink_sync();
            ng_sync();
            // WIFI.TXT is read when its disk mounts, and after a file is saved
            // through H: there, so it can be written from BASIC. Both wait for SIO to be idle.
            uint32_t written = ng_take_written_units();
            for (int u = 1; u <= UNITS; u++) {
                const char *wifi = s_wifi_from[u];
                if (wifi == NULL && (written & (1u << u)))
                    wifi = s_unit_mount[u];
                if (wifi) {
                    s_wifi_from[u] = NULL;
                    netwifi_config_from(wifi);
                }
            }
        }

        webui_tick();
        if (tick == STABLE_AFTER_S)
            s_bad_resets = 0;

        int64_t busy;
        const char *t = sio_busy_trace(&busy);
        if (t)
            ESP_LOGW(TAG, "handler busy for %lld ms:%s", (long long)(busy / 1000), t);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

/*
 * The 128x64 display, 16 x 8 characters:
 *   0  PCL+NG D1:on       title, inverse; D1: boot of the H: handler
 *   1  1:stick 2:floppy   what each unit (PCL1:/H1:, PCL2:/H2:) serves,
 *                         and for 2 s in 8 the web page's IP address
 *   2  Atari on  14:05    Atari power, and the time once WiFi has set it
 *                         (SIO commands seen until then, or WiFi's state)
 *   3  H1   READ    OK    unit, last operation and its result
 *   4  GAMES/LEMMINGS.    the file or folder it was about,
 *   5  XEX                over two lines, the end kept when longer
 *   6  pos 12544/40960    position and length in the open file
 *   7  [#####.....]       the same as a bar
 */
// One line when it fits, else the folder above the name, else the end of it over both lines
static void show_file(const char *name)
{
    size_t n = strlen(name);
    if (n <= OLED_COLS) {
        oled_line(4, false, "%s", name);
        oled_line(5, false, "%s", "");
        return;
    }
    const char *base = name + n;
    while (base > name && base[-1] != '/' && base[-1] != '>' && base[-1] != '\\' && base[-1] != ':')
        base--;
    size_t dir = base - name, len = n - dir;
    if (len <= OLED_COLS && dir > 0) {
        if (dir <= OLED_COLS)
            oled_line(4, false, "%.*s", (int)dir, name);
        else
            oled_line(4, false, "..%.*s", OLED_COLS - 2, base - (OLED_COLS - 2));
        oled_line(5, false, "%s", base);
        return;
    }
    char text[2 * OLED_COLS + 1];
    if (n <= 2 * OLED_COLS)
        strlcpy(text, name, sizeof(text));
    else
        snprintf(text, sizeof(text), "..%s", name + n - (2 * OLED_COLS - 2));
    oled_line(4, false, "%.16s", text);
    oled_line(5, false, "%s", strlen(text) > OLED_COLS ? text + OLED_COLS : "");
}

static void display_task(void *arg)
{
    for (unsigned tick = 0;; tick++) {
        oled_line(0, true, "PCL+NG D1:%-6s", !ng_boot_setting() ? "off" : ng_boot_image_present() ? "on" : "no img");
        // Every 8 s, the web page's address for 2 s
        char ip[16];
        strlcpy(ip, webui_address(), sizeof(ip));
        if (ip[0] && tick % 40 >= 30)
            oled_line(1, false, "%s", ip);
        else
            oled_line(1, false, "1:%-6s2:%s", unit_name(s_unit_mount[1]), unit_name(s_unit_mount[2]));

        uint32_t edges;
        size_t rx;
        int cmd, data;
        sio_line_stats(&edges, &rx, &cmd, &data);
        int atari = atari_on();
        const char *power = atari < 0 ? "?" : atari ? "on" : "off";
        netwifi_state_t wifi = netwifi_state();
        if (netwifi_time_valid()) {
            time_t now = time(NULL);
            struct tm tm;
            localtime_r(&now, &tm);
            oled_line(2, false, "Atari %-3s  %02d:%02d", power, tm.tm_hour, tm.tm_min);
        } else if (wifi == NETWIFI_HELD) {
            oled_line(2, false, "Atari %-3s %6s", power, "nowifi");
        } else if (netwifi_problem() != NETWIFI_OK) {
            netwifi_problem_t p = netwifi_problem();
            oled_line(2, false, "Atari %-3s %6s", power,
                      p == NETWIFI_PASSWORD ? "pass?" : p == NETWIFI_NO_NETWORK ? "no net" : "wifi!");
        } else if (wifi == NETWIFI_CONNECTING || wifi == NETWIFI_CONNECTED) {
            oled_line(2, false, "Atari %-3s %6s", power, wifi == NETWIFI_CONNECTED ? "time.." : "wifi..");
        } else {
            oled_line(2, false, "Atari %-3s %6lu", power, (unsigned long)(edges % 1000000));
        }

        status_t st;
        status_get(&st);
        if (st.seq == 0) {
            // After a reset the board did to itself, what it was, for a while
            netwifi_problem_t p = netwifi_problem();
            if (p != NETWIFI_OK)
                oled_line(3, false, "%s", p == NETWIFI_PASSWORD     ? "WiFi: password?"
                                          : p == NETWIFI_NO_NETWORK ? "WiFi: no network"
                                                                    : "WiFi: can't join");
            else if (s_reset_text && tick < 5 * 60 * 5)
                oled_line(3, false, "reset: %s", s_reset_text);
            else
                oled_line(3, false, "%s", "idle");
            show_file("");
            oled_line(6, false, "%s", "");
            oled_bar(7, 0, 0);
        } else {
            char result[8];
            if (st.err == 0)
                strcpy(result, "OK");
            else if (st.err == 136)
                strcpy(result, "EOF");
            else
                snprintf(result, sizeof(result), "E%d", st.err);
            oled_line(3, false, "%-4.4s %-6.6s %4s", st.dev, st.op, result);
            show_file(st.file);
            if (st.pos == STATUS_NO_POS) {
                oled_line(6, false, "%s", "");
                oled_bar(7, 0, 0);
            } else {
                char pos[24];
                snprintf(pos, sizeof(pos), "%lu/%lu", (unsigned long)st.pos, (unsigned long)st.len);
                if (strlen(pos) <= OLED_COLS - 4)
                    oled_line(6, false, "pos %s", pos);
                else
                    oled_line(6, false, "%s", pos);
                oled_bar(7, st.len ? st.pos : 1, st.len ? st.len : 1);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(200));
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
        {FUJINET_DEVICE, fujinet_handle, NULL},
        {CLOCK_DEVICE, clock_handle, clock_enabled},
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

    bool wifi = count_resets();

    pclink_init();
    ng_init();
    ng_files_init();

    bool display = oled_init(CONFIG_PCL_PIN_OLED_SDA, CONFIG_PCL_PIN_OLED_SCL) == ESP_OK;
    if (display)
        oled_line(0, true, "%-16s", "PCL+NG starting");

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
#if CONFIG_PCL_SIO_PROC_INVERT
        .proc_invert = true,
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

    // WiFi last, once SIO, the disks and the display are set up. Its tasks and
    // interrupts go on this core (0), away from SIO.
    netwifi_init(wifi);
    static const webui_config_t web = {.file_written = web_file_written, .before_restart = web_before_restart};
    webui_init(&web);

    xTaskCreatePinnedToCore(line_task, "lines", 4096, NULL, 3, NULL, 0);
    if (display)
        xTaskCreatePinnedToCore(display_task, "display", 4096, NULL, 2, NULL, 0);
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
