#include "fatvol.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "ff.h"
#include "freertos/FreeRTOS.h"

static const char *TAG = "fatvol";

typedef struct {
    char mount[16];
    char drive[8];
} vol_t;

static vol_t s_vols[FATVOL_MAX];
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

static vol_t *find(const char *mount_point)
{
    for (int i = 0; i < FATVOL_MAX; i++)
        if (s_vols[i].mount[0] && strcmp(s_vols[i].mount, mount_point) == 0)
            return &s_vols[i];
    return NULL;
}

void fatvol_set(const char *mount_point, const char *drive)
{
    taskENTER_CRITICAL(&s_mux);
    vol_t *v = find(mount_point);
    for (int i = 0; v == NULL && i < FATVOL_MAX; i++)
        if (!s_vols[i].mount[0])
            v = &s_vols[i];
    if (v) {
        strlcpy(v->mount, mount_point, sizeof(v->mount));
        strlcpy(v->drive, drive, sizeof(v->drive));
    }
    taskEXIT_CRITICAL(&s_mux);
    if (v == NULL)
        ESP_LOGE(TAG, "no free volume slot for %s", mount_point);
}

void fatvol_clear(const char *mount_point)
{
    taskENTER_CRITICAL(&s_mux);
    vol_t *v = find(mount_point);
    if (v)
        memset(v, 0, sizeof(*v));
    taskEXIT_CRITICAL(&s_mux);
}

bool fatvol_is_root(const char *path)
{
    taskENTER_CRITICAL(&s_mux);
    bool root = find(path) != NULL;
    taskEXIT_CRITICAL(&s_mux);
    return root;
}

// "/usb/GAMES" -> "0:/GAMES"; false when the path is on no mounted volume
static bool fat_path(const char *vfs_path, char *out, size_t size)
{
    char drive[8] = "";
    const char *rest = NULL;

    taskENTER_CRITICAL(&s_mux);
    for (int i = 0; i < FATVOL_MAX; i++) {
        size_t root = strlen(s_vols[i].mount);
        if (root && strncmp(vfs_path, s_vols[i].mount, root) == 0 &&
            (vfs_path[root] == 0 || vfs_path[root] == '/')) {
            strlcpy(drive, s_vols[i].drive, sizeof(drive));
            rest = vfs_path + root;
            break;
        }
    }
    taskEXIT_CRITICAL(&s_mux);

    if (rest == NULL)
        return false;
    int n = snprintf(out, size, "%s%s", drive, *rest ? rest : "/");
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

void fatvol_benchmark(const char *mount_point)
{
    char root[300];
    if (!fat_path(mount_point, root, sizeof(root)))
        return;

    FF_DIR dir;
    FILINFO info;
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
    ESP_LOGI(TAG, "%s: %d entries listed in %lld ms", mount_point, entries, list / 1000);
}

esp_err_t fatvol_free_kb(const char *vfs_path, uint32_t *free_kb, uint32_t *total_kb)
{
    char path[300];
    if (!fat_path(vfs_path, path, sizeof(path)))
        return ESP_ERR_INVALID_ARG;
    char *colon = strchr(path, ':');
    if (colon)
        colon[1] = 0; // f_getfree wants the drive, "0:"

    DWORD free_clusters;
    FATFS *fs;
    if (f_getfree(path, &free_clusters, &fs) != FR_OK)
        return ESP_FAIL;
#if FF_MAX_SS != FF_MIN_SS
    uint32_t ss = fs->ssize;
#else
    uint32_t ss = FF_MAX_SS;
#endif
    uint64_t cluster = (uint64_t)fs->csize * ss;
    *free_kb = (uint32_t)(free_clusters * cluster / 1024);
    *total_kb = (uint32_t)((uint64_t)(fs->n_fatent - 2) * cluster / 1024);
    return ESP_OK;
}
