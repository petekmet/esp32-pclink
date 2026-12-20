#include "oled.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "driver/i2c_master.h"
#include "esp_log.h"
#include "font5x7.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "oled";

#define WIDTH 128
#define PAGES 4 // 32 rows, one 8-row page per text line

static i2c_master_bus_handle_t s_bus;
static i2c_master_dev_handle_t s_dev;
static SemaphoreHandle_t s_lock;

static esp_err_t cmds(const uint8_t *c, size_t n)
{
    uint8_t buf[16] = {0x00}; // control byte: command stream
    if (n > sizeof(buf) - 1)
        return ESP_ERR_INVALID_SIZE;
    memcpy(buf + 1, c, n);
    return i2c_master_transmit(s_dev, buf, n + 1, 50);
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

    static const uint8_t init1[] = {
        0xAE,       // display off
        0xD5, 0x80, // clock divide
        0xA8, 0x1F, // multiplex 32
        0xD3, 0x00, // display offset 0
        0x40,       // start line 0
        0x8D, 0x14, // charge pump on
        0x20, 0x00, // horizontal addressing
    };
    static const uint8_t init2[] = {
        0xA1,       // segment remap (column 127 = SEG0)
        0xC8,       // COM scan descending
        0xDA, 0x02, // COM pins for 128x32
        0x81, 0x8F, // contrast
        0xD9, 0xF1, // precharge
        0xDB, 0x40, // VCOMH
        0xA4,       // follow RAM
        0xA6,       // normal, not inverted
        0xAF,       // display on
    };
    err = cmds(init1, sizeof(init1));
    if (err == ESP_OK)
        err = cmds(init2, sizeof(init2));
    if (err != ESP_OK)
        return err;

    s_lock = xSemaphoreCreateMutex();
    for (int i = 0; i < OLED_LINES; i++)
        oled_line(i, "%s", "");
    ESP_LOGI(TAG, "SSD1306 at 0x%02X", addr);
    return ESP_OK;
}

void oled_line(int line, const char *fmt, ...)
{
    if (s_dev == NULL || line < 0 || line >= OLED_LINES)
        return;

    char text[OLED_COLS + 1];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);

    uint8_t buf[1 + WIDTH] = {0x40}; // control byte: data stream
    uint8_t *px = buf + 1;
    for (int i = 0; text[i] && i < OLED_COLS; i++) {
        unsigned char ch = (unsigned char)text[i];
        if (ch < 0x20 || ch > 0x7E)
            ch = '?';
        memcpy(px + i * 6, font5x7[ch - 0x20], 5);
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    const uint8_t window[] = {0x21, 0, WIDTH - 1, 0x22, (uint8_t)line, (uint8_t)line};
    if (cmds(window, sizeof(window)) == ESP_OK)
        i2c_master_transmit(s_dev, buf, sizeof(buf), 50);
    xSemaphoreGive(s_lock);
}
