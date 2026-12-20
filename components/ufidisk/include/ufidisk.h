#pragma once

/*
 * USB floppy drive (mass storage, UFI command set, CBI transport) on the S3's
 * USB host port. ESP-IDF's usb_host_msc only speaks Bulk-Only, so this driver
 * does its own CBI: commands as class requests on EP0 (ADSC), data on the bulk
 * pipes, status on the interrupt pipe. The disk is mounted at
 * UFIDISK_MOUNT_POINT when a FAT formatted disk is in the drive, and
 * unmounted when it is taken out or the drive is unplugged.
 *
 * The USB host library must be installed first (usbdisk_init does that).
 */

#include <stdbool.h>
#include "esp_err.h"

#define UFIDISK_MOUNT_POINT "/fd"

// Called from the floppy task after a disk is mounted (mounted = true) and
// before it is unmounted (mounted = false; the files are still reachable).
typedef void (*ufidisk_cb_t)(bool mounted, const char *mount_point);

esp_err_t ufidisk_init(ufidisk_cb_t cb);

// While quiet, an empty drive is not polled for a disk (each poll ticks the
// head); a mounted disk is still checked for removal.
void ufidisk_set_quiet(bool quiet);

bool ufidisk_is_mounted(void);
