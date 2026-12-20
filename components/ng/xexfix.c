/*
 * Make an Atari XEX loadable when it overlaps the H: handler (DESIGN.md 3.10),
 * a port of pclink-ng's xexfix.py.
 *
 * The handler's loader (XIO 40) passes, in ICAX2 of its OPEN, the page where
 * the handler starts. Every byte that would land in [lo, lo + HANDLER_SPAN) is
 * loaded into a free area instead, and a short copy routine there becomes the
 * RUN address: it copies those bytes into place, sets COLDST so RESET reboots,
 * and jumps to the original RUN address.
 */
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "ng_int.h"

static const char *TAG = "ng";

#define HANDLER_SPAN 0x0700
#define RUNAD 0x02E0
#define INITAD 0x02E2
#define COLDST 0x0244
#define FREE_LO 0x0E00
#define FREE_HI 0x9C00

typedef struct {
    uint32_t start; // a moved chunk's destination is kept in dst
    uint32_t len;
    const uint8_t *data;
    uint32_t dst;
} seg_t;

typedef struct {
    seg_t *s;
    int n, cap;
} segs_t;

static bool push(segs_t *v, uint32_t start, const uint8_t *data, uint32_t len)
{
    if (v->n == v->cap) {
        int cap = v->cap ? v->cap * 2 : 16;
        seg_t *grown = realloc(v->s, cap * sizeof(seg_t));
        if (grown == NULL)
            return false;
        v->s = grown;
        v->cap = cap;
    }
    v->s[v->n++] = (seg_t){start, len, data, 0};
    return true;
}

static uint16_t word(const uint8_t *p)
{
    return p[0] | p[1] << 8;
}

// Segments of an XEX; false if it isn't one
static bool parse(const uint8_t *d, size_t len, segs_t *out)
{
    if (len < 6 || d[0] != 0xFF || d[1] != 0xFF)
        return false;
    size_t i = 2;
    while (i < len) {
        if (i + 4 > len)
            return out->n > 0; // trailing junk: keep what parsed, as the loader does
        uint16_t start = word(d + i);
        if (start == 0xFFFF) {
            i += 2;
            continue;
        }
        uint16_t end = word(d + i + 2);
        if (end < start)
            return false;
        size_t n = end - start + 1;
        size_t have = len - (i + 4);
        if (n > have)
            n = have;
        if (!push(out, start, d + i + 4, n))
            return false;
        i += 4 + (end - start + 1);
    }
    return out->n > 0;
}

static size_t copy_code_len(uint32_t n)
{
    return (n / 256) * 11 + (n % 256 ? 13 : 0);
}

static uint8_t *put_word(uint8_t *p, uint32_t v)
{
    *p++ = v & 0xFF;
    *p++ = (v >> 8) & 0xFF;
    return p;
}

// 6502: copy n bytes src -> dst (no overlap), page by page
static uint8_t *copy_code(uint8_t *p, uint32_t src, uint32_t dst, uint32_t n)
{
    uint32_t off = 0;
    for (; n - off >= 256; off += 256) {
        // LDY #0 / l: LDA src,Y / STA dst,Y / INY / BNE l
        *p++ = 0xA0, *p++ = 0x00;
        *p++ = 0xB9, p = put_word(p, src + off);
        *p++ = 0x99, p = put_word(p, dst + off);
        *p++ = 0xC8, *p++ = 0xD0, *p++ = 0xF7;
    }
    uint32_t rest = n - off;
    if (rest) {
        // LDY #0 / l: LDA src,Y / STA dst,Y / INY / CPY #rest / BNE l
        *p++ = 0xA0, *p++ = 0x00;
        *p++ = 0xB9, p = put_word(p, src + off);
        *p++ = 0x99, p = put_word(p, dst + off);
        *p++ = 0xC8, *p++ = 0xC0, *p++ = rest, *p++ = 0xD0, *p++ = 0xF5;
    }
    return p;
}

typedef struct {
    uint32_t start, end;
} range_t;

static int by_end_desc(const void *a, const void *b)
{
    const range_t *x = a, *y = b;
    return (int)y->end - (int)x->end;
}

// Highest start address of a gap of `need` bytes in [FREE_LO, FREE_HI), or -1
static long free_area(range_t *used, int n, uint32_t need)
{
    qsort(used, n, sizeof(*used), by_end_desc);
    uint32_t top = FREE_HI;
    for (int i = 0; i < n; i++) {
        if (used[i].end <= FREE_LO)
            break;
        if (used[i].end < top && top - used[i].end >= need)
            return top - need;
        if (used[i].start < top)
            top = used[i].start;
        if (top <= FREE_LO)
            return -1;
    }
    return top >= FREE_LO && top - FREE_LO >= need ? (long)(top - need) : -1;
}

uint8_t *ng_xex_relocate(const uint8_t *data, size_t len, uint8_t handler_page, size_t *out_len)
{
    if (handler_page == 0)
        return NULL;
    segs_t all = {0}, kept = {0}, moved = {0};
    uint8_t *out = NULL;
    range_t *used = NULL;
    if (!parse(data, len, &all))
        goto done;

    uint32_t lo = handler_page << 8, hi = lo + HANDLER_SPAN;
    long run = -1;
    bool ok = true;
    for (int i = 0; i < all.n && ok; i++) {
        seg_t *s = &all.s[i];
        uint32_t end = s->start + s->len;
        if (s->start == RUNAD && s->len >= 2) {
            run = word(s->data);
            if (s->len > 2) // RUNAD and INITAD in one segment
                ok = push(&kept, s->start + 2, s->data + 2, s->len - 2);
            continue;
        }
        if (end <= lo || s->start >= hi) {
            ok = push(&kept, s->start, s->data, s->len);
            continue;
        }
        uint32_t a = s->start > lo ? s->start : lo, b = end < hi ? end : hi;
        if (s->start < a)
            ok = ok && push(&kept, s->start, s->data, a - s->start);
        ok = ok && push(&moved, a, s->data + (a - s->start), b - a);
        if (b < end)
            ok = ok && push(&kept, b, s->data + (b - s->start), end - b);
    }
    if (!ok || moved.n == 0)
        goto done;
    if (run < 0) {
        ESP_LOGW(TAG, "XEX overlaps the handler but has no RUN address; served unchanged");
        goto done;
    }

    uint32_t total = 0, stub_len = 5 + 3; // COLDST + JMP
    for (int i = 0; i < moved.n; i++) {
        total += moved.s[i].len;
        stub_len += copy_code_len(moved.s[i].len);
    }
    uint32_t need = total + stub_len;
    used = malloc((kept.n + 1) * sizeof(*used));
    if (used == NULL)
        goto done;
    for (int i = 0; i < kept.n; i++)
        used[i] = (range_t){kept.s[i].start, kept.s[i].start + kept.s[i].len};
    used[kept.n] = (range_t){lo, hi};
    long area = free_area(used, kept.n + 1, need);
    if (area < 0) {
        ESP_LOGW(TAG, "XEX overlaps the handler and has no %lu free bytes to stage it; served unchanged",
                 (unsigned long)need);
        goto done;
    }

    // Output: kept segments, staged chunks, the stub, the new RUN address
    size_t size = 2;
    for (int i = 0; i < kept.n; i++)
        size += 4 + kept.s[i].len;
    size += moved.n * 4 + total + 4 + stub_len + 4 + 2;
    out = malloc(size);
    if (out == NULL)
        goto done;
    uint8_t *p = out;
    *p++ = 0xFF, *p++ = 0xFF;
    bool init = false;
    for (int i = 0; i < kept.n; i++) {
        seg_t *s = &kept.s[i];
        if (s->len == 0)
            continue;
        init |= s->start <= INITAD && INITAD < s->start + s->len;
        p = put_word(p, s->start);
        p = put_word(p, s->start + s->len - 1);
        memcpy(p, s->data, s->len);
        p += s->len;
    }
    uint32_t at = area;
    for (int i = 0; i < moved.n; i++) {
        p = put_word(p, at);
        p = put_word(p, at + moved.s[i].len - 1);
        memcpy(p, moved.s[i].data, moved.s[i].len);
        p += moved.s[i].len;
        at += moved.s[i].len;
    }
    uint32_t stub_at = at;
    p = put_word(p, stub_at);
    p = put_word(p, stub_at + stub_len - 1);
    at = area;
    for (int i = 0; i < moved.n; i++) {
        p = copy_code(p, at, moved.s[i].start, moved.s[i].len);
        at += moved.s[i].len;
    }
    *p++ = 0xA9, *p++ = 0x01, *p++ = 0x8D; // LDA #1 / STA COLDST: RESET reboots
    p = put_word(p, COLDST);
    *p++ = 0x4C; // JMP run
    p = put_word(p, run);
    p = put_word(p, RUNAD);
    p = put_word(p, RUNAD + 1);
    p = put_word(p, stub_at);
    *out_len = p - out;

    if (init)
        ESP_LOGI(TAG, "XEX has INIT segments; they run before the relocated bytes are in place");
    ESP_LOGI(TAG, "XEX: %lu bytes moved off the handler ($%04lX-$%04lX) to $%04lX, copied back at RUN",
             (unsigned long)total, (unsigned long)lo, (unsigned long)(hi - 1), (unsigned long)area);
done:
    free(all.s);
    free(kept.s);
    free(moved.s);
    free(used);
    return out;
}
