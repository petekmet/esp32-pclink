#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>
#include "driver/gpio.h"
#include "esp_err.h"

#define SDCARD_MOUNT_POINT "/sd"

typedef struct {
    gpio_num_t miso;
    gpio_num_t mosi;
    gpio_num_t sck;
    gpio_num_t cs;
} sdcard_pins_t;

// Sets up the SPI bus once. Call before sdcard_mount().
esp_err_t sdcard_init(const sdcard_pins_t *pins);

// Mounts the card's FAT volume at SDCARD_MOUNT_POINT.
esp_err_t sdcard_mount(void);
void sdcard_unmount(void);
bool sdcard_is_mounted(void);

// Quick card probe: false when a mounted card stopped answering (pulled out).
bool sdcard_present(void);

// Sets or clears the FAT read-only attribute of a file under SDCARD_MOUNT_POINT.
// The VFS has no chmod(), so this goes to FatFs directly.
esp_err_t sdcard_set_readonly(const char *vfs_path, bool readonly);

// Logs how long raw sector reads and a root listing take (diagnostics).
void sdcard_benchmark(void);

// Directory listing straight from FatFs. Each entry comes with its size, time and
// attributes, so callers need no stat() per file (each of those rescans the directory).
typedef struct sdcard_dir sdcard_dir_t;

typedef struct {
    char name[256];
    uint32_t size;
    time_t mtime;
    bool is_dir;
    bool readonly;
} sdcard_entry_t;

sdcard_dir_t *sdcard_opendir(const char *vfs_path);
bool sdcard_readdir(sdcard_dir_t *dir, sdcard_entry_t *entry);
void sdcard_rewinddir(sdcard_dir_t *dir);
void sdcard_closedir(sdcard_dir_t *dir);
