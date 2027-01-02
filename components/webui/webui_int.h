#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include "esp_http_server.h"
#include "webui.h"

#define WEB_PATH_MAX 256
#define WEB_VOLUMES 2

typedef struct {
    const char *mount; // "/usb", "/fd", "/sd"; NULL when the unit is free
    int unit;
} web_volume_t;

extern const webui_config_t *web_cfg;

// Under the PCLINK lock: the volumes, and the one transfer in progress (the
// server handles one request at a time). webui_volume_changed() closes the
// transfer when its volume goes away; the handler then sees it gone.
extern web_volume_t web_vol[WEB_VOLUMES];
extern FILE *web_xfer;
extern const char *web_xfer_mount;

// JSON written in pieces as a chunked response
typedef struct {
    httpd_req_t *req;
    char buf[1024];
    size_t len;
    bool first; // no comma before the next value
} jw_t;

void jw_begin(jw_t *w, httpd_req_t *req);
void jw_raw(jw_t *w, const char *s);
void jw_str(jw_t *w, const char *s);        // a quoted, escaped string
void jw_key(jw_t *w, const char *key);      // "key": after a comma if needed
void jw_kstr(jw_t *w, const char *key, const char *s);
void jw_knum(jw_t *w, const char *key, long long n);
void jw_kbool(jw_t *w, const char *key, bool b);
void jw_open(jw_t *w, char c);  // { or [, after a comma if needed
void jw_close(jw_t *w, char c); // } or ]
esp_err_t jw_end(jw_t *w);

// A reply of {"ok":true} or {"error":"..."} with the status line given
esp_err_t web_ok(httpd_req_t *req);
esp_err_t web_error(httpd_req_t *req, const char *status, const char *msg);

// A query parameter, URL-decoded. False when missing or too long.
bool web_query(httpd_req_t *req, const char *key, char *out, size_t size);

// Registered by the parts
void webfs_register(httpd_handle_t server);
void webota_register(httpd_handle_t server);
void webota_status(jw_t *w); // adds the firmware fields to /api/status
void webota_init(void);
void webota_tick(bool server_up);
