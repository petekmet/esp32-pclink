/*
 * The web server: the page, /api/status, JSON helpers, the volume table,
 * and starting up once WiFi has connected.
 */
#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "mdns.h"
#include "netwifi.h"
#include "pclink.h"
#include "webui_int.h"

static const char *TAG = "web";

extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[] asm("_binary_index_html_end");
extern const char font_start[] asm("_binary_atari8x8_woff_start");
extern const char font_end[] asm("_binary_atari8x8_woff_end");

const webui_config_t *web_cfg;
static webui_config_t s_cfg;
web_volume_t web_vol[WEB_VOLUMES];
FILE *web_xfer;
const char *web_xfer_mount;

static httpd_handle_t s_server;
static char s_address[24];

/* ----------------------------------------------------------------- JSON */

static void jw_flush(jw_t *w)
{
    if (w->len) {
        httpd_resp_send_chunk(w->req, w->buf, w->len);
        w->len = 0;
    }
}

static void jw_put(jw_t *w, const char *s, size_t n)
{
    while (n) {
        if (w->len == sizeof(w->buf))
            jw_flush(w);
        size_t k = sizeof(w->buf) - w->len;
        if (k > n)
            k = n;
        memcpy(w->buf + w->len, s, k);
        w->len += k, s += k, n -= k;
    }
}

void jw_begin(jw_t *w, httpd_req_t *req)
{
    w->req = req;
    w->len = 0;
    w->first = true;
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
}

void jw_raw(jw_t *w, const char *s)
{
    jw_put(w, s, strlen(s));
}

void jw_str(jw_t *w, const char *s)
{
    jw_put(w, "\"", 1);
    for (; *s; s++) {
        unsigned char c = *s;
        if (c == '"' || c == '\\') {
            char e[2] = {'\\', c};
            jw_put(w, e, 2);
        } else if (c < 0x20) {
            char e[8];
            snprintf(e, sizeof(e), "\\u%04x", c);
            jw_put(w, e, 6);
        } else {
            jw_put(w, (const char *)&c, 1);
        }
    }
    jw_put(w, "\"", 1);
}

static void jw_comma(jw_t *w)
{
    if (!w->first)
        jw_put(w, ",", 1);
    w->first = false;
}

void jw_key(jw_t *w, const char *key)
{
    jw_comma(w);
    jw_str(w, key);
    jw_put(w, ":", 1);
    w->first = true; // the value follows without a comma
}

void jw_kstr(jw_t *w, const char *key, const char *s)
{
    jw_key(w, key);
    jw_str(w, s);
    w->first = false;
}

void jw_knum(jw_t *w, const char *key, long long n)
{
    char text[24];
    snprintf(text, sizeof(text), "%lld", n);
    jw_key(w, key);
    jw_raw(w, text);
    w->first = false;
}

void jw_kbool(jw_t *w, const char *key, bool b)
{
    jw_key(w, key);
    jw_raw(w, b ? "true" : "false");
    w->first = false;
}

void jw_open(jw_t *w, char c)
{
    jw_comma(w);
    jw_put(w, &c, 1);
    w->first = true;
}

void jw_close(jw_t *w, char c)
{
    jw_put(w, &c, 1);
    w->first = false;
}

esp_err_t jw_end(jw_t *w)
{
    jw_flush(w);
    return httpd_resp_send_chunk(w->req, NULL, 0);
}

esp_err_t web_ok(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

esp_err_t web_error(httpd_req_t *req, const char *status, const char *msg)
{
    ESP_LOGW(TAG, "%s %s: %s", req->method == HTTP_GET ? "GET" : "request", req->uri, msg);
    jw_t w;
    jw_begin(&w, req);
    httpd_resp_set_status(req, status);
    jw_open(&w, '{');
    jw_kstr(&w, "error", msg);
    jw_close(&w, '}');
    return jw_end(&w);
}

/* ---------------------------------------------------------------- query */

static int hex(int c)
{
    return isdigit(c) ? c - '0' : isxdigit(c) ? (tolower(c) - 'a' + 10) : -1;
}

bool web_query(httpd_req_t *req, const char *key, char *out, size_t size)
{
    size_t qlen = httpd_req_get_url_query_len(req);
    if (qlen == 0 || qlen > 3 * WEB_PATH_MAX + 64)
        return false;
    char q[qlen + 1];
    char raw[3 * WEB_PATH_MAX];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK ||
        httpd_query_key_value(q, key, raw, sizeof(raw)) != ESP_OK)
        return false;
    size_t n = 0;
    for (const char *p = raw; *p; p++) {
        int c = *p;
        if (c == '+') {
            c = ' ';
        } else if (c == '%' && hex(p[1]) >= 0 && hex(p[2]) >= 0) {
            c = hex(p[1]) << 4 | hex(p[2]);
            p += 2;
        }
        if (n + 1 >= size)
            return false;
        out[n++] = c;
    }
    out[n] = 0;
    return true;
}

/* ------------------------------------------------------------- handlers */

static esp_err_t index_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    return httpd_resp_send(req, index_html_start, index_html_end - index_html_start - 1);
}

static esp_err_t font_get(httpd_req_t *req)
{
    httpd_resp_set_type(req, "font/woff");
    httpd_resp_set_hdr(req, "Cache-Control", "max-age=86400");
    return httpd_resp_send(req, font_start, font_end - font_start);
}

static const char *volume_name(const char *mount)
{
    return strcmp(mount, "/fd") == 0 ? "floppy" : strcmp(mount, "/usb") == 0 ? "stick" : "SD card";
}

static esp_err_t status_get(httpd_req_t *req)
{
    web_volume_t vol[WEB_VOLUMES];
    pclink_lock();
    memcpy(vol, web_vol, sizeof(vol));
    pclink_unlock();

    jw_t w;
    jw_begin(&w, req);
    jw_open(&w, '{');
    const esp_app_desc_t *app = esp_app_get_description();
    jw_kstr(&w, "version", app->version);
    jw_kstr(&w, "built", app->date);
    jw_knum(&w, "uptime", esp_timer_get_time() / 1000000);
    if (netwifi_time_valid())
        jw_knum(&w, "time", (long long)time(NULL));
    webota_status(&w);

    jw_key(&w, "volumes");
    jw_open(&w, '[');
    for (int i = 0; i < WEB_VOLUMES; i++) {
        if (vol[i].mount == NULL)
            continue;
        jw_open(&w, '{');
        jw_kstr(&w, "path", vol[i].mount);
        jw_kstr(&w, "name", volume_name(vol[i].mount));
        jw_knum(&w, "unit", vol[i].unit);
        jw_close(&w, '}');
    }
    jw_close(&w, ']');
    jw_close(&w, '}');
    return jw_end(&w);
}

/* ------------------------------------------------------------------ API */

void webui_init(const webui_config_t *cfg)
{
    if (cfg)
        s_cfg = *cfg;
    web_cfg = &s_cfg;
    webota_init();
}

void webui_volume_changed(bool mounted, const char *mount_point, int unit)
{
    pclink_lock();
    if (mounted) {
        for (int i = 0; i < WEB_VOLUMES; i++) {
            if (web_vol[i].mount == NULL) {
                web_vol[i].mount = mount_point;
                web_vol[i].unit = unit;
                break;
            }
        }
    } else {
        for (int i = 0; i < WEB_VOLUMES; i++)
            if (web_vol[i].mount && strcmp(web_vol[i].mount, mount_point) == 0)
                web_vol[i].mount = NULL;
        if (web_xfer && web_xfer_mount && strcmp(web_xfer_mount, mount_point) == 0) {
            fclose(web_xfer);
            web_xfer = NULL;
            ESP_LOGW(TAG, "%s went away during a transfer", mount_point);
        }
    }
    pclink_unlock();
}

static void start(void)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = 8192;
    cfg.core_id = 0;          // core 1 is for SIO
    cfg.task_priority = 3;    // below the SIO task, same as the line task
    cfg.max_uri_handlers = 16;
    cfg.lru_purge_enable = true;
    cfg.recv_wait_timeout = 20; // a browser may pause while the floppy writes
    cfg.send_wait_timeout = 20;
    if (httpd_start(&s_server, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "can't start the web server");
        s_server = NULL;
        return;
    }
    static const httpd_uri_t index_uri = {.uri = "/", .method = HTTP_GET, .handler = index_get};
    static const httpd_uri_t status_uri = {.uri = "/api/status", .method = HTTP_GET, .handler = status_get};
    httpd_register_uri_handler(s_server, &index_uri);
    static const httpd_uri_t font_uri = {.uri = "/atari8x8.woff", .method = HTTP_GET, .handler = font_get};
    httpd_register_uri_handler(s_server, &status_uri);
    httpd_register_uri_handler(s_server, &font_uri);
    webfs_register(s_server);
    webota_register(s_server);

    netwifi_info_t info;
    netwifi_get_info(&info);
    if (mdns_init() == ESP_OK) {
        mdns_hostname_set(info.hostname);
        mdns_instance_name_set("Atari PCLINK");
        mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);
    }
    ESP_LOGI(TAG, "file manager at http://%s.local/ or http://%d.%d.%d.%d/", info.hostname, info.ip[0], info.ip[1],
             info.ip[2], info.ip[3]);
}

void webui_tick(void)
{
    bool connected = netwifi_state() == NETWIFI_CONNECTED;
    if (connected && s_server == NULL)
        start();
    // Written only when it changes, as the display task reads it without a lock
    char addr[sizeof(s_address)] = "";
    if (connected && s_server) {
        netwifi_info_t info;
        netwifi_get_info(&info);
        snprintf(addr, sizeof(addr), "%d.%d.%d.%d", info.ip[0], info.ip[1], info.ip[2], info.ip[3]);
    }
    if (strcmp(addr, s_address) != 0)
        strlcpy(s_address, addr, sizeof(s_address));
    webota_tick(s_server != NULL && connected);
}

const char *webui_address(void)
{
    return s_address;
}
