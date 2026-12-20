#pragma once

/*
 * The last SIO operation, as the handlers report it, for the display.
 * Reporting only copies a few bytes under a spinlock, so the SIO task can
 * call it on every command without missing a deadline.
 */

#include <stdint.h>

#define STATUS_NO_POS UINT32_MAX

typedef struct {
    char dev[6];   // "PCL1", "H2", "D1"
    char op[8];    // "READ", "OPEN", ...
    char file[96]; // the file or folder it was about, "" for none
    uint32_t pos;  // STATUS_NO_POS when the operation has no position
    uint32_t len;
    int err;       // 0 for success, else the Atari error code
    uint32_t seq;  // goes up with every report, 0 before the first
} status_t;

// file NULL keeps the file of the previous report.
void status_report(const char *dev, int unit, const char *op, const char *file, uint32_t pos, uint32_t len,
                   int err);

void status_get(status_t *out);
