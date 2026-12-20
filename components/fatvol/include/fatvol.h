#pragma once

/*
 * The FAT volumes PCLINK serves (USB stick, USB floppy, SD card), whichever
 * driver mounted them. Directory listings and the read-only bit go to FatFs
 * directly: the VFS has no chmod(), and stat() per entry rescans the directory.
 */

#include <stdbool.h>
#include <stdint.h>
#include <time.h>
#include "esp_err.h"

#define FATVOL_MAX 4

// Called by a storage driver after mounting: the VFS mount point ("/usb")
// and the FatFs drive prefix of the volume ("0:").
void fatvol_set(const char *mount_point, const char *drive);
// Called before unmounting.
void fatvol_clear(const char *mount_point);

// True when path is exactly the mount point of a mounted volume ("/usb").
bool fatvol_is_root(const char *path);

// Sets or clears the FAT read-only attribute of a file under a mount point.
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

// Logs the root directory of a mounted volume and how long listing it took.
void fatvol_benchmark(const char *mount_point);

// Free and total space of the volume under a mount point, in KB. The first
// call after mounting may scan the FAT, later ones use FatFs's cached count.
esp_err_t fatvol_free_kb(const char *vfs_path, uint32_t *free_kb, uint32_t *total_kb);
