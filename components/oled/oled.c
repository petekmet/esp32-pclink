#include "oled.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "driver/i2c_master.h"
#include "esp_log.h"
#include "font_atari8x8.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "oled";

#define WIDTH 128

static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_dev;
static SemaphoreHandle_t s_lock;
static uint8_t s_shown[OLED_LINES][WIDTH]; // what each 8-row page shows now

static esp_err_t cmds(const uint8_t *c, size_t n)
{
    uint8_t buf[32] = {0x00}; // control byte: command stream
    if (n > sizeof(buf) - 1)
        return ESP_ERR_INVALID_SIZE;
    memcpy(buf + 1, c, n);
    return i2c_master_transmit(s_dev, buf, n + 1, 50);
}

// Sends one page when it differs from what is shown
static void put_page(int page, const uint8_t *px)
{
    if (s_dev == NULL || page < 0 || page >= OLED_LINES)
        return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (memcmp(s_shown[page], px, WIDTH) != 0) {
        uint8_t buf[1 + WIDTH] = {0x40}; // control byte: data stream
        memcpy(buf + 1, px, WIDTH);
        const uint8_t window[] = {0x21, 0, WIDTH - 1, 0x22, (uint8_t)page, (uint8_t)page};
        if (cmds(window, sizeof(window)) == ESP_OK && i2c_master_transmit(s_dev, buf, sizeof(buf), 50) == ESP_OK)
            memcpy(s_shown[page], px, WIDTH);
    }
    xSemaphoreGive(s_lock);
}

esp_err_t oled_init(gpio_num_t sda, gpio_num_t scl)
{
    if (sda < 0 || scl < 0)
        return ESP_ERR_NOT_FOUND;

    i2c_master_bus_config_t bus = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = sda,
        .scl_io_num = scl,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    esp_err_t err = i2c_new_master_bus(&bus, &s_bus);
    if (err != ESP_OK)
        return err;

    uint16_t addr = 0;
    if (i2c_master_probe(s_bus, 0x3C, 50) == ESP_OK)
        addr = 0x3C;
    else if (i2c_master_probe(s_bus, 0x3D, 50) == ESP_OK)
        addr = 0x3D;
    if (!addr) {
        ESP_LOGW(TAG, "no SSD1306 on SDA %d / SCL %d", sda, scl);
        i2c_del_master_bus(s_bus);
        s_bus = NULL;
        return ESP_ERR_NOT_FOUND;
    }

    i2c_device_config_t dev = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = addr,
        .scl_speed_hz = 400000,
    };
    err = i2c_master_bus_add_device(s_bus, &dev, &s_dev);
    if (err != ESP_OK)
        return err;

    static const uint8_t init[] = {
        0xAE,       // display off
        0xD5, 0x80, // clock divide
        0xA8, 0x3F, // multiplex 64
        0xD3, 0x00, // display offset 0
        0x40,       // start line 0
        0x8D, 0x14, // charge pump on
        0x20, 0x00, // horizontal addressing
        0xA1,       // segment remap (column 127 = SEG0)
        0xC8,       // COM scan descending
        0xDA, 0x12, // COM pins for 128x64 (alternative, no remap)
        0x81, 0xCF, // contrast
        0xD9, 0xF1, // precharge
        0xDB, 0x40, // VCOMH
        0xA4,       // follow RAM
        0xA6,       // normal, not inverted
        0xAF,       // display on
    };
    err = cmds(init, sizeof(init));
    if (err != ESP_OK) {
        s_dev = NULL;
        return err;
    }

    s_lock = xSemaphoreCreateMutex();
    // Mark every page dirty so the first draw clears whatever RAM held at power-on
    memset(s_shown, 0xA5, sizeof(s_shown));
    for (int i = 0; i < OLED_LINES; i++)
        oled_line(i, false, "%s", "");
    ESP_LOGI(TAG, "SSD1306 128x64 at 0x%02X", addr);
    return ESP_OK;
}

void oled_line(int line, bool inverse, const char *fmt, ...)
{
    if (s_dev == NULL || line < 0 || line >= OLED_LINES)
        return;

    char text[OLED_COLS + 1];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);

    uint8_t px[WIDTH] = {0};
    for (int i = 0; text[i] && i < OLED_COLS; i++) {
        unsigned char ch = (unsigned char)text[i];
        if (ch < 0x20 || ch > 0x7E)
            ch = '?';
        memcpy(px + i * 8, font_atari8x8[ch - 0x20], 8);
    }
    if (inverse)
        for (int i = 0; i < WIDTH; i++)
            px[i] = ~px[i];
    put_page(line, px);
}

void oled_bar(int line, uint32_t done, uint32_t total)
{
    if (s_dev == NULL)
        return;
    uint8_t px[WIDTH] = {0};
    if (total) {
        if (done > total)
            done = total;
        int fill = (int)((uint64_t)done * (WIDTH - 4) / total);
        // a frame rows 1-6 with a two-pixel margin, filled rows 2-5
        for (int x = 1; x < WIDTH - 1; x++)
            px[x] = 0x42; // top and bottom edge
        px[0] = px[WIDTH - 1] = 0x7E;
        for (int x = 0; x < fill; x++)
            px[2 + x] |= 0x3C;
    }
    put_page(line, px);
}
