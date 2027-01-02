/*
 * The handler's boot image and menu, kept on a FAT partition in the ESP32's
 * own flash, and the D1: that serves the boot image (DESIGN.md 4.3): drive
 * status and 128-byte sector reads, read-only, like pclink-ng's BootDisk.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "ng.h"
#include "ng_int.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "pclink.h"
#include "status.h"
#include "sdkconfig.h"

static const char *TAG = "ng";

#define PARTITION "atari"
#define SECTOR 128
#define BOOT_SECTORS 720
#define MAX_FILE (64 * 1024)
#define NVS_NS "pclink"
#define NVS_KEY "ngboot"

#ifndef CONFIG_PCL_NG_BOOT_DEFAULT
#define CONFIG_PCL_NG_BOOT_DEFAULT 1
#endif

static bool s_mounted;
static uint8_t *s_boot; // padded to whole sectors
static size_t s_boot_len;
static uint8_t *s_menu;
static size_t s_menu_len;
static bool s_boot_on = CONFIG_PCL_NG_BOOT_DEFAULT;
static SemaphoreHandle_t s_files_lock;

static uint8_t *read_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL)
        return NULL;
    struct stat st;
    uint8_t *buf = NULL;
    if (fstat(fileno(f), &st) == 0 && st.st_size > 0 && st.st_size <= MAX_FILE) {
        buf = malloc(st.st_size);
        if (buf && fread(buf, 1, st.st_size, f) != (size_t)st.st_size) {
            free(buf);
            buf = NULL;
        }
        *len = st.st_size;
    }
    fclose(f);
    return buf;
}

// A boot record: byte 1 is the number of sectors the OS loads
static uint8_t *as_boot_image(uint8_t *data, size_t len, size_t *out_len)
{
    size_t sectors = data[1] ? data[1] : 256;
    if (len < 6 || len > sectors * SECTOR) {
        ESP_LOGW(TAG, NG_BOOT_FILE ": not a boot record (%u bytes, header says %u sectors)",
                 (unsigned)len, (unsigned)sectors);
        free(data);
        return NULL;
    }
    size_t padded = (len + SECTOR - 1) / SECTOR * SECTOR;
    uint8_t *img = realloc(data, padded);
    if (img == NULL) {
        free(data);
        return NULL;
    }
    memset(img + len, 0, padded - len);
    *out_len = padded;
    return img;
}

static void load(void)
{
    size_t blen = 0, mlen = 0;
    uint8_t *boot = read_file(NG_FLASH_MOUNT "/" NG_BOOT_FILE, &blen);
    if (boot)
        boot = as_boot_image(boot, blen, &blen);
    uint8_t *menu = read_file(NG_FLASH_MOUNT "/" NG_MENU_FILE, &mlen);

    pclink_lock();
    free(s_boot);
    free(s_menu);
    s_boot = boot, s_boot_len = boot ? blen : 0;
    s_menu = menu, s_menu_len = menu ? mlen : 0;
    pclink_unlock();

    ESP_LOGI(TAG, "flash: %s %u bytes, %s %u bytes", NG_BOOT_FILE, (unsigned)s_boot_len, NG_MENU_FILE,
             (unsigned)s_menu_len);
}

void ng_files_init(void)
{
    s_files_lock = xSemaphoreCreateMutex();
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        uint8_t on;
        if (nvs_get_u8(h, NVS_KEY, &on) == ESP_OK)
            s_boot_on = on;
        nvs_close(h);
    }

    const esp_vfs_fat_mount_config_t cfg = {
        .format_if_mount_failed = true,
        .max_files = 2,
        .allocation_unit_size = 4096,
    };
    wl_handle_t wl;
    esp_err_t err = esp_vfs_fat_spiflash_mount_rw_wl(NG_FLASH_MOUNT, PARTITION, &cfg, &wl);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "flash partition '" PARTITION "': %s", esp_err_to_name(err));
        return;
    }
    s_mounted = true;
    load();
}

// update_one() and ng_files_install() both write the partition, under s_files_lock

// Replaces name in flash with data, through a temporary file so a reset
// halfway keeps the old one. Call with s_files_lock held.
static bool write_flash_file(const char *name, const uint8_t *data, size_t len)
{
    char dst[48];
    snprintf(dst, sizeof(dst), NG_FLASH_MOUNT "/%s", name);
    const char *tmp = NG_FLASH_MOUNT "/new.tmp";

    bool ok = false;
    FILE *f = fopen(tmp, "wb");
    if (f) {
        ok = fwrite(data, 1, len, f) == len;
        ok = fclose(f) == 0 && ok;
    }
    if (ok) {
        unlink(dst);
        ok = rename(tmp, dst) == 0;
    } else {
        unlink(tmp);
    }
    return ok;
}

// Copies name from the root of mount_point into flash if it differs
static bool update_one(const char *mount_point, const char *name)
{
    char src[48], dst[48];
    snprintf(src, sizeof(src), "%s/%s", mount_point, name);
    snprintf(dst, sizeof(dst), NG_FLASH_MOUNT "/%s", name);

    size_t len, have_len = 0;
    uint8_t *data = read_file(src, &len);
    if (data == NULL)
        return false;
    uint8_t *have = read_file(dst, &have_len);
    bool same = have && have_len == len && memcmp(have, data, len) == 0;
    free(have);
    if (same) {
        free(data);
        return false;
    }

    bool ok = write_flash_file(name, data, len);
    free(data);
    if (ok)
        ESP_LOGI(TAG, "%s copied to flash (%u bytes)", src, (unsigned)len);
    else
        ESP_LOGE(TAG, "copying %s to flash failed", src);
    return ok;
}

void ng_files_update_from(const char *mount_point)
{
    if (!s_mounted)
        return;
    xSemaphoreTake(s_files_lock, portMAX_DELAY);
    bool changed = update_one(mount_point, NG_BOOT_FILE);
    changed |= update_one(mount_point, NG_MENU_FILE);
    if (changed)
        load();
    xSemaphoreGive(s_files_lock);
}

const char *ng_files_install(const char *name, const uint8_t *data, size_t len)
{
    bool boot = strcmp(name, NG_BOOT_FILE) == 0;
    if (!boot && strcmp(name, NG_MENU_FILE) != 0)
        return "only " NG_BOOT_FILE " and " NG_MENU_FILE " go into flash";
    if (!s_mounted)
        return "the flash partition is not mounted";
    if (len == 0 || len > MAX_FILE)
        return "file is empty or larger than 64 KB";
    if (boot) {
        size_t sectors = data[1] ? data[1] : 256;
        if (len < 6 || len > sectors * SECTOR)
            return NG_BOOT_FILE " is not a boot record";
    } else if (len < 6 || data[0] != 0xFF || data[1] != 0xFF) {
        return NG_MENU_FILE " is not an Atari executable (no $FFFF header)";
    }

    xSemaphoreTake(s_files_lock, portMAX_DELAY);
    bool ok = write_flash_file(name, data, len);
    if (ok)
        load();
    xSemaphoreGive(s_files_lock);
    if (!ok)
        return "writing the flash partition failed";
    ESP_LOGI(TAG, "%s installed (%u bytes)", name, (unsigned)len);
    return NULL;
}

void ng_files_info(size_t *boot_len, size_t *menu_len)
{
    pclink_lock();
    *boot_len = s_boot_len;
    *menu_len = s_menu_len;
    pclink_unlock();
}

const uint8_t *ng_menu(size_t *len)
{
    *len = s_menu_len;
    return s_menu;
}

/* ---------------------------------------------------------------------- D1: */

bool ng_boot_image_present(void)
{
    return s_boot != NULL;
}

bool ng_boot_setting(void)
{
    return s_boot_on;
}

bool ng_boot_enabled(void)
{
    return s_boot_on && s_boot != NULL;
}

void ng_boot_set(bool on)
{
    s_boot_on = on;
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, NVS_KEY, on);
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGI(TAG, "D1: boot of the H: handler %s", on ? "on" : "off");
}

void ng_boot_handle(const sio_cmd_t *cmd)
{
    static uint8_t sector[SECTOR];
    int n = cmd->aux1 | cmd->aux2 << 8;

    switch (cmd->command) {
        case 'S': { // drive status: no error, single density, format timeout $E0
            static const uint8_t status[4] = {0x10, 0xFF, 0xE0, 0x00};
            sio_ack();
            sio_complete();
            sio_send_frame(status, sizeof(status));
            break;
        }
        case 'R': {
            sio_ack();
            pclink_lock();
            size_t off = (size_t)(n - 1) * SECTOR;
            bool ok = n >= 1 && n <= BOOT_SECTORS && s_boot != NULL;
            memset(sector, 0, sizeof(sector));
            if (ok && off < s_boot_len)
                memcpy(sector, s_boot + off, SECTOR);
            uint32_t done = off + SECTOR < s_boot_len ? off + SECTOR : s_boot_len;
            pclink_unlock();
            status_report("D", 1, "BOOT", NG_BOOT_FILE, ok ? done : STATUS_NO_POS, s_boot_len, ok ? 0 : 144);
            if (ok)
                sio_complete();
            else
                sio_error();
            sio_send_frame(sector, sizeof(sector));
            break;
        }
        default: // write, format, ...: this disk is read-only
            sio_nak();
            break;
    }
}
