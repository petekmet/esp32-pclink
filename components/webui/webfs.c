/*
 * The file manager: list, download, upload, delete, new folder, rename, on
 * the volumes PCLINK serves. Every disk access holds the PCLINK lock, for one
 * 4 KB piece at a time during a transfer, so SIO commands from the Atari get
 * in between. FatFs' file lock (CONFIG_FATFS_FS_LOCK) makes a delete, rename
 * or overwrite of a file the Atari has open fail instead of breaking it.
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "fatvol.h"
#include "pclink.h"
#include "status.h"
#include "webui_int.h"

static const char *TAG = "web";

#define PIECE 4096
#define LIST_MAX 1024
#define PART_SUFFIX ".part"

/* ---------------------------------------------------------------- paths */

// Checks a path from the page: under a mounted volume, no "." or ".."
// segments, no empty ones. Returns the volume's index, or -1. Call locked.
static int check_path(const char *path, bool allow_root)
{
    for (int i = 0; i < WEB_VOLUMES; i++) {
        const char *m = web_vol[i].mount;
        if (m == NULL)
            continue;
        size_t n = strlen(m);
        if (strncmp(path, m, n) != 0 || (path[n] != 0 && path[n] != '/'))
            continue;
        const char *p = path + n;
        if (*p == 0)
            return allow_root ? i : -1;
        // Each segment: non-empty, not "." or "..", no backslash
        while (*p == '/') {
            const char *s = ++p;
            while (*p && *p != '/')
                p++;
            size_t len = p - s;
            if (len == 0 || (len == 1 && s[0] == '.') || (len == 2 && s[0] == '.' && s[1] == '.'))
                return -1;
            if (memchr(s, '\\', len))
                return -1;
        }
        return *p == 0 ? i : -1;
    }
    return -1;
}

static const char *base_name(const char *path)
{
    const char *b = strrchr(path, '/');
    return b ? b + 1 : path;
}

static const char *errno_text(int e)
{
    switch (e) {
        case EACCES:
        case EBUSY:
            return "the Atari has it open, or it is read-only";
        case ENOENT:
            return "not found";
        case EEXIST:
            return "already exists";
        case ENOSPC:
            return "the disk is full";
        case EROFS:
            return "the disk is write-protected";
        case EIO:
            return "disk error";
        default:
            return strerror(e);
    }
}

static esp_err_t no_volume(httpd_req_t *req)
{
    return web_error(req, "404 Not Found", "no such disk or path (was the disk taken out?)");
}

static bool get_path(httpd_req_t *req, const char *key, char *out)
{
    return web_query(req, key, out, WEB_PATH_MAX);
}

/* ----------------------------------------------------------------- list */

static esp_err_t list_get(httpd_req_t *req)
{
    char path[WEB_PATH_MAX];
    if (!get_path(req, "path", path))
        return web_error(req, "400 Bad Request", "path missing");

    size_t max = LIST_MAX;
    fatvol_entry_t *ents = heap_caps_malloc(max * sizeof(fatvol_entry_t), MALLOC_CAP_SPIRAM);
    if (ents == NULL) // no PSRAM: a shorter list from internal RAM
        ents = malloc((max = 32) * sizeof(fatvol_entry_t));
    if (ents == NULL)
        return web_error(req, "500 Internal Server Error", "out of memory");

    int n = 0;
    bool more = false, ok = false;
    uint32_t free_kb = 0, total_kb = 0;
    pclink_lock();
    int vol = check_path(path, true);
    fatvol_dir_t *d = vol >= 0 ? fatvol_opendir(path) : NULL;
    if (d) {
        ok = true;
        fatvol_entry_t e;
        while (fatvol_readdir(d, &e)) {
            if (n == (int)max) {
                more = true;
                break;
            }
            ents[n++] = e;
        }
        fatvol_closedir(d);
        fatvol_free_kb(path, &free_kb, &total_kb);
    }
    pclink_unlock();

    if (!ok) {
        free(ents);
        return vol < 0 ? no_volume(req) : web_error(req, "404 Not Found", "folder not found");
    }

    jw_t w;
    jw_begin(&w, req);
    jw_open(&w, '{');
    jw_kstr(&w, "path", path);
    jw_knum(&w, "free_kb", free_kb);
    jw_knum(&w, "total_kb", total_kb);
    jw_kbool(&w, "truncated", more);
    jw_key(&w, "entries");
    jw_open(&w, '[');
    for (int i = 0; i < n; i++) {
        jw_open(&w, '{');
        jw_kstr(&w, "name", ents[i].name);
        jw_kbool(&w, "dir", ents[i].is_dir);
        jw_knum(&w, "size", ents[i].size);
        jw_knum(&w, "mtime", (long long)ents[i].mtime);
        if (ents[i].readonly)
            jw_kbool(&w, "ro", true);
        jw_close(&w, '}');
    }
    jw_close(&w, ']');
    jw_close(&w, '}');
    free(ents);
    return jw_end(&w);
}

/* ------------------------------------------------------------- download */

static esp_err_t file_get(httpd_req_t *req)
{
    char path[WEB_PATH_MAX];
    if (!get_path(req, "path", path))
        return web_error(req, "400 Bad Request", "path missing");

    pclink_lock();
    int vol = check_path(path, false);
    struct stat st;
    int err = 0;
    if (vol >= 0) {
        if (stat(path, &st) != 0)
            err = errno;
        else if (S_ISDIR(st.st_mode))
            err = EISDIR;
        else if ((web_xfer = fopen(path, "rb")) == NULL)
            err = errno;
        else
            web_xfer_mount = web_vol[vol].mount;
    }
    int unit = vol >= 0 ? web_vol[vol].unit : 0;
    pclink_unlock();
    if (vol < 0)
        return no_volume(req);
    if (err)
        return web_error(req, err == ENOENT ? "404 Not Found" : "409 Conflict", errno_text(err));

    char name[WEB_PATH_MAX], disp[WEB_PATH_MAX + 32];
    strlcpy(name, base_name(path), sizeof(name));
    for (char *c = name; *c; c++)
        if (*c == '"' || (unsigned char)*c < 0x20)
            *c = '_';
    snprintf(disp, sizeof(disp), "attachment; filename=\"%s\"", name);
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Content-Disposition", disp);

    char *buf = malloc(PIECE);
    size_t done = 0, len = st.st_size;
    bool ok = buf != NULL;
    while (ok) {
        pclink_lock();
        size_t n = 0;
        if (web_xfer == NULL)
            ok = false; // the disk went away
        else
            n = fread(buf, 1, PIECE, web_xfer);
        pclink_unlock();
        if (!ok || n == 0)
            break;
        done += n;
        status_report("WEB", unit, "SEND", path, done, len, 0);
        if (httpd_resp_send_chunk(req, buf, n) != ESP_OK)
            ok = false;
    }
    pclink_lock();
    if (web_xfer) {
        fclose(web_xfer);
        web_xfer = NULL;
    }
    pclink_unlock();
    free(buf);
    if (!ok) {
        ESP_LOGW(TAG, "download of %s stopped at %u bytes", path, (unsigned)done);
        return ESP_FAIL; // closes the connection, so the browser sees it cut short
    }
    return httpd_resp_send_chunk(req, NULL, 0);
}

/* --------------------------------------------------------------- upload */

// Reads and drops what is left of the body, so the reply reaches the browser
static void drain(httpd_req_t *req, size_t left)
{
    char buf[256];
    while (left > 0) {
        int n = httpd_req_recv(req, buf, left < sizeof(buf) ? left : sizeof(buf));
        if (n <= 0 && n != HTTPD_SOCK_ERR_TIMEOUT)
            return;
        if (n > 0)
            left -= n;
    }
}

static esp_err_t file_put(httpd_req_t *req)
{
    char path[WEB_PATH_MAX], tmp[WEB_PATH_MAX + sizeof(PART_SUFFIX)], flag[4] = "";
    if (!get_path(req, "path", path))
        return web_error(req, "400 Bad Request", "path missing");
    web_query(req, "overwrite", flag, sizeof(flag));
    bool overwrite = flag[0] == '1';
    snprintf(tmp, sizeof(tmp), "%s" PART_SUFFIX, path);
    size_t len = req->content_len;

    const char *fail = NULL, *status = "409 Conflict";
    pclink_lock();
    int vol = check_path(path, false);
    int unit = vol >= 0 ? web_vol[vol].unit : 0;
    if (vol >= 0) {
        struct stat st;
        uint32_t free_kb = 0, total_kb;
        bool exists = stat(path, &st) == 0;
        if (exists && S_ISDIR(st.st_mode))
            fail = "a folder has that name";
        else if (exists && !overwrite)
            fail = "exists";
        else if (fatvol_free_kb(path, &free_kb, &total_kb) == ESP_OK && (uint64_t)free_kb * 1024 < len + 4096)
            fail = "not enough free space on the disk", status = "507 Insufficient Storage";
        else if ((web_xfer = fopen(tmp, "wb")) == NULL)
            fail = errno_text(errno);
        else
            web_xfer_mount = web_vol[vol].mount;
    }
    pclink_unlock();
    if (vol < 0) {
        drain(req, len);
        return no_volume(req);
    }
    if (fail) {
        drain(req, len);
        return web_error(req, status, fail);
    }

    char *buf = malloc(PIECE);
    size_t done = 0;
    int err = buf ? 0 : ENOMEM;
    while (!err && done < len) {
        size_t want = len - done < PIECE ? len - done : PIECE;
        size_t got = 0;
        while (got < want) {
            int n = httpd_req_recv(req, buf + got, want - got);
            if (n == HTTPD_SOCK_ERR_TIMEOUT)
                continue;
            if (n <= 0) {
                err = ECONNRESET;
                break;
            }
            got += n;
        }
        if (err)
            break;
        pclink_lock();
        if (web_xfer == NULL)
            err = ENODEV;
        else if ((errno = 0, fwrite(buf, 1, got, web_xfer)) != got)
            err = errno ? errno : ENOSPC;
        pclink_unlock();
        done += got;
        status_report("WEB", unit, "RECV", path, done, len, 0);
    }
    free(buf);

    // Finish: close, then put the new file in place of the old one
    pclink_lock();
    if (web_xfer) {
        if (fclose(web_xfer) != 0 && !err)
            err = errno ? errno : EIO;
        web_xfer = NULL;
    } else if (!err) {
        err = ENODEV;
    }
    if (check_path(path, false) < 0) {
        if (!err)
            err = ENODEV;
    } else if (err) {
        unlink(tmp);
    } else {
        if (unlink(path) != 0 && errno != ENOENT) {
            err = errno;
            unlink(tmp);
        } else if (rename(tmp, path) != 0) {
            err = errno;
            unlink(tmp);
        }
    }
    pclink_unlock();

    if (err == ECONNRESET) {
        ESP_LOGW(TAG, "upload of %s cut off at %u of %u bytes", path, (unsigned)done, (unsigned)len);
        return ESP_FAIL;
    }
    if (err == ENODEV)
        return no_volume(req);
    if (err) {
        status_report("WEB", unit, "RECV", path, done, len, 1);
        return web_error(req, err == ENOSPC ? "507 Insufficient Storage" : "409 Conflict", errno_text(err));
    }
    ESP_LOGI(TAG, "uploaded %s (%u bytes)", path, (unsigned)len);
    if (web_cfg->file_written)
        web_cfg->file_written(path);
    return web_ok(req);
}

/* --------------------------------------------------- delete, mkdir, mv */

static esp_err_t file_delete(httpd_req_t *req)
{
    char path[WEB_PATH_MAX];
    if (!get_path(req, "path", path))
        return web_error(req, "400 Bad Request", "path missing");

    int err = 0;
    pclink_lock();
    int vol = check_path(path, false);
    int unit = vol >= 0 ? web_vol[vol].unit : 0;
    if (vol >= 0) {
        struct stat st;
        if (stat(path, &st) != 0) {
            err = errno;
        } else if (S_ISDIR(st.st_mode)) {
            fatvol_dir_t *d = fatvol_opendir(path);
            fatvol_entry_t e;
            bool empty = d && !fatvol_readdir(d, &e);
            if (d)
                fatvol_closedir(d);
            if (!empty)
                err = ENOTEMPTY;
            else if (rmdir(path) != 0)
                err = errno;
        } else if (unlink(path) != 0) {
            err = errno;
        }
    }
    pclink_unlock();
    if (vol < 0)
        return no_volume(req);
    if (err)
        return web_error(req, err == ENOENT ? "404 Not Found" : "409 Conflict",
                         err == ENOTEMPTY ? "the folder is not empty" : errno_text(err));
    ESP_LOGI(TAG, "deleted %s", path);
    status_report("WEB", unit, "DELETE", path, STATUS_NO_POS, 0, 0);
    return web_ok(req);
}

static esp_err_t mkdir_post(httpd_req_t *req)
{
    char path[WEB_PATH_MAX];
    if (!get_path(req, "path", path))
        return web_error(req, "400 Bad Request", "path missing");
    int err = 0;
    pclink_lock();
    int vol = check_path(path, false);
    if (vol >= 0 && mkdir(path, 0777) != 0)
        err = errno;
    pclink_unlock();
    if (vol < 0)
        return no_volume(req);
    if (err)
        return web_error(req, "409 Conflict", errno_text(err));
    ESP_LOGI(TAG, "made folder %s", path);
    return web_ok(req);
}

static esp_err_t rename_post(httpd_req_t *req)
{
    char from[WEB_PATH_MAX], to[WEB_PATH_MAX];
    if (!get_path(req, "from", from) || !get_path(req, "to", to))
        return web_error(req, "400 Bad Request", "from or to missing");
    int err = 0;
    pclink_lock();
    int vf = check_path(from, false), vt = check_path(to, false);
    struct stat st;
    if (vf >= 0 && vf == vt) {
        if (stat(to, &st) == 0)
            err = EEXIST;
        else if (rename(from, to) != 0)
            err = errno;
    }
    pclink_unlock();
    if (vf < 0 || vf != vt)
        return no_volume(req);
    if (err)
        return web_error(req, "409 Conflict", errno_text(err));
    ESP_LOGI(TAG, "renamed %s to %s", from, to);
    if (web_cfg->file_written)
        web_cfg->file_written(to);
    return web_ok(req);
}

void webfs_register(httpd_handle_t server)
{
    static const httpd_uri_t uris[] = {
        {.uri = "/api/list", .method = HTTP_GET, .handler = list_get},
        {.uri = "/api/file", .method = HTTP_GET, .handler = file_get},
        {.uri = "/api/file", .method = HTTP_PUT, .handler = file_put},
        {.uri = "/api/file", .method = HTTP_DELETE, .handler = file_delete},
        {.uri = "/api/mkdir", .method = HTTP_POST, .handler = mkdir_post},
        {.uri = "/api/rename", .method = HTTP_POST, .handler = rename_post},
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++)
        httpd_register_uri_handler(server, &uris[i]);
}
