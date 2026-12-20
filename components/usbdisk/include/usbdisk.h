#pragma once

/*
 * USB mass storage (Bulk-Only, e.g. a flash stick) on the S3's USB host port,
 * mounted at USBDISK_MOUNT_POINT when plugged in.
 */

#include <stdbool.h>
#include "esp_err.h"

#define USBDISK_MOUNT_POINT "/usb"

// Called from the USB task after a stick is mounted (mounted = true) and
// before it is unmounted (mounted = false; the files are still reachable).
typedef void (*usbdisk_cb_t)(bool mounted, const char *mount_point);

// Starts the USB host stack and the MSC driver. Mounting happens on hot-plug.
esp_err_t usbdisk_init(usbdisk_cb_t cb);

bool usbdisk_is_mounted(void);
