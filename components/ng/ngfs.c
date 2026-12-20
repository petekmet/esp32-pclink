/*
 * One H: unit on a FAT volume: specs, long names, wildcards, the sandbox and
 * listings. A port of pclink-ng's vfs.Volume (DESIGN.md 3.7, 3.8):
 *
 * - '/' separates components; '>' and '\' work too. A leading separator is the
 *   unit's root, otherwise the spec is relative to the unit's current directory.
 * - '..' or a lone '<' is the parent; '.' is ignored.
 * - Lookup tries the exact host name, then a case-insensitive match, then (for
 *   names with '*' or '?') a wildcard that must match exactly one entry.
 * - Names are shown with every character the Atari can't use replaced by '?'.
 * - Hidden entries (leading '.') are invisible. FAT has no symlinks, so staying
 *   inside the root only means never walking above it.
 */
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "fatvol.h"
#include "ng_int.h"

#define MAX_PARTS 32
#define NAME_MAX_LEN 255

static const char SEPARATORS[] = "/>\\";

static bool is_sep(int c)
{
    return c && strchr(SEPARATORS, c) != NULL;
}

static bool has_wildcard(const char *s)
{
    return strpbrk(s, "*?") != NULL;
}

static bool legal(unsigned char c)
{
    if (!((c >= 0x20 && c <= 0x7A) || c == 0x7C))
        return false;
    return strchr("/>\\*?:", c) == NULL;
}

// The name as the Atari sees it: one '?' for every character it can't show
static void display_name(const char *host, char *out, size_t size)
{
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)host; *p && n + 1 < size; p++) {
        if (*p >= 0x80 && *p < 0xC0)
            continue; // UTF-8 continuation byte: the lead byte already gave a '?'
        out[n++] = legal(*p) ? (char)*p : '?';
    }
    out[n] = 0;
}

static bool is_valid_name(const char *name)
{
    size_t len = strlen(name);
    if (len == 0 || len > NAME_MAX_LEN || name[0] == '.')
        return false;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++)
        if (!legal(*p))
            return false;
    return true;
}

// Case-insensitive '*' / '?' match
static bool match(const char *mask, const char *name)
{
    for (;;) {
        if (*mask == '*') {
            while (*mask == '*')
                mask++;
            if (!*mask)
                return true;
            for (; *name; name++)
                if (match(mask, name))
                    return true;
            return false;
        }
        if (!*mask)
            return !*name;
        if (!*name)
            return false;
        if (*mask != '?' && tolower((unsigned char)*mask) != tolower((unsigned char)*name))
            return false;
        mask++;
        name++;
    }
}

int ng_errno(int e)
{
    switch (e) {
        case ENOENT: return NG_NOT_FOUND;
        case ENOTDIR: return NG_PATH_NOT_FOUND;
        case EISDIR: return NG_BAD_NAME;
        case EEXIST: return NG_EXISTS;
        case EACCES:
        case EPERM:
        case EROFS:
        case ENOTEMPTY: return NG_LOCKED;
        case ENOSPC: return NG_DISK_FULL;
        case ENAMETOOLONG:
        case EINVAL: return NG_BAD_NAME;
        default: return NG_IO_ERROR;
    }
}

/* ------------------------------------------------------------------ specs */

typedef struct {
    char text[257];
    bool absolute;
    bool trailing;
    int n;
    const char *parts[MAX_PARTS];
} spec_t;

static int parse_spec(const uint8_t *spec, size_t len, spec_t *s)
{
    size_t end = 0;
    while (end < len && end < sizeof(s->text) - 1 && spec[end] != 0 && spec[end] != NG_EOL)
        end++;
    memcpy(s->text, spec, end);
    s->text[end] = 0;
    s->absolute = is_sep(s->text[0]);
    s->trailing = end > 1 && is_sep(s->text[end - 1]);
    s->n = 0;

    char *p = s->text;
    while (*p) {
        while (is_sep(*p))
            *p++ = 0;
        if (!*p)
            break;
        char *tok = p;
        while (*p && !is_sep(*p))
            p++;
        if (*p)
            *p++ = 0;
        if (strcmp(tok, ".") == 0)
            continue;
        if (s->n == MAX_PARTS)
            return NG_BAD_NAME;
        s->parts[s->n++] = strcmp(tok, "<") == 0 ? ".." : tok;
    }
    return NG_OK;
}

/* ------------------------------------------------------------------ lookup */

static void join(char *out, size_t size, const char *dir, const char *name)
{
    snprintf(out, size, "%s/%s", dir, name);
}

static void fill(ng_ent_t *out, const char *dir, const fatvol_entry_t *e)
{
    join(out->path, sizeof(out->path), dir, e->name);
    out->is_dir = e->is_dir;
    out->locked = e->readonly;
    out->size = e->size;
}

// The entry of `dir` that `name` refers to
static bool lookup(const char *dir, const char *name, ng_ent_t *out)
{
    if (name[0] == '.')
        return false;
    fatvol_dir_t *d = fatvol_opendir(dir);
    if (d == NULL)
        return false;

    static fatvol_entry_t e; // 270 bytes; only the SIO task gets here
    bool wild = has_wildcard(name);
    bool exact = false, ci = false;
    int hits = 0;
    char shown[NAME_MAX_LEN + 1];

    while (!exact && fatvol_readdir(d, &e)) {
        if (e.name[0] == '.')
            continue;
        if (wild) {
            display_name(e.name, shown, sizeof(shown));
            if (match(name, shown) && hits++ == 0)
                fill(out, dir, &e);
        } else if (strcmp(e.name, name) == 0) {
            fill(out, dir, &e);
            exact = true;
        } else if (!ci && strcasecmp(e.name, name) == 0) {
            fill(out, dir, &e);
            ci = true;
        }
    }
    fatvol_closedir(d);
    return wild ? hits == 1 : exact || ci;
}

static void full_path(const ng_vol_t *v, const char *rel, char *out, size_t size)
{
    if (*rel)
        snprintf(out, size, "%s/%s", v->root, rel);
    else
        snprintf(out, size, "%s", v->root);
}

// Walks parts[0..n) from the root or the current directory; rel gets the result
static int walk(ng_vol_t *v, bool absolute, const char *const *parts, int n, char *rel)
{
    if (absolute)
        rel[0] = 0;
    else
        strlcpy(rel, v->cwd, NG_CWD);

    char dir[NG_PATH];
    ng_ent_t hit;
    for (int i = 0; i < n; i++) {
        if (strcmp(parts[i], "..") == 0) {
            if (!rel[0])
                return NG_OUTSIDE_ROOT;
            char *slash = strrchr(rel, '/');
            if (slash)
                *slash = 0;
            else
                rel[0] = 0;
            continue;
        }
        full_path(v, rel, dir, sizeof(dir));
        if (!lookup(dir, parts[i], &hit) || !hit.is_dir)
            return NG_PATH_NOT_FOUND;
        const char *name = strrchr(hit.path, '/') + 1;
        size_t used = strlen(rel);
        if (used + 1 + strlen(name) + 1 > NG_CWD)
            return NG_BAD_NAME;
        if (used)
            rel[used++] = '/';
        strcpy(rel + used, name);
    }
    return NG_OK;
}

// Resolves all but the last component. leaf is NULL when the spec names a
// directory (empty, '..', or a trailing separator).
static int split(ng_vol_t *v, const uint8_t *spec, size_t len, spec_t *s, char *dir, const char **leaf)
{
    int r = parse_spec(spec, len, s);
    if (r != NG_OK)
        return r;
    char rel[NG_CWD];
    *leaf = NULL;
    if (s->n == 0 || s->trailing || strcmp(s->parts[s->n - 1], "..") == 0) {
        r = walk(v, s->absolute, s->parts, s->n, rel);
    } else {
        r = walk(v, s->absolute, s->parts, s->n - 1, rel);
        *leaf = s->parts[s->n - 1];
    }
    if (r == NG_OK)
        full_path(v, rel, dir, NG_PATH);
    return r;
}

static void dir_entry(ng_ent_t *out, const char *dir)
{
    strlcpy(out->path, dir, sizeof(out->path));
    out->is_dir = true;
    out->locked = false;
    out->size = 0;
}

int ngfs_resolve(ng_vol_t *v, const uint8_t *spec, size_t len, ng_ent_t *out)
{
    spec_t s;
    char dir[NG_PATH];
    const char *leaf;
    int r = split(v, spec, len, &s, dir, &leaf);
    if (r != NG_OK)
        return r;
    if (leaf == NULL) {
        dir_entry(out, dir);
        return NG_OK;
    }
    return lookup(dir, leaf, out) ? NG_OK : NG_NOT_FOUND;
}

static int resolve_dir(ng_vol_t *v, const uint8_t *spec, size_t len, ng_ent_t *out)
{
    int r = ngfs_resolve(v, spec, len, out);
    if (r == NG_NOT_FOUND || (r == NG_OK && !out->is_dir))
        return NG_PATH_NOT_FOUND;
    return r;
}

// Path for a file to create: an existing entry of the same name (any case) is
// reused, otherwise the name must be valid. out->size is UINT32_MAX when new.
int ngfs_resolve_new(ng_vol_t *v, const uint8_t *spec, size_t len, ng_ent_t *out)
{
    spec_t s;
    char dir[NG_PATH];
    const char *leaf;
    int r = split(v, spec, len, &s, dir, &leaf);
    if (r != NG_OK)
        return r;
    if (leaf == NULL)
        return NG_BAD_NAME;
    if (!has_wildcard(leaf) && lookup(dir, leaf, out))
        return NG_OK;
    if (!is_valid_name(leaf) || strlen(dir) + 1 + strlen(leaf) + 1 > NG_PATH)
        return NG_BAD_NAME;
    join(out->path, sizeof(out->path), dir, leaf);
    out->is_dir = out->locked = false;
    out->size = UINT32_MAX;
    return NG_OK;
}

/* ------------------------------------------------------------- directories */

typedef struct {
    char *name;  // host name
    char *shown; // display name
    bool is_dir, locked;
    uint32_t size;
    time_t mtime;
} item_t;

static int item_cmp(const void *a, const void *b)
{
    const item_t *x = a, *y = b;
    int c = strcasecmp(x->name, y->name);
    return c ? c : strcmp(x->name, y->name);
}

static void free_items(item_t *items, int n)
{
    for (int i = 0; i < n; i++) {
        free(items[i].name);
        free(items[i].shown);
    }
    free(items);
}

// Visible entries of dir whose display name matches mask, sorted
static int scan(const char *dir, const char *mask, item_t **out, int *count)
{
    *out = NULL;
    *count = 0;
    fatvol_dir_t *d = fatvol_opendir(dir);
    if (d == NULL)
        return NG_PATH_NOT_FOUND;

    static fatvol_entry_t e;
    char shown[NAME_MAX_LEN + 1];
    item_t *items = NULL;
    int n = 0, cap = 0;
    int r = NG_OK;
    while (fatvol_readdir(d, &e)) {
        if (e.name[0] == '.')
            continue;
        display_name(e.name, shown, sizeof(shown));
        if (!match(mask, shown))
            continue;
        if (n == cap) {
            cap = cap ? cap * 2 : 32;
            item_t *grown = realloc(items, cap * sizeof(*items));
            if (grown == NULL) {
                r = NG_IO_ERROR;
                break;
            }
            items = grown;
        }
        items[n] = (item_t){strdup(e.name), strdup(shown), e.is_dir, e.readonly, e.size, e.mtime};
        if (items[n].name == NULL || items[n].shown == NULL) {
            n++;
            r = NG_IO_ERROR;
            break;
        }
        n++;
    }
    fatvol_closedir(d);
    if (r != NG_OK) {
        free_items(items, n);
        return r;
    }
    if (n)
        qsort(items, n, sizeof(*items), item_cmp);
    *out = items;
    *count = n;
    return NG_OK;
}

typedef struct {
    uint8_t *buf;
    size_t len, cap;
    bool failed;
} text_t;

static void add_line(text_t *t, const char *line)
{
    size_t n = strlen(line);
    if (t->len + n + 1 > t->cap) {
        size_t cap = t->cap ? t->cap * 2 : 1024;
        while (cap < t->len + n + 1)
            cap *= 2;
        uint8_t *grown = realloc(t->buf, cap);
        if (grown == NULL) {
            t->failed = true;
            return;
        }
        t->buf = grown;
        t->cap = cap;
    }
    memcpy(t->buf + t->len, line, n);
    t->len += n;
    t->buf[t->len++] = NG_EOL;
}

int ngfs_listing(ng_vol_t *v, const uint8_t *spec, size_t len, bool machine, uint8_t **text, size_t *text_len)
{
    spec_t s;
    char dir[NG_PATH];
    const char *leaf;
    int r = split(v, spec, len, &s, dir, &leaf);
    if (r != NG_OK)
        return r;
    const char *mask = "*";
    if (leaf != NULL) {
        ng_ent_t hit;
        if (!has_wildcard(leaf) && lookup(dir, leaf, &hit) && hit.is_dir)
            strlcpy(dir, hit.path, sizeof(dir));
        else
            mask = leaf;
    }

    item_t *items;
    int n;
    r = scan(dir, mask, &items, &n);
    if (r != NG_OK)
        return r;

    text_t t = {0};
    char line[NAME_MAX_LEN + 40];
    for (int i = 0; i < n; i++) {
        const item_t *e = &items[i];
        if (machine) {
            struct tm tm;
            localtime_r(&e->mtime, &tm);
            snprintf(line, sizeof(line), "%c %08lX %04d-%02d-%02d %02d:%02d %s",
                     e->is_dir ? 'D' : e->locked ? 'L' : 'F', (unsigned long)(e->is_dir ? 0 : e->size),
                     tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, e->shown);
        } else if (e->is_dir) {
            snprintf(line, sizeof(line), "   <DIR> %s", e->shown);
        } else {
            snprintf(line, sizeof(line), "%c%7lu %s", e->locked ? '*' : ' ', (unsigned long)e->size, e->shown);
        }
        add_line(&t, line);
    }
    free_items(items, n);
    if (!machine) {
        uint32_t free_kb = 0, total_kb = 0;
        ngfs_free_kb(v, &free_kb, &total_kb);
        if (free_kb >= 10240)
            snprintf(line, sizeof(line), "%lu MB FREE", (unsigned long)(free_kb / 1024));
        else
            snprintf(line, sizeof(line), "%lu KB FREE", (unsigned long)free_kb);
        add_line(&t, line);
    }
    if (t.failed) {
        free(t.buf);
        return NG_IO_ERROR;
    }
    *text = t.buf;
    *text_len = t.len;
    return NG_OK;
}

/* --------------------------------------------------------------------- XIO */

// Every entry a (possibly wildcard) spec names; NOT_FOUND if none
static int matches(ng_vol_t *v, const uint8_t *spec, size_t len, ng_ent_t **out, int *count)
{
    spec_t s;
    char dir[NG_PATH];
    const char *leaf;
    *out = NULL;
    *count = 0;
    int r = split(v, spec, len, &s, dir, &leaf);
    if (r != NG_OK)
        return r;
    if (leaf == NULL)
        return NG_BAD_NAME;
    if (!has_wildcard(leaf)) {
        ng_ent_t *one = malloc(sizeof(*one));
        if (one == NULL)
            return NG_IO_ERROR;
        if (!lookup(dir, leaf, one)) {
            free(one);
            return NG_NOT_FOUND;
        }
        *out = one;
        *count = 1;
        return NG_OK;
    }
    item_t *items;
    int n;
    r = scan(dir, leaf, &items, &n);
    if (r != NG_OK)
        return r;
    if (n == 0) {
        free_items(items, n);
        return NG_NOT_FOUND;
    }
    ng_ent_t *ents = malloc(n * sizeof(*ents));
    if (ents == NULL) {
        free_items(items, n);
        return NG_IO_ERROR;
    }
    for (int i = 0; i < n; i++) {
        join(ents[i].path, sizeof(ents[i].path), dir, items[i].name);
        ents[i].is_dir = items[i].is_dir;
        ents[i].locked = items[i].locked;
        ents[i].size = items[i].size;
    }
    free_items(items, n);
    *out = ents;
    *count = n;
    return NG_OK;
}

static bool dir_empty(const char *dir)
{
    fatvol_dir_t *d = fatvol_opendir(dir);
    if (d == NULL)
        return false;
    static fatvol_entry_t e;
    bool empty = !fatvol_readdir(d, &e);
    fatvol_closedir(d);
    return empty;
}

static bool exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

static int do_rename(ng_vol_t *v, const uint8_t *spec, size_t len)
{
    size_t end = 0;
    while (end < len && spec[end] != 0 && spec[end] != NG_EOL)
        end++;
    const uint8_t *comma = memchr(spec, ',', end);
    if (comma == NULL)
        return NG_BAD_NAME;
    size_t old_len = comma - spec;
    const uint8_t *new_spec = comma + 1;
    size_t new_len = end - old_len - 1;
    while (new_len && new_spec[0] == ' ') {
        new_spec++;
        new_len--;
    }
    if (new_len == 0)
        return NG_BAD_NAME;

    ng_ent_t src, dst;
    int r = ngfs_resolve(v, spec, old_len, &src);
    if (r != NG_OK)
        return r;
    if (src.path[strlen(v->root)] == 0)
        return NG_LOCKED; // the root itself

    bool path = false;
    for (size_t i = 0; i < new_len; i++)
        path |= is_sep(new_spec[i]);
    if (path) {
        r = ngfs_resolve_new(v, new_spec, new_len, &dst);
        if (r != NG_OK)
            return r;
    } else {
        char name[NAME_MAX_LEN + 1];
        if (new_len > NAME_MAX_LEN)
            return NG_BAD_NAME;
        memcpy(name, new_spec, new_len);
        name[new_len] = 0;
        if (!is_valid_name(name))
            return NG_BAD_NAME;
        char dir[NG_PATH];
        strlcpy(dir, src.path, sizeof(dir));
        *strrchr(dir, '/') = 0;
        if (strlen(dir) + 1 + new_len + 1 > NG_PATH)
            return NG_BAD_NAME;
        join(dst.path, sizeof(dst.path), dir, name);
    }
    // FAT is case-insensitive: renaming to another spelling of itself is fine
    if (exists(dst.path) && strcasecmp(src.path, dst.path) != 0)
        return NG_EXISTS;
    if (src.locked && !src.is_dir)
        return NG_LOCKED;
    return rename(src.path, dst.path) == 0 ? NG_OK : ng_errno(errno);
}

static void set_cwd(ng_vol_t *v, const char *path)
{
    size_t root = strlen(v->root);
    strlcpy(v->cwd, path[root] == '/' ? path + root + 1 : "", sizeof(v->cwd));
}

int ngfs_special(ng_vol_t *v, int code, const uint8_t *spec, size_t len)
{
    ng_ent_t e;
    int r;
    switch (code) {
        case XIO_STATUS:
            r = ngfs_resolve(v, spec, len, &e);
            if (r == NG_OK && !e.is_dir && e.locked)
                r = NG_LOCKED;
            return r;

        case XIO_RENAME:
            return do_rename(v, spec, len);

        case XIO_DELETE:
        case XIO_LOCK:
        case XIO_UNLOCK: {
            ng_ent_t *list;
            int n;
            r = matches(v, spec, len, &list, &n);
            if (r != NG_OK)
                return r;
            if (code == XIO_DELETE) {
                int files = 0;
                for (int i = 0; i < n; i++) {
                    if (list[i].is_dir)
                        continue;
                    files++;
                    if (list[i].locked)
                        r = NG_LOCKED;
                }
                if (files == 0)
                    r = NG_NOT_FOUND;
                for (int i = 0; r == NG_OK && i < n; i++)
                    if (!list[i].is_dir && unlink(list[i].path) != 0)
                        r = ng_errno(errno);
            } else {
                for (int i = 0; r == NG_OK && i < n; i++)
                    if (fatvol_set_readonly(list[i].path, code == XIO_LOCK) != ESP_OK)
                        r = NG_IO_ERROR;
            }
            free(list);
            return r;
        }

        case XIO_CHDIR:
            r = resolve_dir(v, spec, len, &e);
            if (r == NG_OK)
                set_cwd(v, e.path);
            return r;

        case XIO_MKDIR:
            r = ngfs_resolve_new(v, spec, len, &e);
            if (r != NG_OK)
                return r;
            if (e.size != UINT32_MAX)
                return NG_EXISTS;
            return mkdir(e.path, 0777) == 0 ? NG_OK : ng_errno(errno);

        case XIO_RMDIR: {
            r = resolve_dir(v, spec, len, &e);
            if (r != NG_OK)
                return r;
            size_t root = strlen(v->root);
            if (e.path[root] == 0 || !dir_empty(e.path))
                return NG_LOCKED;
            if (rmdir(e.path) != 0)
                return ng_errno(errno);
            // Leaving a removed directory: go to its parent
            const char *rel = e.path + root + 1;
            size_t n = strlen(rel);
            if (strncmp(v->cwd, rel, n) == 0 && (v->cwd[n] == 0 || v->cwd[n] == '/')) {
                char parent[NG_PATH];
                strlcpy(parent, e.path, sizeof(parent));
                *strrchr(parent, '/') = 0;
                set_cwd(v, parent);
            }
            return NG_OK;
        }

        default:
            return NG_NOT_IMPLEMENTED;
    }
}

void ngfs_getcwd(ng_vol_t *v, char *out, size_t size)
{
    char shown[NG_CWD];
    display_name(v->cwd, shown, sizeof(shown));
    // display_name turns '/' into '?': put the separators back
    for (size_t i = 0, j = 0; v->cwd[i]; i++) {
        unsigned char c = v->cwd[i];
        if (c >= 0x80 && c < 0xC0)
            continue;
        if (c == '/')
            shown[j] = '/';
        j++;
    }
    snprintf(out, size, "/%s", shown);
}

int ngfs_free_kb(ng_vol_t *v, uint32_t *free_kb, uint32_t *total_kb)
{
    return fatvol_free_kb(v->root, free_kb, total_kb) == ESP_OK ? NG_OK : NG_IO_ERROR;
}
