// Internals shared by the pclink-ng files of this component.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

// CIO result codes (DESIGN.md 3.9)
enum {
    NG_OK = 1,
    NG_LAST = 3,
    NG_BAD_COMMAND = 0x84,
    NG_NOT_OPEN = 0x85,
    NG_WRITE_ONLY = 0x83,
    NG_READ_ONLY = 0x87,
    NG_EOF = 0x88,
    NG_NOT_IMPLEMENTED = 0x92,
    NG_PATH_NOT_FOUND = 0x96,
    NG_EXISTS = 0x97,
    NG_BAD_UNIT = 0xA0,
    NG_DISK_FULL = 0xA2,
    NG_BAD_NAME = 0xA5,
    NG_BAD_POSITION = 0xA6,
    NG_LOCKED = 0xA7,
    NG_NOT_FOUND = 0xAA,
    NG_OUTSIDE_ROOT = 0xAB,
    NG_IO_ERROR = 0xAD,
};

// XIO codes (DESIGN.md 3.5)
enum {
    XIO_STATUS = 0x0D,
    XIO_RENAME = 0x20,
    XIO_DELETE = 0x21,
    XIO_LOCK = 0x23,
    XIO_UNLOCK = 0x24,
    XIO_CHDIR = 0x29,
    XIO_MKDIR = 0x2A,
    XIO_RMDIR = 0x2B,
    XIO_GETCWD = 0x30,
    XIO_DFREE = 0x31,
};

#define NG_EOL 0x9B
#define NG_PATH 320 // a VFS path: "/usb/" + folders + name
#define NG_CWD 256

int ng_errno(int e); // errno -> CIO code

// One unit: a mounted FAT volume and its current directory.
typedef struct {
    bool on;
    char root[16];    // "/usb"
    char cwd[NG_CWD]; // host names below root, '/'-separated, "" at the root
} ng_vol_t;

// A resolved directory entry
typedef struct {
    char path[NG_PATH]; // VFS path
    bool is_dir;
    bool locked;
    uint32_t size;
} ng_ent_t;

// spec: what follows "Hn:", ending at EOL, NUL or len
int ngfs_resolve(ng_vol_t *v, const uint8_t *spec, size_t len, ng_ent_t *out);     // must exist
int ngfs_resolve_new(ng_vol_t *v, const uint8_t *spec, size_t len, ng_ent_t *out); // may exist
int ngfs_listing(ng_vol_t *v, const uint8_t *spec, size_t len, bool machine, uint8_t **text, size_t *text_len);
int ngfs_special(ng_vol_t *v, int code, const uint8_t *spec, size_t len);
void ngfs_getcwd(ng_vol_t *v, char *out, size_t size);
int ngfs_free_kb(ng_vol_t *v, uint32_t *free_kb, uint32_t *total_kb);

// xexfix.c: the XEX with the bytes aimed at the handler's pages moved
// (DESIGN.md 3.10). Returns a new malloc'd buffer, or NULL to serve it unchanged.
uint8_t *ng_xex_relocate(const uint8_t *data, size_t len, uint8_t handler_page, size_t *out_len);

// ngboot.c: the menu served as H:@MENU, NULL if none
const uint8_t *ng_menu(size_t *len);
