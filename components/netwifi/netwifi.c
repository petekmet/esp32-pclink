#include "netwifi.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_sntp.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "wificonf.h"

#define NVS_NS "wifi"
#define DEFAULT_NTP "pool.ntp.org"
#define DEFAULT_TZ "UTC0"
#define HOSTNAME "esp32-pclink"
#define SCAN_MAX 20
#define RETRY_FIRST_MS 2000
#define RETRY_MAX_MS 60000
#define CONFIG_FILE_MAX 2048

// Requests to the WiFi task
#define REQ_APPLY (1 << 0) // the settings changed: start, stop or join
#define REQ_SCAN (1 << 1)
#define REQ_RETRY (1 << 2) // join again after a lost connection

static const char *TAG = "wifi";

typedef struct {
    char ssid[NETWIFI_SSID_MAX + 1];
    char password[NETWIFI_PASS_MAX + 1];
    char tz[64];
    char ntp[64];
    bool enabled;
} settings_t;

static SemaphoreHandle_t s_lock;      // s_cfg
static settings_t s_cfg;              // what is stored
static TaskHandle_t s_task;           // all esp_wifi calls but the getters run here, on core 0
static SemaphoreHandle_t s_scan_done; // given by the task after a requested scan
static SemaphoreHandle_t s_scan_lock; // one scan request at a time

// Owned by the WiFi task
static settings_t s_applied;
static bool s_started, s_sntp_on;
static char s_sntp_server[64]; // lwIP keeps the pointer, so it must stay put while SNTP runs
static esp_netif_t *s_netif;
static esp_timer_handle_t s_retry_timer;
static int s_retry_ms = RETRY_FIRST_MS;
static wifi_ap_record_t s_scan[SCAN_MAX];
static int s_scan_count;

static volatile netwifi_state_t s_state = NETWIFI_NOT_SET;
static volatile bool s_scanning;
static volatile bool s_time_valid;
static volatile netwifi_problem_t s_problem;

/* ------------------------------------------------------------------ NVS */

static void nvs_str(nvs_handle_t h, const char *key, char *out, size_t size, const char *dflt)
{
    size_t len = size;
    if (nvs_get_str(h, key, out, &len) != ESP_OK)
        strlcpy(out, dflt, size);
}

static void load_settings(settings_t *s)
{
    memset(s, 0, sizeof(*s));
    strlcpy(s->tz, DEFAULT_TZ, sizeof(s->tz));
    strlcpy(s->ntp, DEFAULT_NTP, sizeof(s->ntp));
    s->enabled = true;
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK)
        return;
    nvs_str(h, "ssid", s->ssid, sizeof(s->ssid), "");
    nvs_str(h, "pass", s->password, sizeof(s->password), "");
    nvs_str(h, "tz", s->tz, sizeof(s->tz), DEFAULT_TZ);
    nvs_str(h, "ntp", s->ntp, sizeof(s->ntp), DEFAULT_NTP);
    uint8_t on;
    if (nvs_get_u8(h, "on", &on) == ESP_OK)
        s->enabled = on;
    nvs_close(h);
}

static void save_settings(const settings_t *s)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGE(TAG, "can't store the WiFi settings");
        return;
    }
    nvs_set_str(h, "ssid", s->ssid);
    nvs_set_str(h, "pass", s->password);
    nvs_set_str(h, "tz", s->tz);
    nvs_set_str(h, "ntp", s->ntp);
    nvs_set_u8(h, "on", s->enabled);
    nvs_commit(h);
    nvs_close(h);
}

static void get_settings(settings_t *out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_cfg;
    xSemaphoreGive(s_lock);
}

static void apply_tz(const char *tz)
{
    setenv("TZ", tz[0] ? tz : DEFAULT_TZ, 1);
    tzset();
}

/* ------------------------------------------------------------- the task */

static void time_synced(struct timeval *tv)
{
    bool first = !s_time_valid;
    s_time_valid = true;
    time_t now = tv->tv_sec;
    struct tm tm;
    localtime_r(&now, &tm);
    char text[32];
    strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S", &tm);
    if (first)
        ESP_LOGI(TAG, "clock set from %s: %s", s_sntp_server, text);
    else
        ESP_LOGD(TAG, "clock synced: %s", text);
}

static void sntp_start(const char *server)
{
    if (s_sntp_on) {
        if (strcmp(server, s_sntp_server) == 0)
            return;
        esp_netif_sntp_deinit();
        s_sntp_on = false;
    }
    strlcpy(s_sntp_server, server, sizeof(s_sntp_server));
    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG(s_sntp_server);
    cfg.sync_cb = time_synced;
    if (esp_netif_sntp_init(&cfg) == ESP_OK)
        s_sntp_on = true;
}

static void retry_fired(void *arg)
{
    xTaskNotify(s_task, REQ_RETRY, eSetBits);
}

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *d = data;
        bool was = s_state == NETWIFI_CONNECTED;
        if (!was && s_state == NETWIFI_CONNECTING && !s_scanning) {
            switch (d->reason) {
                case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
                case WIFI_REASON_HANDSHAKE_TIMEOUT:
                case WIFI_REASON_AUTH_FAIL:
                case WIFI_REASON_AUTH_EXPIRE:
                    s_problem = NETWIFI_PASSWORD;
                    break;
                case WIFI_REASON_NO_AP_FOUND:
                case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
                case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
                case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
                    s_problem = NETWIFI_NO_NETWORK;
                    break;
                case WIFI_REASON_ASSOC_LEAVE: // our own disconnect before a join
                    break;
                default:
                    s_problem = NETWIFI_FAILED;
            }
        }
        if (s_state == NETWIFI_CONNECTED || s_state == NETWIFI_CONNECTING) {
            s_state = NETWIFI_CONNECTING;
            if (!s_scanning) {
                if (was)
                    s_retry_ms = RETRY_FIRST_MS;
                esp_timer_stop(s_retry_timer);
                esp_timer_start_once(s_retry_timer, (uint64_t)s_retry_ms * 1000);
                if (was || s_retry_ms == RETRY_FIRST_MS)
                    ESP_LOGW(TAG, "%s (reason %d), trying again", was ? "connection lost" : "can't join",
                             d->reason);
                s_retry_ms = s_retry_ms * 2 > RETRY_MAX_MS ? RETRY_MAX_MS : s_retry_ms * 2;
            }
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *e = data;
        s_state = NETWIFI_CONNECTED;
        s_problem = NETWIFI_OK;
        s_retry_ms = RETRY_FIRST_MS;
        ESP_LOGI(TAG, "connected, IP " IPSTR, IP2STR(&e->ip_info.ip));
        if (s_sntp_on)
            esp_sntp_restart(); // ask now, not at the next retry of a request made while offline
    }
}

static void ensure_started(void)
{
    if (s_started)
        return;
    if (s_netif == NULL) {
        ESP_ERROR_CHECK(esp_netif_init());
        esp_err_t err = esp_event_loop_create_default();
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE)
            ESP_ERROR_CHECK(err);
        s_netif = esp_netif_create_default_wifi_sta();
        esp_netif_set_hostname(s_netif, HOSTNAME);
        wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
        ESP_ERROR_CHECK(esp_wifi_init(&init));
        ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM)); // the network is kept in our own NVS keys
        ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL));
        ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL));
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    }
    ESP_ERROR_CHECK(esp_wifi_start());
    s_started = true;
}

static void join(const settings_t *s)
{
    wifi_config_t wc = {0};
    strlcpy((char *)wc.sta.ssid, s->ssid, sizeof(wc.sta.ssid));
    // The 64-byte field is a passphrase or a 64-digit hex key, so it may fill the field
    memcpy(wc.sta.password, s->password, strnlen(s->password, sizeof(wc.sta.password)));
    wc.sta.scan_method = WIFI_ALL_CHANNEL_SCAN; // the strongest access point, not the first one
    wc.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    wc.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
    esp_timer_stop(s_retry_timer);
    s_retry_ms = RETRY_FIRST_MS;
    s_problem = NETWIFI_OK; // new settings: no verdict until they fail
    s_state = NETWIFI_CONNECTING;
    esp_wifi_disconnect();
    esp_wifi_set_config(WIFI_IF_STA, &wc);
    esp_err_t err = esp_wifi_connect();
    if (err != ESP_OK)
        ESP_LOGW(TAG, "connect: %s", esp_err_to_name(err));
    ESP_LOGI(TAG, "joining \"%s\"", s->ssid);
}

static void apply(void)
{
    settings_t s;
    get_settings(&s);
    apply_tz(s.tz);

    if (!s.enabled) {
        if (s_started) {
            esp_timer_stop(s_retry_timer);
            esp_wifi_stop();
            s_started = false;
            ESP_LOGI(TAG, "off");
        }
        s_state = NETWIFI_OFF;
        s_applied = s;
        return;
    }
    if (s.ssid[0] == 0) {
        if (s_started && s_state != NETWIFI_NOT_SET) {
            s_state = NETWIFI_NOT_SET;
            esp_timer_stop(s_retry_timer);
            esp_wifi_disconnect();
        }
        s_state = NETWIFI_NOT_SET;
        s_applied = s;
        return;
    }

    bool was_started = s_started;
    ensure_started();
    sntp_start(s.ntp);
    bool same = was_started && strcmp(s.ssid, s_applied.ssid) == 0 && strcmp(s.password, s_applied.password) == 0;
    if (!same || s_state == NETWIFI_NOT_SET || s_state == NETWIFI_OFF)
        join(&s);
    s_applied = s;
}

// Same names from several access points are listed once, at the strongest one's signal
static void scan(void)
{
    s_scan_count = 0;
    if (!s_cfg.enabled)
        return;
    ensure_started();
    s_scanning = true;
    esp_timer_stop(s_retry_timer);
    // A join in progress makes the scan fail, so it is dropped and started again after
    bool rejoin = s_state == NETWIFI_CONNECTING;
    if (rejoin)
        esp_wifi_disconnect();

    wifi_scan_config_t sc = {0};
    esp_err_t err = esp_wifi_scan_start(&sc, true);
    if (err == ESP_OK) {
        uint16_t n = SCAN_MAX;
        static wifi_ap_record_t recs[SCAN_MAX];
        esp_wifi_scan_get_ap_records(&n, recs);
        for (int i = 0; i < n; i++) {
            if (recs[i].ssid[0] == 0)
                continue;
            bool dup = false;
            for (int j = 0; j < s_scan_count && !dup; j++)
                dup = strcmp((const char *)s_scan[j].ssid, (const char *)recs[i].ssid) == 0;
            if (!dup)
                s_scan[s_scan_count++] = recs[i];
        }
        ESP_LOGI(TAG, "scan: %d networks", s_scan_count);
    } else {
        ESP_LOGW(TAG, "scan: %s", esp_err_to_name(err));
    }
    s_scanning = false;
    if (rejoin)
        join(&s_applied);
}

static void wifi_task(void *arg)
{
    for (;;) {
        uint32_t req = 0;
        xTaskNotifyWait(0, UINT32_MAX, &req, portMAX_DELAY);
        if (req & REQ_APPLY)
            apply();
        if (req & REQ_SCAN) {
            scan();
            xSemaphoreGive(s_scan_done);
        }
        if ((req & REQ_RETRY) && s_started && s_state == NETWIFI_CONNECTING && !s_scanning)
            esp_wifi_connect();
    }
}

/* ------------------------------------------------------------------ API */

void netwifi_init(bool start)
{
    s_lock = xSemaphoreCreateMutex();
    s_scan_done = xSemaphoreCreateBinary();
    s_scan_lock = xSemaphoreCreateMutex();
    load_settings(&s_cfg);
    apply_tz(s_cfg.tz);
    s_state = !s_cfg.enabled ? NETWIFI_OFF : s_cfg.ssid[0] ? NETWIFI_CONNECTING : NETWIFI_NOT_SET;

    const esp_timer_create_args_t t = {.callback = retry_fired, .name = "wifi_retry"};
    ESP_ERROR_CHECK(esp_timer_create(&t, &s_retry_timer));
    xTaskCreatePinnedToCore(wifi_task, "wifi_ctl", 4096, NULL, 4, &s_task, 0);
    if (s_cfg.enabled && s_cfg.ssid[0] && !start) {
        s_state = NETWIFI_HELD;
        ESP_LOGW(TAG, "not started: the board reset itself while WiFi was on. A changed " NETWIFI_CONFIG_FILE
                      " or a power cycle starts it again");
    } else if (s_cfg.enabled && s_cfg.ssid[0])
        xTaskNotify(s_task, REQ_APPLY, eSetBits);
    else
        ESP_LOGI(TAG, "%s", s_cfg.enabled ? "no network set: put a " NETWIFI_CONFIG_FILE " on a disk" : "off");
}

bool netwifi_config_from(const char *mount_point)
{
    char path[48];
    snprintf(path, sizeof(path), "%s/" NETWIFI_CONFIG_FILE, mount_point);
    FILE *f = fopen(path, "rb");
    if (f == NULL)
        return false;
    char *text = malloc(CONFIG_FILE_MAX);
    size_t len = text ? fread(text, 1, CONFIG_FILE_MAX, f) : 0;
    fclose(f);
    if (text == NULL)
        return false;
    wificonf_t c;
    wificonf_parse(text, len, &c);
    memset(text, 0, CONFIG_FILE_MAX); // the password
    free(text);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    settings_t s = s_cfg;
    if (c.has_ssid) {
        strlcpy(s.ssid, c.ssid, sizeof(s.ssid));
        // A network named without a password is an open one
        strlcpy(s.password, c.has_password ? c.password : "", sizeof(s.password));
    } else if (c.has_password) {
        strlcpy(s.password, c.password, sizeof(s.password));
    }
    if (c.has_tz)
        strlcpy(s.tz, c.tz, sizeof(s.tz));
    if (c.has_ntp)
        strlcpy(s.ntp, c.ntp, sizeof(s.ntp));
    if (c.has_enabled)
        s.enabled = c.enabled;
    bool changed = memcmp(&s, &s_cfg, sizeof(s)) != 0;
    if (changed) {
        s_cfg = s;
        save_settings(&s);
    }
    xSemaphoreGive(s_lock);
    int bad = c.bad_lines;
    memset(&c, 0, sizeof(c));

    ESP_LOGI(TAG, "%s: network \"%s\", TZ %s, NTP %s, WiFi %s%s", path, s.ssid, s.tz, s.ntp,
             s.enabled ? "on" : "off", changed ? " (stored)" : " (unchanged)");
    if (bad)
        ESP_LOGW(TAG, "%s: %d line(s) not understood", path, bad);
    memset(&s, 0, sizeof(s));
    if (changed)
        xTaskNotify(s_task, REQ_APPLY, eSetBits);
    return true;
}

void netwifi_set_network(const char *ssid, const char *password)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_cfg.ssid, ssid, sizeof(s_cfg.ssid));
    strlcpy(s_cfg.password, password, sizeof(s_cfg.password));
    s_cfg.enabled = true;
    save_settings(&s_cfg);
    xSemaphoreGive(s_lock);
    s_state = ssid[0] ? NETWIFI_CONNECTING : NETWIFI_NOT_SET;
    xTaskNotify(s_task, REQ_APPLY, eSetBits);
}

void netwifi_get_ssid(char ssid[NETWIFI_SSID_MAX + 1])
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(ssid, s_cfg.ssid, NETWIFI_SSID_MAX + 1);
    xSemaphoreGive(s_lock);
}

int netwifi_scan(void)
{
    xSemaphoreTake(s_scan_lock, portMAX_DELAY);
    xSemaphoreTake(s_scan_done, 0);
    xTaskNotify(s_task, REQ_SCAN, eSetBits);
    xSemaphoreTake(s_scan_done, pdMS_TO_TICKS(10000));
    int n = s_scan_count;
    xSemaphoreGive(s_scan_lock);
    return n;
}

bool netwifi_scan_result(int index, char ssid[NETWIFI_SSID_MAX + 1], int8_t *rssi)
{
    if (index < 0 || index >= s_scan_count)
        return false;
    strlcpy(ssid, (const char *)s_scan[index].ssid, NETWIFI_SSID_MAX + 1);
    *rssi = s_scan[index].rssi;
    return true;
}

netwifi_problem_t netwifi_problem(void)
{
    return s_state == NETWIFI_CONNECTING ? s_problem : NETWIFI_OK;
}

netwifi_state_t netwifi_state(void)
{
    return s_state;
}

bool netwifi_enabled(void)
{
    return s_cfg.enabled;
}

void netwifi_get_info(netwifi_info_t *info)
{
    memset(info, 0, sizeof(*info));
    strlcpy(info->hostname, HOSTNAME, sizeof(info->hostname));
    if (s_netif == NULL)
        return;
    esp_netif_get_mac(s_netif, info->mac);
    if (s_state != NETWIFI_CONNECTED)
        return;
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        strlcpy(info->ssid, (const char *)ap.ssid, sizeof(info->ssid));
        memcpy(info->bssid, ap.bssid, sizeof(info->bssid));
    }
    esp_netif_ip_info_t ip;
    if (esp_netif_get_ip_info(s_netif, &ip) == ESP_OK) {
        memcpy(info->ip, &ip.ip.addr, 4);
        memcpy(info->gateway, &ip.gw.addr, 4);
        memcpy(info->netmask, &ip.netmask.addr, 4);
    }
    esp_netif_dns_info_t dns;
    if (esp_netif_get_dns_info(s_netif, ESP_NETIF_DNS_MAIN, &dns) == ESP_OK && dns.ip.type == ESP_IPADDR_TYPE_V4)
        memcpy(info->dns, &dns.ip.u_addr.ip4.addr, 4);
}

bool netwifi_time_valid(void)
{
    return s_time_valid;
}
