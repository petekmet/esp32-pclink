#include "fatvol.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "ff.h"

static const char *TAG = "fatvol";

static char s_mount[16];
static char s_drive[8];

void fatvol_set(const char *mount_point, const char *drive)
{
    strlcpy(s_mount, mount_point, sizeof(s_mount));
    strlcpy(s_drive, drive, sizeof(s_drive));
}

void fatvol_clear(void)
{
    s_mount[0] = 0;
    s_drive[0] = 0;
}

const char *fatvol_mount_point(void)
{
    return s_mount[0] ? s_mount : NULL;
}

// "/usb/GAMES" -> "0:/GAMES"; false when the path is not on the mounted volume
static bool fat_path(const char *vfs_path, char *out, size_t size)
{
    size_t root = strlen(s_mount);
    if (!root || strncmp(vfs_path, s_mount, root) != 0)
        return false;
    const char *rest = vfs_path + root;
    if (*rest && *rest != '/')
        return false;
    int n = snprintf(out, size, "%s%s", s_drive, *rest ? rest : "/");
    return n > 0 && (size_t)n < size;
}

esp_err_t fatvol_set_readonly(const char *vfs_path, bool readonly)
{
    char path[300];
    if (!fat_path(vfs_path, path, sizeof(path)))
        return ESP_ERR_INVALID_ARG;

    FRESULT res = f_chmod(path, readonly ? AM_RDO : 0, AM_RDO);
    return res == FR_OK ? ESP_OK : ESP_FAIL;
}

struct fatvol_dir {
    FF_DIR dir;
    FILINFO info;
};

fatvol_dir_t *fatvol_opendir(const char *vfs_path)
{
    char path[300];
    if (!fat_path(vfs_path, path, sizeof(path)))
        return NULL;

    fatvol_dir_t *d = calloc(1, sizeof(*d));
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

bool fatvol_readdir(fatvol_dir_t *d, fatvol_entry_t *e)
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

void fatvol_rewinddir(fatvol_dir_t *d)
{
    f_readdir(&d->dir, NULL);
}

void fatvol_closedir(fatvol_dir_t *d)
{
    if (d == NULL)
        return;
    f_closedir(&d->dir);
    free(d);
}

void fatvol_benchmark(void)
{
    if (!s_drive[0])
        return;

    FF_DIR dir;
    FILINFO info;
    char root[sizeof(s_drive) + 2];
    snprintf(root, sizeof(root), "%s/", s_drive);
    int entries = 0;
    int64_t t = esp_timer_get_time();
    if (f_opendir(&dir, root) == FR_OK) {
        while (f_readdir(&dir, &info) == FR_OK && info.fname[0]) {
            if (entries < 20)
                ESP_LOGI(TAG, "  %s%s  %lu", info.fname, (info.fattrib & AM_DIR) ? "/" : "",
                         (unsigned long)info.fsize);
            entries++;
        }
        f_closedir(&dir);
    }
    int64_t list = esp_timer_get_time() - t;
    ESP_LOGI(TAG, "root listing: %d entries in %lld ms", entries, list / 1000);
}
