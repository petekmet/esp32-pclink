#pragma once

/*
 * The web page on the home network: a file manager for the stick and the
 * floppy, and updates of the firmware and of the Atari files in flash
 * (hng.boot, menu.xex). It starts once WiFi has connected, at
 * http://esp32-pclink.local/ (mDNS) or the board's IP address.
 *
 * File access takes the PCLINK lock one small piece at a time, so the Atari
 * can go on using the same disk, and FatFs' file lock refuses to delete or
 * overwrite a file that the Atari has open.
 */

#include <stdbool.h>

typedef struct {
    // A file was written through the page (path like "/fd/WIFI.TXT")
    void (*file_written)(const char *path);
    // Before a restart into new firmware: commit what the Atari wrote
    void (*before_restart)(void);
} webui_config_t;

void webui_init(const webui_config_t *cfg);

// Called with every mount and unmount, before the volume goes away, so a
// transfer to it is closed first. unit is 1.. (PCL1:/H1:).
void webui_volume_changed(bool mounted, const char *mount_point, int unit);

// Call once a second: starts the server when WiFi first connects, and
// confirms new firmware (or rolls it back) once it has shown it works.
void webui_tick(void);

// The address to show, "" until the server is up.
const char *webui_address(void);
