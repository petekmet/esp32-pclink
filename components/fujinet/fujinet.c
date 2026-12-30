#include "fujinet.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "esp_log.h"
#include "netwifi.h"
#include "status.h"

// FujiNet control commands ($70)
#define CMD_GET_SSID 0xFE
#define CMD_SCAN_NETWORKS 0xFD
#define CMD_GET_SCAN_RESULT 0xFC
#define CMD_SET_SSID 0xFB
#define CMD_GET_WIFISTATUS 0xFA
#define CMD_GET_WIFI_ENABLED 0xEA
#define CMD_GET_ADAPTERCONFIG 0xE8
#define CMD_GET_ADAPTERCONFIG_EXT 0xC4
#define CMD_HSIO_INDEX 0x3F

// APETIME ($45)
#define CMD_APETIME_GETTIME 0x93
#define CMD_APETIME_GETTZTIME 0x9A

// What FujiNet's GET WIFI STATUS returns
#define WL_CONNECTED 3
#define WL_DISCONNECTED 6

#define FN_VERSION "esp32-pclink"

static const char *TAG = "fujinet";

// The frames, laid out as FujiNet sends them (packed, byte arrays only)
typedef struct {
    char ssid[33];
    char password[64];
} __attribute__((packed)) ssid_config_t;

typedef struct {
    char ssid[33];
    uint8_t rssi;
} __attribute__((packed)) ssid_info_t;

typedef struct {
    char ssid[33];
    char hostname[64];
    uint8_t ip[4], gateway[4], netmask[4], dns[4];
    uint8_t mac[6];
    uint8_t bssid[6];
    char version[15];
} __attribute__((packed)) adapter_config_t;

typedef struct {
    adapter_config_t base;
    char ip[16], gateway[16], netmask[16], dns[16];
    char mac[18], bssid[18];
} __attribute__((packed)) adapter_config_ext_t;

_Static_assert(sizeof(ssid_config_t) == 97, "SSID config is 97 bytes");
_Static_assert(sizeof(ssid_info_t) == 34, "scan result is 34 bytes");
_Static_assert(sizeof(adapter_config_t) == 140, "adapter config is 140 bytes");
_Static_assert(sizeof(adapter_config_ext_t) == 240, "extended adapter config is 240 bytes");

static void send(const void *data, size_t len)
{
    sio_complete();
    sio_send_frame(data, len);
}

static void report(const char *op, const char *what, int err)
{
    status_report("FN", 0, op, what, STATUS_NO_POS, 0, err);
}

static void ip_text(char out[16], const uint8_t ip[4])
{
    snprintf(out, 16, "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
}

static void mac_text(char out[18], const uint8_t m[6])
{
    snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
}

static void adapter_config(adapter_config_ext_t *c)
{
    memset(c, 0, sizeof(*c));
    netwifi_info_t info;
    netwifi_get_info(&info);
    if (netwifi_state() == NETWIFI_CONNECTED) {
        strlcpy(c->base.ssid, info.ssid, sizeof(c->base.ssid));
        strlcpy(c->base.hostname, info.hostname, sizeof(c->base.hostname));
    } else {
        strlcpy(c->base.ssid, "NOT CONNECTED", sizeof(c->base.ssid));
    }
    memcpy(c->base.ip, info.ip, 4);
    memcpy(c->base.gateway, info.gateway, 4);
    memcpy(c->base.netmask, info.netmask, 4);
    memcpy(c->base.dns, info.dns, 4);
    memcpy(c->base.mac, info.mac, 6);
    memcpy(c->base.bssid, info.bssid, 6);
    strlcpy(c->base.version, FN_VERSION, sizeof(c->base.version));
    ip_text(c->ip, info.ip);
    ip_text(c->gateway, info.gateway);
    ip_text(c->netmask, info.netmask);
    ip_text(c->dns, info.dns);
    mac_text(c->mac, info.mac);
    mac_text(c->bssid, info.bssid);
}

void fujinet_handle(const sio_cmd_t *cmd)
{
    switch (cmd->command) {
    case CMD_SCAN_NETWORKS: {
        sio_ack();
        uint8_t r[4] = {0};
        r[0] = (uint8_t)netwifi_scan();
        send(r, sizeof(r)); // Atari FujiNet answers with 4 bytes, the count in the first
        report("SCAN", "", 0);
        break;
    }
    case CMD_GET_SCAN_RESULT: {
        sio_ack();
        ssid_info_t r = {0};
        int8_t rssi = 0;
        bool ok = netwifi_scan_result(cmd->aux1, r.ssid, &rssi);
        r.rssi = (uint8_t)rssi;
        if (ok) {
            sio_complete();
        } else {
            sio_error();
        }
        sio_send_frame((const uint8_t *)&r, sizeof(r));
        break;
    }
    case CMD_SET_SSID: {
        sio_ack();
        ssid_config_t c;
        if (!sio_recv_frame((uint8_t *)&c, sizeof(c))) {
            sio_data_nak();
            return;
        }
        sio_data_ack();
        char ssid[NETWIFI_SSID_MAX + 1], pass[NETWIFI_PASS_MAX + 1];
        memcpy(ssid, c.ssid, NETWIFI_SSID_MAX);
        ssid[NETWIFI_SSID_MAX] = 0;
        memcpy(pass, c.password, NETWIFI_PASS_MAX);
        pass[NETWIFI_PASS_MAX] = 0;
        memset(&c, 0, sizeof(c));
        // Joining takes seconds; programs poll GET WIFI STATUS for the result
        netwifi_set_network(ssid, pass);
        memset(pass, 0, sizeof(pass));
        sio_complete();
        ESP_LOGI(TAG, "SET SSID \"%s\"", ssid);
        report("JOIN", ssid, 0);
        break;
    }
    case CMD_GET_SSID: {
        sio_ack();
        ssid_config_t c = {0};
        netwifi_get_ssid(c.ssid); // the password stays on the board
        send(&c, sizeof(c));
        break;
    }
    case CMD_GET_WIFISTATUS: {
        sio_ack();
        uint8_t st = netwifi_state() == NETWIFI_CONNECTED ? WL_CONNECTED : WL_DISCONNECTED;
        send(&st, 1);
        break;
    }
    case CMD_GET_WIFI_ENABLED: {
        sio_ack();
        uint8_t on = netwifi_enabled();
        send(&on, 1);
        break;
    }
    case CMD_GET_ADAPTERCONFIG:
    case CMD_GET_ADAPTERCONFIG_EXT: {
        sio_ack();
        static adapter_config_ext_t c;
        adapter_config(&c);
        send(&c, cmd->command == CMD_GET_ADAPTERCONFIG ? sizeof(c.base) : sizeof(c));
        break;
    }
    case CMD_HSIO_INDEX: {
        sio_ack();
        uint8_t index = sio_speed_index();
        send(&index, 1);
        break;
    }
    default:
        sio_nak(); // disks, hosts, N: and the rest are not here (yet)
        break;
    }
}

bool clock_enabled(void)
{
    return netwifi_time_valid();
}

void clock_handle(const sio_cmd_t *cmd)
{
    if (cmd->command != CMD_APETIME_GETTIME && cmd->command != CMD_APETIME_GETTZTIME) {
        sio_nak();
        return;
    }
    sio_ack();
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    uint8_t r[6] = {tm.tm_mday, tm.tm_mon + 1, tm.tm_year % 100, tm.tm_hour, tm.tm_min, tm.tm_sec};
    send(r, sizeof(r));
}
