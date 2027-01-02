#pragma once

/*
 * WiFi station and internet time. The network, password, time zone and NTP
 * server are kept in NVS. They come from a WIFI.TXT in the root of a USB stick
 * or floppy, or from a FujiNet program over SIO ($70 SET SSID).
 *
 * Once a network is set, the board stays connected and reconnects on its own.
 * Without one, WiFi is never started and nothing changes for SIO.
 */

#include <stdbool.h>
#include <stdint.h>

#define NETWIFI_SSID_MAX 32
#define NETWIFI_PASS_MAX 64
#define NETWIFI_CONFIG_FILE "WIFI.TXT"

typedef enum {
    NETWIFI_OFF,        // turned off in WIFI.TXT
    NETWIFI_NOT_SET,    // no network set yet
    NETWIFI_HELD,       // not started this time: the board reset itself while it was on
    NETWIFI_CONNECTING, // joining, or waiting to try again
    NETWIFI_CONNECTED,  // has an IP address
} netwifi_state_t;

typedef struct {
    char ssid[NETWIFI_SSID_MAX + 1];
    char hostname[32];
    uint8_t ip[4], gateway[4], netmask[4], dns[4]; // network byte order, zero when not connected
    uint8_t mac[6];
    uint8_t bssid[6];
} netwifi_info_t;

// Reads the stored settings, sets the time zone and starts WiFi when a network
// is set, unless start is false (then only a changed WIFI.TXT starts it).
// Needs NVS. Call from core 0, so WiFi's interrupts stay off the SIO core.
void netwifi_init(bool start);

// Reads WIFI.TXT from the root of a mounted volume, if there is one, and
// applies and stores what changed. Returns true when a file was read.
bool netwifi_config_from(const char *mount_point);

// Stores a network and joins it in the background (FujiNet SET SSID).
void netwifi_set_network(const char *ssid, const char *password);

// The stored network name, "" when none.
void netwifi_get_ssid(char ssid[NETWIFI_SSID_MAX + 1]);

// Scans for networks, blocking for 2-3 s. Returns how many were found.
int netwifi_scan(void);
// One result of the last scan; false when index is past the end.
bool netwifi_scan_result(int index, char ssid[NETWIFI_SSID_MAX + 1], int8_t *rssi);

typedef enum {
    NETWIFI_OK,         // connected, or no failed attempt since the settings changed
    NETWIFI_PASSWORD,   // the handshake failed: most often a wrong password, else a weak signal
    NETWIFI_NO_NETWORK, // no access point with that name (or not in 2.4 GHz)
    NETWIFI_FAILED,     // another reason
} netwifi_problem_t;

netwifi_state_t netwifi_state(void);
// Why the last attempt to join failed, while it keeps trying.
netwifi_problem_t netwifi_problem(void);
bool netwifi_enabled(void);
void netwifi_get_info(netwifi_info_t *info);

// True once the clock has been set from the internet since power-on.
bool netwifi_time_valid(void);
