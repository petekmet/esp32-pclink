#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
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

// Logs how long raw sector reads and a root listing take (diagnostics).
void sdcard_benchmark(void);

// Directory listings and the read-only bit of the mounted card: see fatvol.h.
