#include "wificonf.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#define ATARI_EOL 0x9B

static const struct {
    const char *name;
    const char *posix;
} s_zones[] = {
    {"UTC", "UTC0"},
    {"GMT", "UTC0"},
    {"CET", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"Europe/Prague", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"Europe/Bratislava", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"Europe/Vienna", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"Europe/Berlin", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"Europe/Warsaw", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"Europe/Budapest", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"Europe/Zurich", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"Europe/Paris", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"Europe/Brussels", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"Europe/Amsterdam", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"Europe/Copenhagen", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"Europe/Stockholm", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"Europe/Oslo", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"Europe/Rome", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"Europe/Madrid", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"Europe/Ljubljana", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"Europe/Zagreb", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"Europe/Belgrade", "CET-1CEST,M3.5.0,M10.5.0/3"},
    {"Europe/London", "GMT0BST,M3.5.0/1,M10.5.0"},
    {"Europe/Dublin", "GMT0IST,M3.5.0/1,M10.5.0"},
    {"Europe/Lisbon", "WET0WEST,M3.5.0/1,M10.5.0"},
    {"EET", "EET-2EEST,M3.5.0/3,M10.5.0/4"},
    {"Europe/Helsinki", "EET-2EEST,M3.5.0/3,M10.5.0/4"},
    {"Europe/Tallinn", "EET-2EEST,M3.5.0/3,M10.5.0/4"},
    {"Europe/Riga", "EET-2EEST,M3.5.0/3,M10.5.0/4"},
    {"Europe/Vilnius", "EET-2EEST,M3.5.0/3,M10.5.0/4"},
    {"Europe/Kyiv", "EET-2EEST,M3.5.0/3,M10.5.0/4"},
    {"Europe/Kiev", "EET-2EEST,M3.5.0/3,M10.5.0/4"},
    {"Europe/Bucharest", "EET-2EEST,M3.5.0/3,M10.5.0/4"},
    {"Europe/Sofia", "EET-2EEST,M3.5.0/3,M10.5.0/4"},
    {"Europe/Athens", "EET-2EEST,M3.5.0/3,M10.5.0/4"},
    {"Europe/Istanbul", "<+03>-3"},
    {"Europe/Moscow", "MSK-3"},
    {"America/New_York", "EST5EDT,M3.2.0,M11.1.0"},
    {"America/Toronto", "EST5EDT,M3.2.0,M11.1.0"},
    {"America/Chicago", "CST6CDT,M3.2.0,M11.1.0"},
    {"America/Denver", "MST7MDT,M3.2.0,M11.1.0"},
    {"America/Phoenix", "MST7"},
    {"America/Los_Angeles", "PST8PDT,M3.2.0,M11.1.0"},
    {"America/Vancouver", "PST8PDT,M3.2.0,M11.1.0"},
    {"America/Sao_Paulo", "<-03>3"},
    {"Asia/Tokyo", "JST-9"},
    {"Asia/Shanghai", "CST-8"},
    {"Asia/Kolkata", "IST-5:30"},
    {"Australia/Sydney", "AEST-10AEDT,M10.1.0,M4.1.0/3"},
    {"Australia/Melbourne", "AEST-10AEDT,M10.1.0,M4.1.0/3"},
    {"Australia/Brisbane", "AEST-10"},
    {"Australia/Perth", "AWST-8"},
    {"Pacific/Auckland", "NZST-12NZDT,M9.5.0,M4.1.0/3"},
};

const char *wificonf_zone(const char *name)
{
    for (size_t i = 0; i < sizeof(s_zones) / sizeof(s_zones[0]); i++)
        if (strcasecmp(name, s_zones[i].name) == 0)
            return s_zones[i].posix;
    // A POSIX string names the offset with a digit; a zone name has a slash
    if (strchr(name, '/') == NULL && strpbrk(name, "0123456789") != NULL)
        return name;
    return NULL;
}

static bool is_space(char c)
{
    return c == ' ' || c == '\t';
}

// Copies a trimmed, unquoted value; false when it doesn't fit
static bool take(char *dst, size_t size, const char *v, size_t n)
{
    if (n >= 2 && v[0] == '"' && v[n - 1] == '"')
        v++, n -= 2;
    if (n >= size)
        return false;
    memcpy(dst, v, n);
    dst[n] = 0;
    return true;
}

static bool on_off(const char *v, bool *out)
{
    static const char *on[] = {"on", "yes", "1", "true"}, *off[] = {"off", "no", "0", "false"};
    for (int i = 0; i < 4; i++) {
        if (strcasecmp(v, on[i]) == 0)
            return *out = true, true;
        if (strcasecmp(v, off[i]) == 0)
            return *out = false, true;
    }
    return false;
}

static void parse_line(const char *line, size_t n, wificonf_t *c)
{
    while (n && is_space(*line))
        line++, n--;
    while (n && is_space(line[n - 1]))
        n--;
    if (n == 0 || line[0] == '#' || line[0] == ';')
        return;
    const char *eq = memchr(line, '=', n);
    if (eq == NULL) {
        c->bad_lines++;
        return;
    }
    size_t kn = eq - line;
    while (kn && is_space(line[kn - 1]))
        kn--;
    const char *v = eq + 1;
    size_t vn = line + n - v;
    while (vn && is_space(*v))
        v++, vn--;

    char key[12];
    if (kn == 0 || kn >= sizeof(key)) {
        c->bad_lines++;
        return;
    }
    memcpy(key, line, kn);
    key[kn] = 0;

    bool ok;
    if (strcasecmp(key, "SSID") == 0) {
        ok = c->has_ssid = take(c->ssid, sizeof(c->ssid), v, vn);
    } else if (strcasecmp(key, "PASSWORD") == 0 || strcasecmp(key, "PASS") == 0 || strcasecmp(key, "PSK") == 0) {
        ok = c->has_password = take(c->password, sizeof(c->password), v, vn);
    } else if (strcasecmp(key, "TZ") == 0 || strcasecmp(key, "TIMEZONE") == 0) {
        char name[64];
        const char *posix = take(name, sizeof(name), v, vn) ? wificonf_zone(name) : NULL;
        ok = posix != NULL;
        if (ok) {
            strlcpy(c->tz, posix, sizeof(c->tz));
            c->has_tz = true;
        }
    } else if (strcasecmp(key, "NTP") == 0) {
        ok = c->has_ntp = take(c->ntp, sizeof(c->ntp), v, vn) && c->ntp[0];
    } else if (strcasecmp(key, "WIFI") == 0) {
        char val[8];
        ok = c->has_enabled = take(val, sizeof(val), v, vn) && on_off(val, &c->enabled);
    } else {
        ok = false;
    }
    if (!ok)
        c->bad_lines++;
}

void wificonf_parse(const char *text, size_t len, wificonf_t *out)
{
    memset(out, 0, sizeof(*out));
    size_t start = 0;
    for (size_t i = 0; i <= len; i++) {
        if (i == len || text[i] == '\n' || text[i] == '\r' || (unsigned char)text[i] == ATARI_EOL || text[i] == 0) {
            parse_line(text + start, i - start, out);
            start = i + 1;
        }
    }
}
