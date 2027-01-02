/*
 * Updates from the web page: new firmware into the other app slot, and the
 * Atari files (hng.boot, menu.xex) into the flash partition.
 *
 * New firmware starts "pending". It is kept once it has been up for a while
 * with WiFi connected and this page served, so it can be updated again. If
 * it resets before that (a crash, the watchdog) the bootloader goes back to
 * the old one; if it runs but can't get on the network, it rolls itself back.
 */
#include <stdlib.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "netwifi.h"
#include "ng.h"
#include "status.h"
#include "webui_int.h"

static const char *TAG = "update";

#define PIECE 4096
#define ATARI_MAX (64 * 1024)
// Up this long with the page served, new firmware is kept
#define CONFIRM_AFTER_S 30
// Still not on the network after this long, it is rolled back
#define GIVE_UP_AFTER_S 300

static bool s_pending;   // running new firmware that is not confirmed yet
static bool s_updating;  // a firmware upload is being written

/* --------------------------------------------------------------- status */

static const char *state_name(esp_ota_img_states_t st)
{
    switch (st) {
        case ESP_OTA_IMG_NEW:
            return "new";
        case ESP_OTA_IMG_PENDING_VERIFY:
            return "on trial";
        case ESP_OTA_IMG_VALID:
            return "kept";
        case ESP_OTA_IMG_INVALID:
        case ESP_OTA_IMG_ABORTED:
            return "failed";
        default:
            return "flashed over USB";
    }
}

void webota_status(jw_t *w)
{
    const esp_partition_t *run = esp_ota_get_running_partition();
    const esp_partition_t *other = esp_ota_get_next_update_partition(NULL);
    esp_ota_img_states_t st;
    jw_kstr(w, "slot", run->label);
    jw_kstr(w, "slot_state", esp_ota_get_state_partition(run, &st) == ESP_OK ? state_name(st) : state_name(-1));
    jw_kbool(w, "pending", s_pending);
    if (other) {
        esp_app_desc_t desc;
        jw_kstr(w, "other_slot", other->label);
        if (esp_ota_get_partition_description(other, &desc) == ESP_OK) {
            jw_kstr(w, "other_version", desc.version);
            bool bad = esp_ota_get_state_partition(other, &st) == ESP_OK &&
                       (st == ESP_OTA_IMG_INVALID || st == ESP_OTA_IMG_ABORTED);
            jw_kbool(w, "other_failed", bad);
        }
    }
    size_t boot, menu;
    ng_files_info(&boot, &menu);
    jw_knum(w, "hng_boot", boot);
    jw_knum(w, "menu_xex", menu);
}

/* -------------------------------------------------------------- restart */

static void restart_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(800)); // let the reply go out
    if (web_cfg->before_restart)
        web_cfg->before_restart();
    ESP_LOGW(TAG, "restarting");
    esp_restart();
}

static void restart_soon(void)
{
    xTaskCreatePinnedToCore(restart_task, "restart", 4096, NULL, 5, NULL, 0);
}

static esp_err_t restart_post(httpd_req_t *req)
{
    restart_soon();
    return web_ok(req);
}

// Starts the other slot's firmware again, if it is there and didn't fail
static esp_err_t previous_post(httpd_req_t *req)
{
    const esp_partition_t *other = esp_ota_get_next_update_partition(NULL);
    esp_app_desc_t desc;
    esp_ota_img_states_t st;
    if (other == NULL || esp_ota_get_partition_description(other, &desc) != ESP_OK)
        return web_error(req, "409 Conflict", "there is no other firmware to go back to");
    if (esp_ota_get_state_partition(other, &st) == ESP_OK && (st == ESP_OTA_IMG_INVALID || st == ESP_OTA_IMG_ABORTED))
        return web_error(req, "409 Conflict", "the other firmware failed to start before");
    esp_err_t err = esp_ota_set_boot_partition(other);
    if (err != ESP_OK)
        return web_error(req, "409 Conflict", esp_err_to_name(err));
    ESP_LOGW(TAG, "going back to %s (%s)", desc.version, other->label);
    restart_soon();
    return web_ok(req);
}

/* ------------------------------------------------------------- firmware */

// Receives exactly n bytes, or fewer at the end of the body. -1 on error.
static int recv_full(httpd_req_t *req, char *buf, size_t n)
{
    size_t got = 0;
    while (got < n) {
        int r = httpd_req_recv(req, buf + got, n - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT)
            continue;
        if (r <= 0)
            return -1;
        got += r;
    }
    return got;
}

static esp_err_t firmware_post(httpd_req_t *req)
{
    size_t len = req->content_len;
    const esp_partition_t *slot = esp_ota_get_next_update_partition(NULL);
    if (slot == NULL)
        return web_error(req, "409 Conflict", "no second app slot: flash this firmware over USB once first");
    if (len < sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + sizeof(esp_app_desc_t) ||
        len > slot->size)
        return web_error(req, "400 Bad Request", "that is not an esp32-pclink firmware file (wrong size)");
    if (s_updating)
        return web_error(req, "409 Conflict", "an update is already running");

    char *buf = malloc(PIECE);
    if (buf == NULL)
        return web_error(req, "500 Internal Server Error", "out of memory");
    int n = recv_full(req, buf, PIECE < len ? PIECE : len);
    if (n < 0) {
        free(buf);
        return ESP_FAIL;
    }

    // The app description sits after the image and first segment headers
    const esp_image_header_t *img = (const esp_image_header_t *)buf;
    const esp_app_desc_t *desc =
        (const esp_app_desc_t *)(buf + sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t));
    const esp_app_desc_t *mine = esp_app_get_description();
    const char *bad = NULL;
    if (img->magic != ESP_IMAGE_HEADER_MAGIC || desc->magic_word != ESP_APP_DESC_MAGIC_WORD)
        bad = "that is not firmware (use esp32-pclink.bin from a release)";
    else if (img->chip_id != CONFIG_IDF_FIRMWARE_CHIP_ID)
        bad = "that firmware is for another chip";
    else if (strncmp(desc->project_name, mine->project_name, sizeof(desc->project_name)) != 0)
        bad = "that firmware is not esp32-pclink";
    if (bad) {
        free(buf);
        return web_error(req, "400 Bad Request", bad);
    }
    char version[sizeof(desc->version) + 1];
    strlcpy(version, desc->version, sizeof(version));

    s_updating = true;
    ESP_LOGI(TAG, "firmware %s (%u bytes) into %s", version, (unsigned)len, slot->label);
    esp_ota_handle_t ota;
    esp_err_t err = esp_ota_begin(slot, OTA_WITH_SEQUENTIAL_WRITES, &ota);
    size_t done = 0;
    while (err == ESP_OK) {
        err = esp_ota_write(ota, buf, n);
        done += n;
        status_report("WEB", 0, "FIRMWR", version, done, len, 0);
        if (err != ESP_OK || done >= len)
            break;
        n = recv_full(req, buf, PIECE < len - done ? PIECE : len - done);
        if (n <= 0) {
            err = ESP_ERR_INVALID_SIZE;
            break;
        }
    }
    free(buf);
    if (err == ESP_OK)
        err = esp_ota_end(ota); // checks the image and its hash
    else
        esp_ota_abort(ota);
    if (err == ESP_OK)
        err = esp_ota_set_boot_partition(slot);
    s_updating = false;

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "firmware update failed: %s", esp_err_to_name(err));
        status_report("WEB", 0, "FIRMWR", version, done, len, 1);
        if (err == ESP_ERR_INVALID_SIZE)
            return ESP_FAIL; // the upload was cut off
        return web_error(req, "400 Bad Request",
                         err == ESP_ERR_OTA_VALIDATE_FAILED ? "the firmware file is damaged" : esp_err_to_name(err));
    }
    ESP_LOGI(TAG, "firmware %s written, restarting into it", version);
    jw_t w;
    jw_begin(&w, req);
    jw_open(&w, '{');
    jw_kbool(&w, "ok", true);
    jw_kstr(&w, "version", version);
    jw_close(&w, '}');
    jw_end(&w);
    restart_soon();
    return ESP_OK;
}

/* ---------------------------------------------------------- Atari files */

static esp_err_t atari_post(httpd_req_t *req)
{
    char name[16];
    if (!web_query(req, "name", name, sizeof(name)))
        return web_error(req, "400 Bad Request", "name missing");
    size_t len = req->content_len;
    if (len == 0 || len > ATARI_MAX)
        return web_error(req, "400 Bad Request", "file is empty or larger than 64 KB");
    uint8_t *data = heap_caps_malloc(len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (data == NULL)
        data = malloc(len);
    if (data == NULL)
        return web_error(req, "500 Internal Server Error", "out of memory");
    if (recv_full(req, (char *)data, len) != (int)len) {
        free(data);
        return ESP_FAIL;
    }
    const char *fail = ng_files_install(name, data, len);
    free(data);
    if (fail)
        return web_error(req, "400 Bad Request", fail);
    return web_ok(req);
}

/* ------------------------------------------------------ keep or go back */

void webota_init(void)
{
    const esp_partition_t *run = esp_ota_get_running_partition();
    esp_ota_img_states_t st;
    s_pending = esp_ota_get_state_partition(run, &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY;
    const esp_app_desc_t *app = esp_app_get_description();
    ESP_LOGI(TAG, "running %s from %s%s", app->version, run->label, s_pending ? ", on trial" : "");
}

void webota_tick(bool server_up)
{
    static int up_s;
    if (!s_pending)
        return;
    int64_t uptime_s = esp_timer_get_time() / 1000000;
    up_s = server_up ? up_s + 1 : 0;
    netwifi_state_t wifi = netwifi_state();

    if (up_s >= CONFIRM_AFTER_S || wifi == NETWIFI_OFF || wifi == NETWIFI_NOT_SET || wifi == NETWIFI_HELD) {
        // WiFi off or not set: nothing to test it by, keep it
        esp_ota_mark_app_valid_cancel_rollback();
        s_pending = false;
        ESP_LOGI(TAG, "new firmware kept");
    } else if (uptime_s >= GIVE_UP_AFTER_S) {
        ESP_LOGE(TAG, "new firmware can't serve the page, going back to the old one");
        if (web_cfg->before_restart)
            web_cfg->before_restart();
        esp_ota_mark_app_invalid_rollback_and_reboot();
    }
}

void webota_register(httpd_handle_t server)
{
    static const httpd_uri_t uris[] = {
        {.uri = "/api/update/firmware", .method = HTTP_POST, .handler = firmware_post},
        {.uri = "/api/update/atari", .method = HTTP_POST, .handler = atari_post},
        {.uri = "/api/restart", .method = HTTP_POST, .handler = restart_post},
        {.uri = "/api/previous", .method = HTTP_POST, .handler = previous_post},
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++)
        httpd_register_uri_handler(server, &uris[i]);
}
