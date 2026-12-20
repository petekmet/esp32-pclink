#pragma once

/*
 * SSD1306 128x32 status display: four text lines of 21 characters.
 * All calls are safe without a display; they just do nothing.
 */

#include <stdbool.h>
#include "driver/gpio.h"
#include "esp_err.h"

#define OLED_LINES 4
#define OLED_COLS 21

// Probes the display at 0x3C (then 0x3D). ESP_ERR_NOT_FOUND when nothing answers.
esp_err_t oled_init(gpio_num_t sda, gpio_num_t scl);

// Sets one line (0-3) and redraws it; longer text is cut off.
void oled_line(int line, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
