#pragma once

/*
 * SSD1306 128x64 status display: eight text lines of sixteen characters in
 * an Atari-style 8x8 font. All calls are safe without a display; they just
 * do nothing. A line is sent to the display only when it changed.
 */

#include <stdbool.h>
#include <stdint.h>
#include "driver/gpio.h"
#include "esp_err.h"

#define OLED_LINES 8
#define OLED_COLS 16

// Probes the display at 0x3C (then 0x3D). ESP_ERR_NOT_FOUND when nothing answers.
esp_err_t oled_init(gpio_num_t sda, gpio_num_t scl);

// Sets one line (0-7); longer text is cut off. Inverse draws it light on dark
// the other way round, like an Atari inverse-video title.
void oled_line(int line, bool inverse, const char *fmt, ...) __attribute__((format(printf, 3, 4)));

// A progress bar across a whole line, filled done/total; total 0 clears the line.
void oled_bar(int line, uint32_t done, uint32_t total);
