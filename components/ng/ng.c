/*
 * The PCLink-NG server for the H: handler: SIO device $6E (DESIGN.md 3 and 4),
 * a port of pclink-ng's server.py and channels.py. Units are the same FAT
 * volumes PCLINK serves; disk-image (ATR) units are not ported.
 */
#include "ng.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "esp_log.h"
#include "ng_int.h"
#include "pclink.h"

static const char *TAG = "ng";

#define PROTO_VERSION 1
#define MAX_READ 254
#define CHANNELS 8
#define UNITS 16

enum {
    CMD_HELLO = 'I',
    CMD_STATUS = 'S',
    CMD_OPEN = 'O',
    CMD_CLOSE = 'C',
    CMD_READ = 'R',
    CMD_WRITE = 'W',
    CMD_SEEK = 'P',
    CMD_TELL = 'T',
    CMD_SPECIAL = 'X',
    CMD_QUERY = 'Q',
    CMD_POLL = '?',
};

enum { MODE_READ = 4, MODE_DIR = 6, MODE_WRITE = 8, MODE_APPEND = 9, MODE_UPDATE = 12 };
#define DIR_MACHINE 0x80

/* ---------------------------------------------------------------- channels */

typedef struct {
    bool open;
    bool readable, writable;
    FILE *f;      // a file, or
    uint8_t *mem; // a listing, the menu or a relocated XEX, all read-only
    size_t mem_len, pos;
    bool mem_owned;
    int unit;
    char name[48]; // for the log
} chan_t;

static ng_vol_t s_vols[UNITS];
static chan_t s_chan[CHANNELS];
static uint8_t s_last_result = NG_OK;
static uint8_t s_query[256];
static size_t s_query_len;

// The last executed dedup command and its answer, to replay SIO retries (3.4)
static struct {
    bool valid;
    uint8_t cmd, aux1, aux2;
    uint16_t len;
    uint8_t data[256];
    uint8_t result;
    uint16_t reply_len;
    uint8_t reply[258];
} s_last;

static void chan_close(int i)
{
    chan_t *c = &s_chan[i];
    if (!c->open)
        return;
    if (c->f)
        fclose(c->f);
    if (c->mem_owned)
        free(c->mem);
    memset(c, 0, sizeof(*c));
}

static void close_all(void)
{
    for (int i = 0; i < CHANNELS; i++)
        chan_close(i);
}

static uint32_t chan_length(chan_t *c)
{
    if (c->mem || !c->f)
        return c->mem_len;
    if (c->writable)
        fflush(c->f);
    struct stat st;
    return fstat(fileno(c->f), &st) == 0 ? (uint32_t)st.st_size : 0;
}

static uint32_t chan_pos(chan_t *c)
{
    if (c->f) {
        long p = ftell(c->f);
        return p < 0 ? 0 : (uint32_t)p;
    }
    return c->pos;
}

/* ------------------------------------------------------------------- units */

void ng_init(void)
{
    memset(s_vols, 0, sizeof(s_vols));
    memset(s_chan, 0, sizeof(s_chan));
}

void ng_set_unit(int unit, const char *mount_point)
{
    if (unit < 1 || unit >= UNITS)
        return;
    pclink_lock();
    s_vols[unit].on = true;
    strlcpy(s_vols[unit].root, mount_point, sizeof(s_vols[unit].root));
    s_vols[unit].cwd[0] = 0;
    pclink_unlock();
    ESP_LOGI(TAG, "H%d: is %s", unit, mount_point);
}

void ng_reset_unit(int unit)
{
    if (unit < 1 || unit >= UNITS)
        return;
    pclink_lock();
    for (int i = 0; i < CHANNELS; i++)
        if (s_chan[i].open && s_chan[i].unit == unit)
            chan_close(i);
    memset(&s_vols[unit], 0, sizeof(s_vols[unit]));
    s_last.valid = false;
    pclink_unlock();
    ESP_LOGI(TAG, "H%d: unmounted", unit);
}

static ng_vol_t *volume(int unit, int *r)
{
    ng_vol_t *v = &s_vols[unit ? unit : 1];
    if (!v->on) {
        *r = NG_BAD_UNIT;
        return NULL;
    }
    return v;
}

/* ---------------------------------------------------------------- commands */

static size_t spec_len(const uint8_t *spec, size_t len)
{
    size_t n = 0;
    while (n < len && spec[n] && spec[n] != NG_EOL)
        n++;
    return n;
}

static void spec_text(char *out, size_t size, int unit, const uint8_t *spec, size_t len)
{
    int n = snprintf(out, size, "H%d:", unit ? unit : 1);
    size_t s = spec_len(spec, len);
    for (size_t i = 0; i < s && n + 1 < (int)size; i++)
        out[n++] = spec[i] >= 0x20 && spec[i] < 0x7F ? spec[i] : '?';
    out[n] = 0;
}

static bool is_menu(const uint8_t *spec, size_t len)
{
    return spec_len(spec, len) == 5 && strncasecmp((const char *)spec, "@MENU", 5) == 0;
}

// Reads a whole open file into memory
static uint8_t *slurp(FILE *f, size_t *len)
{
    struct stat st;
    if (fstat(fileno(f), &st) != 0)
        return NULL;
    uint8_t *buf = malloc(st.st_size ? st.st_size : 1);
    if (buf == NULL)
        return NULL;
    *len = fread(buf, 1, st.st_size, f);
    return buf;
}

static int do_open(int iocb, int unit, const uint8_t *data, size_t len)
{
    if (len < 2)
        return NG_BAD_NAME;
    int mode = data[0], aux2 = data[1];
    const uint8_t *spec = data + 2;
    size_t slen = len - 2;
    if (mode == (MODE_DIR | 1)) // DOS 2.x DUP opens the directory with 7
        mode = MODE_DIR;
    int r = NG_OK;
    ng_vol_t *v = volume(unit, &r);
    if (v == NULL)
        return r;
    chan_close(iocb); // the Atari lost track (RESET without HELLO)

    chan_t *c = &s_chan[iocb];
    c->unit = unit ? unit : 1;
    spec_text(c->name, sizeof(c->name), unit, spec, slen);

    if (mode == MODE_READ && is_menu(spec, slen)) {
        size_t mlen;
        const uint8_t *menu = ng_menu(&mlen);
        if (menu == NULL)
            return NG_NOT_FOUND;
        // A copy: the stick may replace the menu while this channel is open
        c->mem = malloc(mlen);
        if (c->mem == NULL)
            return NG_IO_ERROR;
        memcpy(c->mem, menu, mlen);
        c->mem_len = mlen;
        c->mem_owned = c->readable = c->open = true;
        return NG_OK;
    }
    if (mode == MODE_DIR) {
        r = ngfs_listing(v, spec, slen, aux2 & DIR_MACHINE, &c->mem, &c->mem_len);
        if (r != NG_OK)
            return r;
        c->mem_owned = c->readable = c->open = true;
        return NG_OK;
    }

    ng_ent_t e;
    const char *how;
    if (mode == MODE_READ || mode == MODE_UPDATE) {
        r = ngfs_resolve(v, spec, slen, &e);
        how = mode == MODE_READ ? "rb" : "r+b";
    } else if (mode == MODE_WRITE || mode == MODE_APPEND) {
        r = ngfs_resolve_new(v, spec, slen, &e);
        if (r == NG_OK && e.size != UINT32_MAX && !e.is_dir && e.locked)
            r = NG_LOCKED;
        how = mode == MODE_WRITE ? "wb" : "r+b";
        if (r == NG_OK && mode == MODE_APPEND && e.size == UINT32_MAX) {
            FILE *touch = fopen(e.path, "wb");
            if (touch == NULL)
                return ng_errno(errno);
            fclose(touch);
        }
    } else {
        return NG_BAD_COMMAND;
    }
    if (r != NG_OK)
        return r;
    if (e.is_dir)
        return NG_BAD_NAME;

    FILE *f = fopen(e.path, how);
    if (f == NULL)
        return ng_errno(errno);
    if (mode == MODE_APPEND)
        fseek(f, 0, SEEK_END);

    if (mode == MODE_READ && aux2) {
        // The handler's loader: aux2 is its first page, so load around it
        size_t flen = 0;
        uint8_t *whole = slurp(f, &flen);
        fclose(f);
        if (whole == NULL)
            return NG_IO_ERROR;
        size_t rlen;
        uint8_t *fixed = ng_xex_relocate(whole, flen, aux2, &rlen);
        if (fixed) {
            free(whole);
            whole = fixed;
            flen = rlen;
        }
        c->mem = whole;
        c->mem_len = flen;
        c->mem_owned = c->readable = c->open = true;
        return NG_OK;
    }

    c->f = f;
    c->readable = mode == MODE_READ || mode == MODE_UPDATE;
    c->writable = mode != MODE_READ;
    c->open = true;
    return NG_OK;
}

// READ: [result, count, data[n]]
static void do_read(int iocb, int n, uint8_t *reply)
{
    chan_t *c = &s_chan[iocb];
    memset(reply, 0, n + 2);
    if (!c->open) {
        reply[0] = NG_NOT_OPEN;
        return;
    }
    if (!c->readable) {
        reply[0] = NG_WRITE_ONLY;
        return;
    }
    size_t got;
    if (c->f) {
        got = fread(reply + 2, 1, n, c->f);
        if (got == 0 && ferror(c->f)) {
            reply[0] = NG_IO_ERROR;
            return;
        }
    } else {
        got = c->pos < c->mem_len ? c->mem_len - c->pos : 0;
        if (got > (size_t)n)
            got = n;
        memcpy(reply + 2, c->mem + c->pos, got);
        c->pos += got;
    }
    reply[1] = got;
    reply[0] = got == 0 ? NG_EOF : chan_pos(c) >= chan_length(c) ? NG_LAST : NG_OK;
}

static int do_write(int iocb, const uint8_t *data, size_t len)
{
    chan_t *c = &s_chan[iocb];
    if (!c->open)
        return NG_NOT_OPEN;
    if (!c->writable)
        return NG_READ_ONLY;
    errno = 0;
    if (fwrite(data, 1, len, c->f) != len || fflush(c->f) != 0)
        return errno ? ng_errno(errno) : NG_DISK_FULL;
    return NG_OK;
}

static int do_seek(int iocb, const uint8_t *d)
{
    chan_t *c = &s_chan[iocb];
    if (!c->open)
        return NG_NOT_OPEN;
    int32_t offset = (int32_t)(d[1] | d[2] << 8 | d[3] << 16 | (uint32_t)d[4] << 24);
    int64_t length = chan_length(c), pos;
    switch (d[0]) {
        case 0: pos = offset; break;
        case 1: pos = (int64_t)chan_pos(c) + offset; break;
        case 2: pos = length + offset; break;
        default: return NG_BAD_POSITION;
    }
    if (pos < 0 || (pos > length && !c->writable))
        return NG_BAD_POSITION;
    if (c->f)
        return fseek(c->f, (long)pos, SEEK_SET) == 0 ? NG_OK : ng_errno(errno);
    c->pos = pos;
    return NG_OK;
}

static void do_tell(int iocb, uint8_t *reply)
{
    chan_t *c = &s_chan[iocb];
    memset(reply, 0, 9);
    if (!c->open) {
        reply[0] = NG_NOT_OPEN;
        return;
    }
    uint32_t pos = chan_pos(c), len = chan_length(c);
    reply[0] = NG_OK;
    for (int i = 0; i < 4; i++) {
        reply[1 + i] = pos >> (8 * i);
        reply[5 + i] = len >> (8 * i);
    }
}

static int do_special(int unit, const uint8_t *data, size_t len)
{
    if (len < 3)
        return NG_BAD_NAME;
    int r = NG_OK;
    ng_vol_t *v = volume(unit, &r);
    if (v == NULL)
        return r;
    s_query_len = 0;
    int code = data[0];
    if (code == XIO_GETCWD) {
        ngfs_getcwd(v, (char *)s_query, sizeof(s_query));
        s_query_len = strlen((char *)s_query);
        return NG_OK;
    }
    if (code == XIO_DFREE) {
        uint32_t free_kb, total_kb;
        r = ngfs_free_kb(v, &free_kb, &total_kb);
        if (r != NG_OK)
            return r;
        for (int i = 0; i < 4; i++) {
            s_query[i] = free_kb >> (8 * i);
            s_query[4 + i] = total_kb >> (8 * i);
        }
        s_query_len = 8;
        return NG_OK;
    }
    return ngfs_special(v, code, data + 3, len - 3);
}

static void hello(uint8_t *reply)
{
    close_all();
    s_last.valid = false;
    unsigned units = 0;
    for (int u = 1; u < UNITS; u++)
        if (s_vols[u].on)
            units |= 1u << u;
    const uint8_t r[8] = {'N', 'G', PROTO_VERSION, MAX_READ, units & 0xFF, units >> 8, 0, 0};
    memcpy(reply, r, sizeof(r));
}

/* ---------------------------------------------------------------- dispatch */

static bool write_dir(int cmd)
{
    return cmd == CMD_OPEN || cmd == CMD_WRITE || cmd == CMD_SEEK || cmd == CMD_SPECIAL;
}

static bool dedup(int cmd)
{
    return write_dir(cmd) || cmd == CMD_CLOSE || cmd == CMD_READ;
}

// Data frame size: 0 for none, -1 for an unknown command or a bad length
static int data_size(int cmd, int aux2)
{
    switch (cmd) {
        case CMD_OPEN:
        case CMD_WRITE:
        case CMD_SPECIAL: return aux2 ? aux2 : 256;
        case CMD_SEEK: return aux2 == 5 ? 5 : -1;
        case CMD_HELLO: return 8;
        case CMD_STATUS: return 4;
        case CMD_TELL: return 9;
        case CMD_POLL: return 1;
        case CMD_READ: return aux2 >= 1 && aux2 <= MAX_READ ? aux2 + 2 : -1;
        case CMD_QUERY: return aux2 >= 2 ? aux2 : -1;
        case CMD_CLOSE: return 0;
        default: return -1;
    }
}

static void answer(int cmd, int result, const uint8_t *reply, size_t reply_len)
{
    if (reply_len) { // read direction: always COMPLETE, the result is in the frame
        sio_complete();
        sio_send_frame(reply, reply_len);
    } else if (result == NG_OK) {
        sio_complete();
    } else {
        sio_error();
    }
}

void ng_handle(const sio_cmd_t *cmd)
{
    int c = cmd->command, aux1 = cmd->aux1, aux2 = cmd->aux2;
    int size = data_size(c, aux2);
    if (size < 0) {
        sio_nak();
        ESP_LOGW(TAG, "NAK cmd $%02X aux %02X %02X", c, aux1, aux2);
        return;
    }
    sio_ack();

    static uint8_t data[256];
    size_t len = 0;
    if (write_dir(c)) {
        if (!sio_recv_frame(data, size)) {
            sio_data_nak();
            return;
        }
        sio_data_ack();
        len = size;
    }

    if (dedup(c) && s_last.valid && s_last.cmd == c && s_last.aux1 == aux1 && s_last.aux2 == aux2 &&
        s_last.len == len && memcmp(s_last.data, data, len) == 0) {
        sio_trace("retry");
        answer(c, s_last.result, s_last.reply, s_last.reply_len);
        return;
    }

    int iocb = aux1 & 7, unit = (aux1 >> 3) & 15;
    static uint8_t reply[258];
    size_t reply_len = 0;
    int result = NG_OK;
    char what[64] = "";

    pclink_lock();
    switch (c) {
        case CMD_HELLO:
            hello(reply);
            reply_len = 8;
            strcpy(what, "hello: all channels closed");
            break;
        case CMD_STATUS:
            reply[0] = s_last_result, reply[1] = 0, reply[2] = PROTO_VERSION, reply[3] = 0;
            reply_len = 4;
            break;
        case CMD_POLL:
            reply[0] = sio_speed_index();
            reply_len = 1;
            break;
        case CMD_READ:
            do_read(iocb, aux2, reply);
            reply_len = aux2 + 2;
            break;
        case CMD_TELL:
            do_tell(iocb, reply);
            reply_len = 9;
            break;
        case CMD_QUERY:
            memset(reply, 0, size);
            reply[0] = NG_OK;
            reply[1] = s_query_len;
            memcpy(reply + 2, s_query, s_query_len < (size_t)size - 2 ? s_query_len : (size_t)size - 2);
            reply_len = size;
            break;
        case CMD_OPEN:
            result = do_open(iocb, unit, data, len);
            snprintf(what, sizeof(what), "#%d %s m%d", iocb, s_chan[iocb].name[0] ? s_chan[iocb].name : "?",
                     len ? data[0] : 0);
            if (result != NG_OK)
                chan_close(iocb);
            break;
        case CMD_CLOSE:
            snprintf(what, sizeof(what), "#%d %s", iocb, s_chan[iocb].name);
            chan_close(iocb);
            break;
        case CMD_WRITE:
            result = do_write(iocb, data, len);
            break;
        case CMD_SEEK:
            result = do_seek(iocb, data);
            break;
        case CMD_SPECIAL:
            result = do_special(unit, data, len);
            if (len >= 3)
                snprintf(what, sizeof(what), "XIO %d", data[0]);
            break;
    }
    pclink_unlock();

    if (c == CMD_READ && reply[0] != NG_OK && reply[0] != NG_LAST && reply[0] != NG_EOF)
        sio_trace("r%d", reply[0]);
    if (c != CMD_STATUS)
        s_last_result = result;
    if (dedup(c)) {
        s_last.valid = true;
        s_last.cmd = c, s_last.aux1 = aux1, s_last.aux2 = aux2;
        s_last.len = len;
        memcpy(s_last.data, data, len);
        s_last.result = result;
        s_last.reply_len = reply_len;
        memcpy(s_last.reply, reply, reply_len);
    }
    answer(c, result, reply, reply_len);
    if (what[0])
        sio_trace("%s", what);
    if (result != NG_OK)
        sio_trace("err%d", result);
}
