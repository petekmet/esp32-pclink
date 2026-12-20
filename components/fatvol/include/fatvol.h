#pragma once

/*
 * The FAT volume PCL1: is served from, whichever driver mounted it (SD card or
 * USB mass storage). Directory listings and the read-only bit go to FatFs
 * directly: the VFS has no chmod(), and stat() per entry rescans the directory.
 */

#include <stdbool.h>
#include <stdint.h>
#include <time.h>
#include "esp_err.h"

// Called by the storage driver after mounting: the VFS mount point ("/usb")
// and the FatFs drive prefix of the volume ("0:").
void fatvol_set(const char *mount_point, const char *drive);
// Called before unmounting.
void fatvol_clear(void);

// The current mount point, or NULL when no volume is mounted.
const char *fatvol_mount_point(void);

// Sets or clears the FAT read-only attribute of a file under the mount point.
esp_err_t fatvol_set_readonly(const char *vfs_path, bool readonly);

typedef struct fatvol_dir fatvol_dir_t;

typedef struct {
    char name[256];
    uint32_t size;
    time_t mtime;
    bool is_dir;
    bool readonly;
} fatvol_entry_t;

fatvol_dir_t *fatvol_opendir(const char *vfs_path);
bool fatvol_readdir(fatvol_dir_t *dir, fatvol_entry_t *entry);
void fatvol_rewinddir(fatvol_dir_t *dir);
void fatvol_closedir(fatvol_dir_t *dir);

// Logs how long a root listing takes (diagnostics).
void fatvol_benchmark(void);
