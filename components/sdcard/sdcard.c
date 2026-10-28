#include "sdcard.h"

#include <stdio.h>
#include <stdlib.h>
#include "esp_heap_caps.h"
#include <string.h>

#include "diskio_impl.h"
#include "diskio_sdmmc.h"
#include "driver/sdspi_host.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "ff.h"
#include "sdmmc_cmd.h"

static const char *TAG = "sdcard";

static sdcard_pins_t s_pins;
static sdmmc_host_t s_host = SDSPI_HOST_DEFAULT();
static sdmmc_card_t *s_card;
static char s_drive[8]; // FatFs drive prefix of the mounted card, e.g. "0:"

esp_err_t sdcard_init(const sdcard_pins_t *pins)
{
    s_pins = *pins;

    // sdspi waits up to 40 ms before every command for MISO to read high. GPIO2
    // (MISO here) has a boot pull-down, so without a pull-up each command waits
    // out that timeout. The internal pull-ups stand in for missing external ones.
    gpio_pullup_en(s_pins.miso);
    gpio_pulldown_dis(s_pins.miso);
    gpio_pullup_en(s_pins.mosi);
    gpio_pullup_en(s_pins.cs);

    spi_bus_config_t bus = {
        .mosi_io_num = s_pins.mosi,
        .miso_io_num = s_pins.miso,
        .sclk_io_num = s_pins.sck,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 4000,
    };
    return spi_bus_initialize(s_host.slot, &bus, SDSPI_DEFAULT_DMA);
}

esp_err_t sdcard_mount(void)
{
    if (s_card)
        return ESP_OK;

    esp_vfs_fat_sdmmc_mount_config_t mount = {
        .format_if_mount_failed = false,
        // 16 PCLINK handles plus the volume label file
        .max_files = 18,
        .allocation_unit_size = 16 * 1024,
    };
    sdspi_device_config_t slot = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot.gpio_cs = s_pins.cs;
    slot.host_id = s_host.slot;

    esp_err_t err = esp_vfs_fat_sdspi_mount(SDCARD_MOUNT_POINT, &s_host, &slot, &mount, &s_card);
    if (err != ESP_OK) {
        s_card = NULL;
        return err;
    }

    snprintf(s_drive, sizeof(s_drive), "%u:", ff_diskio_get_pdrv_card(s_card));
    sdmmc_card_print_info(stdout, s_card);
    ESP_LOGI(TAG, "mounted at %s (FatFs drive %s)", SDCARD_MOUNT_POINT, s_drive);
    return ESP_OK;
}

void sdcard_unmount(void)
{
    if (!s_card)
        return;
    esp_vfs_fat_sdcard_unmount(SDCARD_MOUNT_POINT, s_card);
    s_card = NULL;
    ESP_LOGI(TAG, "unmounted");
}

bool sdcard_is_mounted(void)
{
    return s_card != NULL;
}

bool sdcard_present(void)
{
    return s_card && sdmmc_get_status(s_card) == ESP_OK;
}

// "/sd/GAMES" -> "0:/GAMES"; false when the path is not on the mounted card
static bool fat_path(const char *vfs_path, char *out, size_t size)
{
    size_t root = strlen(SDCARD_MOUNT_POINT);
    if (!s_card || strncmp(vfs_path, SDCARD_MOUNT_POINT, root) != 0)
        return false;
    const char *rest = vfs_path + root;
    int n = snprintf(out, size, "%s%s", s_drive, *rest ? rest : "/");
    return n > 0 && (size_t)n < size;
}

esp_err_t sdcard_set_readonly(const char *vfs_path, bool readonly)
{
    char path[300];
    if (!fat_path(vfs_path, path, sizeof(path)))
        return ESP_ERR_INVALID_ARG;

    FRESULT res = f_chmod(path, readonly ? AM_RDO : 0, AM_RDO);
    return res == FR_OK ? ESP_OK : ESP_FAIL;
}

struct sdcard_dir {
    FF_DIR dir;
    FILINFO info;
};

sdcard_dir_t *sdcard_opendir(const char *vfs_path)
{
    char path[300];
    if (!fat_path(vfs_path, path, sizeof(path)))
        return NULL;

    sdcard_dir_t *d = calloc(1, sizeof(*d));
    if (d == NULL)
        return NULL;
    if (f_opendir(&d->dir, path) != FR_OK) {
        free(d);
        return NULL;
    }
    return d;
}

static time_t fat_time(WORD fdate, WORD ftime)
{
    if (fdate == 0)
        return 0;
    struct tm tm = {
        .tm_year = (fdate >> 9) + 80,
        .tm_mon = ((fdate >> 5) & 0x0f) - 1,
        .tm_mday = fdate & 0x1f,
        .tm_hour = ftime >> 11,
        .tm_min = (ftime >> 5) & 0x3f,
        .tm_sec = (ftime & 0x1f) * 2,
        .tm_isdst = -1,
    };
    return mktime(&tm);
}

bool sdcard_readdir(sdcard_dir_t *d, sdcard_entry_t *e)
{
    if (f_readdir(&d->dir, &d->info) != FR_OK || d->info.fname[0] == 0)
        return false;

    strlcpy(e->name, d->info.fname, sizeof(e->name));
    e->size = d->info.fsize;
    e->mtime = fat_time(d->info.fdate, d->info.ftime);
    e->is_dir = (d->info.fattrib & AM_DIR) != 0;
    e->readonly = (d->info.fattrib & AM_RDO) != 0;
    return true;
}

void sdcard_rewinddir(sdcard_dir_t *d)
{
    f_readdir(&d->dir, NULL);
}

void sdcard_closedir(sdcard_dir_t *d)
{
    if (d == NULL)
        return;
    f_closedir(&d->dir);
    free(d);
}

void sdcard_benchmark(void)
{
    if (!s_card)
        return;

    uint8_t *buf = heap_caps_malloc(512 * 8, MALLOC_CAP_DMA);
    if (buf == NULL)
        return;

    int64_t t = esp_timer_get_time();
    for (int i = 0; i < 32; i++)
        sdmmc_read_sectors(s_card, buf, 1000 + i, 1);
    int64_t single = esp_timer_get_time() - t;

    t = esp_timer_get_time();
    for (int i = 0; i < 4; i++)
        sdmmc_read_sectors(s_card, buf, 2000 + i * 8, 8);
    int64_t multi = esp_timer_get_time() - t;
    free(buf);

    FF_DIR dir;
    FILINFO info;
    char root[sizeof(s_drive) + 2];
    snprintf(root, sizeof(root), "%s/", s_drive);
    int entries = 0;
    t = esp_timer_get_time();
    if (f_opendir(&dir, root) == FR_OK) {
        while (f_readdir(&dir, &info) == FR_OK && info.fname[0])
            entries++;
        f_closedir(&dir);
    }
    int64_t list = esp_timer_get_time() - t;

    ESP_LOGI(TAG, "bench: 32 single-sector reads %lld ms, 32 sectors in 8-sector reads %lld ms, "
             "root listing %d entries %lld ms",
             single / 1000, multi / 1000, entries, list / 1000);
}
