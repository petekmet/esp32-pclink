#include "sdcard.h"

#include <stdio.h>
#include <string.h>

#include "diskio_impl.h"
#include "diskio_sdmmc.h"
#include "driver/sdspi_host.h"
#include "esp_log.h"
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

esp_err_t sdcard_set_readonly(const char *vfs_path, bool readonly)
{
    size_t root = strlen(SDCARD_MOUNT_POINT);
    if (!s_card || strncmp(vfs_path, SDCARD_MOUNT_POINT, root) != 0)
        return ESP_ERR_INVALID_ARG;

    char fat_path[300];
    snprintf(fat_path, sizeof(fat_path), "%s%s", s_drive, vfs_path + root);
    FRESULT res = f_chmod(fat_path, readonly ? AM_RDO : 0, AM_RDO);
    return res == FR_OK ? ESP_OK : ESP_FAIL;
}
