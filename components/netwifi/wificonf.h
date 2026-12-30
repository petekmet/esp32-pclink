#pragma once

/*
 * WIFI.TXT: one KEY=VALUE per line, lines ending in LF, CR LF or the Atari's
 * EOL ($9B), so a file written from BASIC through H: works as well as one
 * from a PC. Keys are not case sensitive; # or ; starts a comment line;
 * spaces around keys and values are dropped, quotes keep them:
 *
 *   SSID=My network
 *   PASSWORD="secret with spaces "
 *   TZ=Europe/Prague          (a name from the table, or a POSIX TZ string)
 *   NTP=pool.ntp.org          (optional)
 *   WIFI=off                  (optional; on is the default)
 */

#include <stdbool.h>
#include <stddef.h>

typedef struct {
    bool has_ssid, has_password, has_tz, has_ntp, has_enabled;
    char ssid[33];
    char password[65];
    char tz[64]; // already a POSIX TZ string
    char ntp[64];
    bool enabled;
    int bad_lines; // lines with an unknown key, an unknown zone or a value too long
} wificonf_t;

void wificonf_parse(const char *text, size_t len, wificonf_t *out);

// A POSIX TZ string for a zone name ("Europe/Prague", "CET", "UTC"), the text
// itself when it already looks like one ("CET-1CEST,M3.5.0,M10.5.0/3"), or
// NULL for an unknown name.
const char *wificonf_zone(const char *name);
