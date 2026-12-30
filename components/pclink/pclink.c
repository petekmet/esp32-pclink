/*
 * pclink.c
 *
 * PCLINK device for SpartaDOS X, ported to ESP-IDF from RespeQt's pclink.cpp.
 *
 * This file contains code from the SIO2BSD project by KMK (drac030)
 *
 * Copyright 2016 TheMontezuma
 * Copyright 2016 josch1710
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License version 2.
 *
 * Changes from RespeQt: Qt and the SioWorker are replaced by the sio component,
 * directories are listed through FatFs directly (one stat() per entry rescans
 * the directory, far too slow for SIO deadlines), paths are resolved without chdir()/getcwd() (the ESP VFS has neither, and FatFs
 * is built without relative paths), and the protect bit maps to the FAT read-only
 * attribute. File names are upper case, as FAT is case-insensitive anyway.
 */

#include "pclink.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/unistd.h>
#include <sys/utime.h>
#include <time.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "fatvol.h"
#include "status.h"

typedef unsigned char uchar;
typedef unsigned short ushort;
typedef unsigned long ulong;

static const char *TAG = "pclink";

#define SDX_MAXLEN 16777215L

/* SDX required attribute mask */
#define RA_PROTECT 0x01
#define RA_HIDDEN 0x02
#define RA_ARCHIVED 0x04
#define RA_SUBDIR 0x08
#define RA_NO_PROTECT 0x10
#define RA_NO_HIDDEN 0x20
#define RA_NO_ARCHIVED 0x40
#define RA_NO_SUBDIR 0x80

/* SDX set attribute mask */
#define SA_PROTECT 0x01
#define SA_UNPROTECT 0x10
#define SA_SUBDIR 0x08   /* illegal mode */
#define SA_UNSUBDIR 0x80 /* illegal mode */

#define DEVICE_LABEL ".PCLINK.VOLUME.LABEL"

#define PCL_MAX_FNO 0x14

#define RESERVED_NAME_PREFIX_CHAR '!'

#define HOST_SEPARATOR_CHAR '/'
#define HOST_SEPARATOR_STR "/"
#define RESERVED_NAME_PREFIX_STR "!"

#define SDX_GO_UP_DIR_CHAR '<'

/* Host path buffers; RespeQt uses 1024, which is too much RAM here */
#define PCL_PATH 256

typedef struct
{
    uchar status;
    uchar map_l, map_h;
    uchar len_l, len_m, len_h;
    char fname[11];
    uchar stamp[6];
} DIRENTRY;

/* Atari SIO status block */
typedef struct
{
    uchar stat;
    uchar err;
    uchar tmot;
    uchar none;
} STATUS;

typedef struct /* PCLink parameter buffer */
{
    uchar fno;            /* function number */
    uchar handle;         /* file handle */
    uchar f1, f2, f3, f4; /* general-purpose bytes */
    uchar f5, f6;         /* more general-purpose bytes */
    uchar fmode;          /* fmode */
    uchar fatr1;          /* fatr1 */
    uchar fatr2;          /* fatr2 */
    uchar name[12];       /* name */
    uchar names[12];      /* names */
    uchar path[65];       /* path */
} PARBUF;

typedef struct
{
    STATUS status;           /* the 4-byte status block */
    int on;                  /* PCLink mount flag */
    char dirname[PCL_PATH];  /* PCLink root directory path */
    uchar cwd[65];           /* PCLink current working dir, relative to the above */
    PARBUF parbuf;           /* PCLink parameter buffer */
} DEVICE;

/* A directory entry with its stat data, read in one go (see fatvol_readdir) */
typedef struct
{
    char d_name[256];
    struct stat st;
} pcl_dirent_t;

typedef struct
{
    fatvol_dir_t *dir;
    pcl_dirent_t ent;
} PCLDIR;

typedef struct
{
    union {
        FILE *file;
        PCLDIR *dir;
    } fps;

    DIRENTRY *dir_cache; /* used only for directories */

    uchar devno;
    uchar cunit;
    uchar fpmode;
    uchar fatr1;
    uchar fatr2;
    uchar t1, t2, t3;
    uchar d1, d2, d3;
    struct stat fpstat;
    char fpname[12];
    long fppos;
    long fpread;
    int eof;
    char pathname[PCL_PATH];
} IODESC;

typedef struct
{
    uchar handle;
    uchar dirbuf[23];
} PCLDBF;

static const char *const invalid_file_names[] = {
    "CON", "PRN", "AUX", "NUL",
    "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7", "COM8", "COM9",
    "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9",
    0};

static IODESC iodesc[16];
/* handles written since their last sync, see pclink_sync() */
static bool s_dirty[16];
static DEVICE device[16]; /* 1 PCLINK device with support for 15 units */
static PCLDBF pcl_dbf;
static SemaphoreHandle_t s_lock;

static const char *fun[] =
    {
        "FREAD", "FWRITE", "FSEEK", "FTELL", "FLEN", "(none)", "FNEXT", "FCLOSE",
        "INIT", "FOPEN", "FFIRST", "RENAME", "REMOVE", "CHMOD", "MKDIR", "RMDIR",
        "CHDIR", "GETCWD", "SETBOOT", "DFREE", "CHVOL"};

static void do_pclink(uchar devno, uchar ccom, uchar caux1, uchar caux2);
static void report_status(uchar cunit);

/* The function and handle of the command do_pclink worked on, for the display; fno $FF = none */
static uchar s_rep_fno = 0xFF, s_rep_handle = 0xFF;
static void do_pclink_init(int force);
static void fps_close(int i);
static bool is_fname_reserved(const char *fname, int length);
static bool is_fname_encoded(const char *fname);

/*************************************************************************
 * VFS helpers. The FAT VFS only knows a mount root as "/usb/", and keeps
 * the read-only attribute out of st_mode, so both are patched up here.
 *************************************************************************/

static const char *vfs_path(const char *path, char *buf)
{
    size_t root = strlen(path);
    if (fatvol_is_root(path) && root + 2 <= PCL_PATH) {
        memcpy(buf, path, root);
        buf[root] = HOST_SEPARATOR_CHAR;
        buf[root + 1] = 0;
        return buf;
    }
    return path;
}

static int pcl_stat(const char *path, struct stat *sb)
{
    char buf[PCL_PATH];
    const char *p = vfs_path(path, buf);

    if (stat(p, sb))
        return -1;
    if (S_ISREG(sb->st_mode) && access(p, W_OK) < 0)
        sb->st_mode &= ~(S_IWUSR | S_IWGRP | S_IWOTH);
    return 0;
}

static PCLDIR *pcl_opendir(const char *path)
{
    PCLDIR *d = calloc(1, sizeof(*d));
    if (d == NULL)
        return NULL;
    d->dir = fatvol_opendir(path);
    if (d->dir == NULL) {
        free(d);
        return NULL;
    }
    return d;
}

static pcl_dirent_t *pcl_readdir(PCLDIR *d)
{
    fatvol_entry_t e;

    if (!fatvol_readdir(d->dir, &e))
        return NULL;

    strlcpy(d->ent.d_name, e.name, sizeof(d->ent.d_name));
    memset(&d->ent.st, 0, sizeof(d->ent.st));
    d->ent.st.st_mode = (e.is_dir ? S_IFDIR : S_IFREG) | S_IRWXU | S_IRWXG | S_IRWXO;
    if (e.readonly)
        d->ent.st.st_mode &= ~(S_IWUSR | S_IWGRP | S_IWOTH);
    d->ent.st.st_size = e.size;
    d->ent.st.st_mtime = e.mtime;
    return &d->ent;
}

static void pcl_rewinddir(PCLDIR *d)
{
    fatvol_rewinddir(d->dir);
}

static void pcl_closedir(PCLDIR *d)
{
    fatvol_closedir(d->dir);
    free(d);
}

/*************************************************************************/

void pclink_init(void)
{
    if (s_lock == NULL)
        s_lock = xSemaphoreCreateMutex();
    do_pclink_init(1);
}

/*************************************************************************/

void pclink_lock(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
}

void pclink_unlock(void)
{
    xSemaphoreGive(s_lock);
}

/*************************************************************************/

void pclink_handle(const sio_cmd_t *cmd)
{
    uchar command = cmd->command, aux1 = cmd->aux1, aux2 = cmd->aux2;
    int cunit = aux2 & 0x0F; /* PCLink ignores DUNIT */

    ESP_LOGD(TAG, "Command=[$%02X] aux1=$%02X aux2=$%02X cunit=$%X", command, aux1, aux2, cunit);

    xSemaphoreTake(s_lock, portMAX_DELAY);

    /* cunit == 0 is init during warm reset */
    if ((cunit == 0) || device[cunit].on) {
        switch (command) {
            case 'P':
            case 'R':
                s_rep_fno = 0xFF;
                do_pclink(PCLINK_CDEVIC, command, aux1, aux2);
                report_status(cunit);
                break;

            case 'S': /* status */
            {
                uchar status[4];

                sio_ack();
                status[0] = device[cunit].status.stat;
                status[1] = device[cunit].status.err;
                status[2] = device[cunit].status.tmot;
                status[3] = device[cunit].status.none;
                sio_trace("st%02X/err%d", status[0], status[1]);
                sio_complete();
                sio_send_frame(status, sizeof(status));
                ESP_LOGD(TAG, "Get status for [%d]", cunit);
                break;
            }

            case '?': /* send hi-speed index */
            {
                uchar speed = sio_speed_index();

                sio_ack();
                sio_complete();
                sio_send_frame(&speed, 1);
                ESP_LOGD(TAG, "Speed poll");
                break;
            }

            default:
                sio_nak();
                ESP_LOGW(TAG, "command: $%02X, aux: $%02X $%02X NAKed.", command, aux1, aux2);
                break;
        }
    }

    xSemaphoreGive(s_lock);
}

/*************************************************************************/

void pclink_sync(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int h = 0; h < 16; h++) {
        if (!s_dirty[h])
            continue;
        s_dirty[h] = false;
        FILE *f = iodesc[h].fps.file;
        if (f == NULL || (iodesc[h].fpmode & 0x10))
            continue;
        /* fflush() only hands the data to FatFs; fsync() runs f_sync, which
         * writes the file's size and FAT chain so a pulled stick keeps it */
        if (fflush(f) != 0 || fsync(fileno(f)) != 0)
            ESP_LOGW(TAG, "handle %d: sync failed (errno %d)", h, errno);
        else
            ESP_LOGD(TAG, "handle %d: synced", h);
    }
    xSemaphoreGive(s_lock);
}

/*************************************************************************/

bool pclink_has_link(int no)
{
    if (no < 1 || no > 15) return false;

    return (device[no].on == 1);
}

/*************************************************************************/

void pclink_set_link(int no, const char *dirname)
{
    if (no < 1 || no > 15) return;

    xSemaphoreTake(s_lock, portMAX_DELAY);

    /* close what this unit still had open; handle numbers aren't unit numbers */
    for (int h = 0; h < 16; h++) {
        if (iodesc[h].fps.file != NULL && iodesc[h].cunit == no)
            fps_close(h);
    }
    memset(&device[no].parbuf, 0, sizeof(PARBUF));

    strncpy(device[no].dirname, dirname, PCL_PATH - 1);
    device[no].dirname[PCL_PATH - 1] = 0;
    device[no].cwd[0] = 0;
    device[no].on = 1;

    xSemaphoreGive(s_lock);

    ESP_LOGI(TAG, "PCL%d: is %s", no, dirname);
}

/*************************************************************************/

void pclink_reset_link(int no)
{
    if (no < 1 || no > 15) return;

    xSemaphoreTake(s_lock, portMAX_DELAY);

    /* close every handle this unit opened, the card may be gone */
    for (int h = 0; h < 16; h++) {
        if (iodesc[h].fps.file != NULL && iodesc[h].cunit == no)
            fps_close(h);
    }
    memset(&device[no].parbuf, 0, sizeof(PARBUF));

    device[no].on = 0;
    device[no].dirname[0] = 0;
    device[no].cwd[0] = 0;

    xSemaphoreGive(s_lock);

    ESP_LOGI(TAG, "PCL%d: unmounted", no);
}

/*************************************************************************/

static void unix_time_2_sdx(time_t *todp, uchar *ob)
{
    struct tm *t;
    uchar yy;

    memset(ob, 0, 6);

    if ((*todp == 0) || (*todp == -1))
        return;

    t = localtime(todp);

    yy = t->tm_year;
    while (yy >= 100)
        yy -= 100;

    ob[0] = t->tm_mday;
    ob[1] = t->tm_mon + 1;
    ob[2] = yy;
    ob[3] = t->tm_hour;
    ob[4] = t->tm_min;
    ob[5] = t->tm_sec;
}

/*************************************************************************/

static bool isSDXLegalChar(uchar c)
{
    return (isalpha(c) || isdigit(c) || (c == '_') || (c == '@'));
}

/*************************************************************************/

static long dos_2_term(uchar c)
{
    return ((c == 0) || (c == 0x20));
}

/*************************************************************************
 * checks is a name contains valid SDX characters
 *
 * returns 1 file name is OK, otherwise 0
 *************************************************************************/

static long validate_fn(uchar *name, int len)
{
    int x;

    for (x = 0; x < len; x++) {
        if (dos_2_term(name[x]))
            return (x != 0);
        if (name[x] == '.')
            return 1;
        if (!isSDXLegalChar(name[x]))
            return 0;
    }

    return 1;
}

/*************************************************************************
 * converts host file name: fname.xxx to SDX file name: NNNNNNNNXXX
 * input:  src
 * output: out
 *************************************************************************/

static void ugefina(char *src, char *out)
{
    char *dot;
    ushort i;

    memset(out, 0x20, 8 + 3);

    dot = strchr(src, '.');

    if (dot) {
        i = 1;
        while (dot[i] && (i < 4)) {
            out[i + 7] = toupper((uchar) dot[i]);
            i++;
        }
    }

    i = 0;
    while ((src[i] != '.') && !dos_2_term(src[i]) && (i < 8)) {
        out[i] = toupper((uchar) src[i]);
        i++;
    }
}

/*************************************************************************
 * converts SDX file name: NNNNNNNNXXX to host file name: fname.xxx
 * input:  rawname
 * output: name83
 *************************************************************************/

static void uexpand(uchar *rawname, char *name83)
{
    ushort x, y;
    uchar t;

    name83[0] = 0;

    for (x = 0; x < 8; x++) {
        t = rawname[x];
        if (t && (t != 0x20))
            name83[x] = toupper(t);
        else
            break;
    }

    y = 8;

    if (rawname[y] && (rawname[y] != 0x20)) {
        name83[x] = '.';
        x++;

        while ((y < 11) && rawname[y] && (rawname[y] != 0x20)) {
            name83[x] = toupper(rawname[y]);
            x++;
            y++;
        }
    }

    name83[x] = 0;
}

/*************************************************************************/

static int match_dos_names(char *name, char *mask, uchar fatr1, struct stat *sb)
{
    ushort i;

    for (i = 0; i < 11; i++) {
        if (mask[i] != '?')
            if (toupper((uchar) name[i]) != toupper((uchar) mask[i]))
                return 1;
    }

    /* Hidden and archived are not tracked */
    fatr1 &= ~(RA_NO_HIDDEN | RA_NO_ARCHIVED);

    /* Now check the attributes */
    if (fatr1 & (RA_HIDDEN | RA_ARCHIVED))
        return 1;

    if (fatr1 & RA_PROTECT) {
        if (sb->st_mode & S_IWUSR)
            return 1;
    }

    if (fatr1 & RA_NO_PROTECT) {
        if ((sb->st_mode & S_IWUSR) == 0)
            return 1;
    }

    if (fatr1 & RA_SUBDIR) {
        if (!S_ISDIR(sb->st_mode))
            return 1;
    }

    if (fatr1 & RA_NO_SUBDIR) {
        if (S_ISDIR(sb->st_mode))
            return 1;
    }

    return 0;
}

/*************************************************************************
 * checks is fname is a valid file name (contains valid SDX characters)
 * input: fname 8+3
 *
 * return 0 if file name is OK, otherwise 1
 *************************************************************************/

static int validate_dos_name(char *fname)
{
    char *dot = strchr(fname, '.');
    long valid_fn, valid_xx;

    if ((dot == NULL) && (strlen(fname) > 8))
        return 1;
    if (dot) {
        long dd = strlen(dot);

        if (dd > 4)
            return 1;
        if ((dot - fname) > 8)
            return 1;
        if ((dot == fname) && (dd == 1))
            return 1;
        if ((dd == 2) && (dot[1] == '.'))
            return 1;
        if ((dd == 3) && ((dot[1] == '.') || (dot[2] == '.')))
            return 1;
        if ((dd == 4) && ((dot[1] == '.') || (dot[2] == '.') || (dot[3] == '.')))
            return 1;
    }

    valid_fn = validate_fn((uchar *) fname, 8);
    if (dot != NULL)
        valid_xx = validate_fn((uchar *) (dot + 1), 3);
    else
        valid_xx = 1;

    if (!valid_fn || !valid_xx)
        return 1;

    return 0;
}

/*************************************************************************
 * checks if a file newpath/dp->d_name is a valid file
 *
 * returns 0 when eveything is OK, 1 otherwise
 *************************************************************************/

static int check_dos_name(char *newpath, pcl_dirent_t *dp, struct stat *sb)
{
    if (is_fname_encoded(dp->d_name)) {
        memmove(dp->d_name, (dp->d_name) + 1, strlen(dp->d_name) + 1);
    }

    if (validate_dos_name(dp->d_name))
        return 1;

    /* the entry already carries what stat() would return */
    memcpy(sb, &dp->st, sizeof(*sb));

    if (!S_ISREG(sb->st_mode) && !S_ISDIR(sb->st_mode))
        return 1;

    if ((sb->st_mode & S_IRUSR) == 0) /* unreadable? */
        return 1;

    if (S_ISDIR(sb->st_mode) && ((sb->st_mode & S_IXUSR) == 0))
        return 1;

    return 0;
}

/*************************************************************************/

static void fps_close(int i)
{
    s_dirty[i] = false;
    if (iodesc[i].fps.file != NULL) {
        if (iodesc[i].fpmode & 0x10)
            pcl_closedir(iodesc[i].fps.dir);
        else
            fclose(iodesc[i].fps.file);
    }

    if (iodesc[i].dir_cache != NULL) {
        free(iodesc[i].dir_cache);
        iodesc[i].dir_cache = NULL;
    }

    iodesc[i].fps.file = NULL;

    iodesc[i].devno = 0;
    iodesc[i].cunit = 0;
    iodesc[i].fpmode = 0;
    iodesc[i].fatr1 = 0;
    iodesc[i].fatr2 = 0;
    iodesc[i].t1 = 0;
    iodesc[i].t2 = 0;
    iodesc[i].t3 = 0;
    iodesc[i].d1 = 0;
    iodesc[i].d2 = 0;
    iodesc[i].d3 = 0;
    iodesc[i].fpname[0] = 0;
    iodesc[i].fppos = 0;
    iodesc[i].fpread = 0;
    iodesc[i].eof = 0;
    iodesc[i].pathname[0] = 0;
    memset(&iodesc[i].fpstat, 0, sizeof(struct stat));
}

/*************************************************************************/

static ulong get_file_len(uchar handle)
{
    ulong filelen;
    pcl_dirent_t *dp;
    struct stat sb;

    if (iodesc[handle].fpmode & 0x10) /* directory */
    {
        pcl_rewinddir(iodesc[handle].fps.dir);
        filelen = sizeof(DIRENTRY);

        while ((dp = pcl_readdir(iodesc[handle].fps.dir)) != NULL) {
            if (check_dos_name(iodesc[handle].pathname, dp, &sb))
                continue;
            filelen += sizeof(DIRENTRY);
        }
        pcl_rewinddir(iodesc[handle].fps.dir);
    } else
        filelen = iodesc[handle].fpstat.st_size;

    if (filelen > SDX_MAXLEN)
        filelen = SDX_MAXLEN;

    return filelen;
}

/*************************************************************************/

static DIRENTRY *cache_dir(uchar handle)
{
    char *bs, *cwd;
    uchar dirnode = 0x00;
    ushort node;
    ulong dlen, flen, sl, dirlen = iodesc[handle].fpstat.st_size;
    DIRENTRY *dbuf, *dir;
    pcl_dirent_t *dp;
    struct stat sb;

    if (iodesc[handle].dir_cache != NULL) {
        ESP_LOGD(TAG, "Internal error: dir_cache should be NULL!");
        free(iodesc[handle].dir_cache);
        iodesc[handle].dir_cache = NULL;
    }

    dir = dbuf = (DIRENTRY *) calloc(1, dirlen + sizeof(DIRENTRY));
    if (dbuf == NULL)
        return NULL;

    dir->status = 0x28;
    dir->map_l = 0x00; /* low 11 bits: file number, high 5 bits: dir number */
    dir->map_h = dirnode;
    dir->len_l = dirlen & 0x000000ffL;
    dir->len_m = (dirlen & 0x0000ff00L) >> 8;
    dir->len_h = (dirlen & 0x00ff0000L) >> 16;

    memset(dir->fname, 0x20, 11);

    sl = strlen(device[iodesc[handle].cunit].dirname);

    cwd = iodesc[handle].pathname + sl;

    bs = strrchr(cwd, HOST_SEPARATOR_CHAR);

    if (bs == NULL)
        memcpy(dir->fname, "MAIN", 4);
    else {
        char *cp = cwd;

        /* convert 8+3 to NNNNNNNNXXX */
        ugefina(bs + 1, (char *) dir->fname);

        if (is_fname_encoded(bs + 1)) {
            /* drop the reserved-name prefix, keep the field 11 wide */
            memmove(dir->fname, dir->fname + 1, 10);
            dir->fname[10] = 0x20;
        }

        while (cp <= bs) {
            if (*cp == HOST_SEPARATOR_CHAR)
                dirnode++;
            cp++;
        }

        dir->map_h = (dirnode & 0x1f) << 3;
    }

    unix_time_2_sdx(&iodesc[handle].fpstat.st_mtime, dir->stamp);

    dir++;
    flen = sizeof(DIRENTRY);

    node = 1;

    while ((dp = pcl_readdir(iodesc[handle].fps.dir)) != NULL) {
        ushort map;

        if (check_dos_name(iodesc[handle].pathname, dp, &sb))
            continue;

        if (flen >= dirlen)
            break;

        dlen = sb.st_size;
        if (dlen > SDX_MAXLEN)
            dlen = SDX_MAXLEN;

        dir->status = (sb.st_mode & S_IWUSR) ? 0x08 : 0x09;

        if (S_ISDIR(sb.st_mode)) {
            dir->status |= 0x20; /* directory */
            dlen = sizeof(DIRENTRY);
        }

        map = dirnode << 11;
        map |= (node & 0x07ff);

        dir->map_l = map & 0x00ff;
        dir->map_h = ((map & 0xff00) >> 8);
        dir->len_l = dlen & 0x000000ffL;
        dir->len_m = (dlen & 0x0000ff00L) >> 8;
        dir->len_h = (dlen & 0x00ff0000L) >> 16;

        /* convert 8+3 to NNNNNNNNXXX */
        ugefina(dp->d_name, (char *) dir->fname);

        unix_time_2_sdx(&sb.st_mtime, dir->stamp);

        node++;
        dir++;
        flen += sizeof(DIRENTRY);
    }

    return dbuf;
}

/*************************************************************************/

static ulong dir_read(uchar *mem, ulong blk_size, uchar handle, int *eof_sig)
{
    uchar *db = (uchar *) iodesc[handle].dir_cache;
    ulong dirlen = iodesc[handle].fpstat.st_size, newblk;

    eof_sig[0] = 0;

    newblk = dirlen - iodesc[handle].fppos;

    if (newblk < blk_size) {
        blk_size = newblk;
        eof_sig[0] = 1;
    }

    if (blk_size && db)
        memcpy(mem, db + iodesc[handle].fppos, blk_size);

    return blk_size;
}

/*************************************************************************/

static void do_pclink_init(int force)
{
    uchar handle;

    if (force == 0)
        ESP_LOGD(TAG, "closing all files");

    for (handle = 0; handle < 16; handle++) {
        if (force)
            iodesc[handle].fps.file = NULL;
        fps_close(handle);
        memset(&device[handle].parbuf, 0, sizeof(PARBUF));
    }
}

/*************************************************************************/

static void set_status_size(uchar cunit, ushort size)
{
    device[cunit].status.tmot = (size & 0x00ff);
    device[cunit].status.none = (size & 0xff00) >> 8;
}

/*************************************************************************
 * Normalizes an absolute path in place: drops "." and empty parts and
 * resolves "..". Returns false when ".." would climb above "/".
 *************************************************************************/

static bool canon_path(char *path)
{
    char out[PCL_PATH];
    size_t ol = 0;
    char *p = path;

    while (*p) {
        while (*p == HOST_SEPARATOR_CHAR)
            p++;
        if (*p == 0)
            break;

        char *seg = p;
        while (*p && *p != HOST_SEPARATOR_CHAR)
            p++;
        size_t len = p - seg;

        if (len == 1 && seg[0] == '.')
            continue;
        if (len == 2 && seg[0] == '.' && seg[1] == '.') {
            if (ol == 0)
                return false;
            while (ol > 0 && out[ol - 1] != HOST_SEPARATOR_CHAR)
                ol--;
            ol--; /* the separator itself */
            continue;
        }
        if (ol + 1 + len >= sizeof(out))
            return false;
        out[ol++] = HOST_SEPARATOR_CHAR;
        memcpy(out + ol, seg, len);
        ol += len;
    }

    if (ol == 0)
        out[ol++] = HOST_SEPARATOR_CHAR;
    out[ol] = 0;
    strcpy(path, out);
    return true;
}

/*************************************************************************
 * checks if "newpath" exists and if it starts with "defwd"
 * input: defwd - a mounted directory (PCLink root directory path)
 * input: newpath - complete path to a file (starting with defwd);
 *        it is normalized in place
 * returns 1 if everything is OK, otherwise 0
 *************************************************************************/

static int validate_user_path(char *defwd, char *newpath)
{
    size_t dl = strlen(defwd);
    struct stat sb;

    if (!canon_path(newpath))
        return 0;

    if (strncmp(newpath, defwd, dl) != 0)
        return 0;
    if ((newpath[dl] != 0) && (newpath[dl] != HOST_SEPARATOR_CHAR))
        return 0;

    if (pcl_stat(newpath, &sb) < 0 || !S_ISDIR(sb.st_mode))
        return 0;

    return 1;
}

/*************************************************************************
 * is it a Sparta Dos path separator?
 *************************************************************************/

static bool isSDXPathSeparator(uchar c)
{
    return ((c == '>') || (c == '\\'));
}

/*************************************************************************
 * copy "src" path to "dst" path
 * input: src
 * output: dst
 *************************************************************************/

static void path_copy(uchar *dst, uchar *src)
{
    bool in_file_name = false;
    bool in_file_suffix = false;

    uchar *src_prev_ptr = src;
    uchar *src_ptr = src;
    uchar *dst_ptr = dst;

    while (true) {
        if (in_file_name) {
            if (!in_file_suffix) {
                if (*src_ptr && !isSDXPathSeparator(*src_ptr) && *src_ptr != SDX_GO_UP_DIR_CHAR && *src_ptr != '.') {
                    src_ptr++;
                } else {
                    int length = src_ptr - src_prev_ptr;
                    if (length != 0 && is_fname_reserved((char *) src_prev_ptr, length)) *dst++ = RESERVED_NAME_PREFIX_CHAR;

                    for (int i = 0; i < length; i++) {
                        *dst++ = toupper(*src_prev_ptr);
                        src_prev_ptr++;
                    }

                    if (*src_ptr == '.') {
                        *dst++ = *src_ptr++;
                        src_prev_ptr = src_ptr;
                        in_file_suffix = true;
                    } else {
                        in_file_name = false;
                    }
                }
            } else // in a suffix
            {
                if (*src_ptr && !isSDXPathSeparator(*src_ptr) && *src_ptr != SDX_GO_UP_DIR_CHAR) {
                    *dst++ = toupper(*src_ptr);
                    src_ptr++;
                } else {
                    in_file_name = false;
                    in_file_suffix = false;
                }
            }
        } else // outside file name
        {
            if (*src_ptr == SDX_GO_UP_DIR_CHAR) {
                *dst++ = '.';
                *dst++ = '.';
                *dst++ = HOST_SEPARATOR_CHAR;
                src_ptr++;
            } else if (isSDXPathSeparator(*src_ptr)) {
                if (dst_ptr == dst || *(dst - 1) != HOST_SEPARATOR_CHAR) *dst++ = HOST_SEPARATOR_CHAR; // make sure that the last character was a slash
                while (*src_ptr && isSDXPathSeparator(*src_ptr)) src_ptr++;                           // skip superfluous seperators
            } else if (*src_ptr == 0) {
                *dst = 0;
                break;
            } else {
                in_file_name = true;
                src_prev_ptr = src_ptr;
            }
        }
    }
}

/*************************************************************************
 * create_user_path() builds the complete path to a file
 * (without the file name itself)
 *
 * It consist of:
 * - DEVICE.dirname (path to the mounted folder)
 * - DEVICE.cwd (current working dir) in case the requested path is relative
 * - the requested path itself
 *************************************************************************/

static void create_user_path(uchar cunit, char *newpath)
{
    long sl, cwdo = 0;
    /* each '<' in the 64-byte SDX path becomes "../", hence the size */
    uchar upath[256];

    strcpy(newpath, device[cunit].dirname);

    path_copy(upath, device[cunit].parbuf.path);

    if (upath[0] != HOST_SEPARATOR_CHAR) {
        sl = strlen(newpath);
        if (sl && (newpath[sl - 1] != HOST_SEPARATOR_CHAR)) {
            newpath[sl++] = HOST_SEPARATOR_CHAR;
            newpath[sl] = 0;
        }
        if (device[cunit].cwd[0] == HOST_SEPARATOR_CHAR)
            cwdo++;

        path_copy((uchar *) newpath + sl, (uchar *) device[cunit].cwd + cwdo);

        sl = strlen(newpath);
        if (sl && (newpath[sl - 1] != HOST_SEPARATOR_CHAR)) {
            newpath[sl++] = HOST_SEPARATOR_CHAR;
            newpath[sl] = 0;
        }
    }
    strlcat(newpath, (char *) upath, PCL_PATH);
    sl = strlen(newpath);
    if (sl && (newpath[sl - 1] == HOST_SEPARATOR_CHAR))
        newpath[sl - 1] = 0;
}

/*************************************************************************/

static time_t timestamp2mtime(uchar *stamp)
{
    struct tm sdx_tm;

    memset(&sdx_tm, 0, sizeof(struct tm));

    sdx_tm.tm_sec = stamp[5];
    sdx_tm.tm_min = stamp[4];
    sdx_tm.tm_hour = stamp[3];
    sdx_tm.tm_mday = stamp[0];
    sdx_tm.tm_mon = stamp[1];
    sdx_tm.tm_year = stamp[2];

    if ((sdx_tm.tm_mday == 0) || (sdx_tm.tm_mon == 0))
        return 0;

    if (sdx_tm.tm_mon)
        sdx_tm.tm_mon--;

    if (sdx_tm.tm_year < 80)
        sdx_tm.tm_year += 2000;
    else
        sdx_tm.tm_year += 1900;

    sdx_tm.tm_year -= 1900;

    return mktime(&sdx_tm);
}

/*************************************************************************
 * Command: DDEVIC+DUNIT-1 = $6f, DAUX1 = parbuf size, DAUX2 = %vvvvuuuu
 * where: v - protocol version number (0), u - unit number
 *************************************************************************/

static void do_pclink(uchar devno, uchar ccom, uchar caux1, uchar caux2)
{
    uchar fno, ob[7], handle;
    ushort cunit = caux2 & 0x0f, parsize;
    ulong faux;
    struct stat sb;
    pcl_dirent_t *dp;
    static uchar old_ccom = 0;

    parsize = caux1 ? caux1 : 256;

    if (caux2 & 0xf0) /* protocol version number must be 0 */
    {
        sio_nak();
        return;
    }

    if (parsize > sizeof(PARBUF)) /* and not more than fits in parbuf */
    {
        sio_nak();
        return;
    }

    if (ccom == 'P') {
        PARBUF pbuf;
        bool ok;

        sio_ack(); /* ack the command */

        memset(&pbuf, 0, sizeof(PARBUF));

        ok = sio_recv_frame((uint8_t *) &pbuf, parsize);

        device[cunit].status.stat &= ~0x02;

        if (!ok) {
            sio_data_nak();
            device[cunit].status.stat |= 0x02;
            ESP_LOGD(TAG, "'P' bad data frame, expected size %u", parsize);
            device[cunit].status.err = 143;
            goto complete;
        }

        sio_data_ack(); /* ack the received block */

        device[cunit].status.stat &= ~0x04;

        if (memcmp(&pbuf, &device[cunit].parbuf, sizeof(PARBUF)) == 0) {
            /* this is a retry of P-block. Most commands don't like that */
            if ((pbuf.fno != 0x00) && (pbuf.fno != 0x01) && (pbuf.fno != 0x03) && (pbuf.fno != 0x04) && (pbuf.fno != 0x06) &&
                (pbuf.fno != 0x11) && (pbuf.fno != 0x13)) {
                ESP_LOGD(TAG, "PARBLK retry, ignored");
                goto complete;
            }
        }

        memcpy(&device[cunit].parbuf, &pbuf, sizeof(PARBUF));
    }

    fno = device[cunit].parbuf.fno;
    faux = device[cunit].parbuf.f1 + device[cunit].parbuf.f2 * 256 +
           device[cunit].parbuf.f3 * 65536;

    if (fno < (PCL_MAX_FNO + 1))
        ESP_LOGD(TAG, "%c %s (fno $%02X)", ccom, fun[fno], fno);

    handle = device[cunit].parbuf.handle;
    sio_trace("fno%02X/h%d", fno, handle);
    s_rep_fno = fno;
    s_rep_handle = handle;

    if (fno == 0x00) /* FREAD */
    {
        uchar *mem;
        ulong blk_size = (faux & 0x0000FFFFL), buffer;

        if (ccom == 'P') {
            if ((handle > 15) || (iodesc[handle].fps.file == NULL)) {
                ESP_LOGD(TAG, "bad handle 1 %d", handle);
                device[cunit].status.err = 134; /* bad file handle */
                goto complete;
            }

            if (blk_size == 0) {
                ESP_LOGD(TAG, "bad size $0000 (0)");
                device[cunit].status.err = 176;
                set_status_size(cunit, 0);
                goto complete;
            }

            device[cunit].status.err = 1;
            iodesc[handle].eof = 0;

            buffer = iodesc[handle].fpstat.st_size - iodesc[handle].fppos;

            if (buffer < blk_size) {
                blk_size = buffer;
                device[cunit].parbuf.f1 = (buffer & 0x00ff);
                device[cunit].parbuf.f2 = (buffer & 0xff00) >> 8;
                iodesc[handle].eof = 1;
                if (blk_size == 0)
                    device[cunit].status.err = 136;
            }
            ESP_LOGD(TAG, "size $%lx (%lu), buffer $%lx (%lu)", blk_size, blk_size, buffer, buffer);
            set_status_size(cunit, (ushort) blk_size);
            goto complete;
        }

        if ((ccom == 'R') && (old_ccom == 'R')) {
            sio_nak();
            ESP_LOGD(TAG, "serial communication error, abort");
            return;
        }

        mem = (uchar *) malloc(blk_size ? blk_size : 1);
        if (mem == NULL) {
            sio_nak();
            ESP_LOGW(TAG, "FREAD: no memory for %lu bytes", blk_size);
            return;
        }

        sio_ack(); /* ack the command */

        ESP_LOGD(TAG, "handle %d", handle);

        if (device[cunit].status.err == 1) {
            iodesc[handle].fpread = blk_size;

            if (iodesc[handle].fpmode & 0x10) {
                ulong rdata;
                int eof_sig;

                rdata = dir_read(mem, blk_size, handle, &eof_sig);

                if (rdata != blk_size) {
                    ESP_LOGD(TAG, "FREAD: cannot read %lu bytes from dir", blk_size);
                    if (eof_sig) {
                        iodesc[handle].fpread = rdata;
                        device[cunit].status.err = 136;
                    } else {
                        iodesc[handle].fpread = 0;
                        device[cunit].status.err = 255;
                    }
                }
            } else {
                if (fseek(iodesc[handle].fps.file, iodesc[handle].fppos, SEEK_SET)) {
                    ESP_LOGD(TAG, "FREAD: cannot seek to $%lx (%ld)", iodesc[handle].fppos, iodesc[handle].fppos);
                    device[cunit].status.err = 166;
                } else {
                    long fdata = fread(mem, sizeof(char), blk_size, iodesc[handle].fps.file);

                    if ((ulong) fdata != blk_size) {
                        ESP_LOGD(TAG, "FREAD: cannot read %lu bytes from file", blk_size);
                        if (feof(iodesc[handle].fps.file)) {
                            iodesc[handle].fpread = fdata;
                            device[cunit].status.err = 136;
                        } else {
                            iodesc[handle].fpread = 0;
                            device[cunit].status.err = 255;
                        }
                    }
                }
            }
        }

        iodesc[handle].fppos += iodesc[handle].fpread;

        if (device[cunit].status.err == 1) {
            if (iodesc[handle].eof)
                device[cunit].status.err = 136;
            else if (iodesc[handle].fppos == iodesc[handle].fpstat.st_size)
                device[cunit].status.err = 3;
        }

        set_status_size(cunit, iodesc[handle].fpread);

        ESP_LOGD(TAG, "FREAD: send $%lx (%lu), status $%02X", blk_size, blk_size, device[cunit].status.err);

        sio_complete();
        sio_send_frame(mem, blk_size);

        free(mem);

        goto exit;
    }

    if (fno == 0x01) /* FWRITE */
    {
        uchar *mem;
        ulong blk_size = (faux & 0x0000FFFFL);

        if (ccom == 'P') {
            if ((handle > 15) || (iodesc[handle].fps.file == NULL)) {
                ESP_LOGD(TAG, "bad handle 2 %d", handle);
                device[cunit].status.err = 134; /* bad file handle */
                goto complete;
            }

            if (blk_size == 0) {
                ESP_LOGD(TAG, "bad size $0000 (0)");
                device[cunit].status.err = 176;
                set_status_size(cunit, 0);
                goto complete;
            }

            device[cunit].status.err = 1;

            ESP_LOGD(TAG, "size $%lx (%lu)", blk_size, blk_size);
            set_status_size(cunit, (ushort) blk_size);
            goto complete;
        }

        if ((ccom == 'R') && (old_ccom == 'R')) {
            sio_nak();
            ESP_LOGD(TAG, "serial communication error, abort");
            return;
        }

        mem = (uchar *) malloc(blk_size ? blk_size : 1);
        if (mem == NULL) {
            sio_nak();
            ESP_LOGW(TAG, "FWRITE: no memory for %lu bytes", blk_size);
            return;
        }

        sio_ack(); /* ack the command */

        ESP_LOGD(TAG, "handle %d", handle);

        if (!sio_recv_frame(mem, blk_size)) {
            sio_data_nak();
            ESP_LOGD(TAG, "FWRITE: block CRC mismatch");
            device[cunit].status.err = 143;
            free(mem);
            goto complete;
        }

        sio_data_ack(); /* ack the block of data */

        /*
         * Seek only now: fseek() flushes the previous block to the disk, and
         * on a floppy that waits for the motor. The Atari wants the data
         * block acked long before that.
         */
        if ((iodesc[handle].fpmode & 0x10) == 0) {
            if (fseek(iodesc[handle].fps.file, iodesc[handle].fppos, SEEK_SET)) {
                ESP_LOGD(TAG, "FWRITE: cannot seek to $%lx (%ld)", iodesc[handle].fppos, iodesc[handle].fppos);
                device[cunit].status.err = 166;
            }
        }

        if (device[cunit].status.err == 1) {
            long rdata;

            iodesc[handle].fpread = blk_size;

            if (iodesc[handle].fpmode & 0x10) {
                /* ignore raw dir writes */
            } else {
                rdata = fwrite(mem, sizeof(char), blk_size, iodesc[handle].fps.file);
                s_dirty[handle] = true;

                if ((ulong) rdata != blk_size) {
                    ESP_LOGD(TAG, "FWRITE: cannot write %lu bytes to file", blk_size);
                    iodesc[handle].fpread = rdata;
                    device[cunit].status.err = 255;
                }
            }
        }

        iodesc[handle].fppos += iodesc[handle].fpread;

        set_status_size(cunit, iodesc[handle].fpread);

        ESP_LOGD(TAG, "FWRITE: received $%lx (%lu), status $%02X", blk_size, blk_size, device[cunit].status.err);

        free(mem);
        goto complete;
    }

    if (fno == 0x02) /* FSEEK */
    {
        ulong newpos = faux;

        if ((handle > 15) || (iodesc[handle].fps.file == NULL)) {
            ESP_LOGD(TAG, "bad handle 3 %d", handle);
            device[cunit].status.err = 134; /* bad file handle */
            goto complete;
        }

        if (ccom == 'R') {
            sio_ack(); /* ack the command */
            ESP_LOGD(TAG, "bad exec");
            device[cunit].status.err = 176;
            goto complete;
        }

        device[cunit].status.err = 1;

        ESP_LOGD(TAG, "handle %d, newpos $%lx (%lu)", handle, newpos, newpos);

        if (iodesc[handle].fpmode & 0x08)
            iodesc[handle].fppos = newpos;
        else {
            if (newpos <= (ulong) iodesc[handle].fpstat.st_size)
                iodesc[handle].fppos = newpos;
            else
                device[cunit].status.err = 166;
        }

        goto complete;
    }

    if ((fno == 0x03) || (fno == 0x04)) /* FTELL/FLEN */
    {
        ulong outval = 0;
        uchar out[3];

        if (ccom == 'P') {
            if ((handle > 15) || (iodesc[handle].fps.file == NULL)) {
                ESP_LOGD(TAG, "bad handle 4 %d", handle);
                device[cunit].status.err = 134; /* bad file handle */
                goto complete;
            }

            device[cunit].status.err = 1;
            goto complete;
        }

        sio_ack(); /* ack the command */

        if (fno == 0x03)
            outval = iodesc[handle].fppos;
        else
            outval = iodesc[handle].fpstat.st_size;

        ESP_LOGD(TAG, "handle %d, send $%lx (%lu)", handle, outval, outval);

        out[0] = (uchar) (outval & 0x000000ffL);
        out[1] = (uchar) ((outval & 0x0000ff00L) >> 8);
        out[2] = (uchar) ((outval & 0x00ff0000L) >> 16);

        sio_complete();
        sio_send_frame(out, sizeof(out));

        goto exit;
    }

    if (fno == 0x06) /* FNEXT */
    {
        if (ccom == 'P') {
            device[cunit].status.err = 1;
            goto complete;
        }

        if ((ccom == 'R') && (old_ccom == 'R')) {
            sio_nak();
            ESP_LOGD(TAG, "serial communication error, abort");
            return;
        }

        sio_ack(); /* ack the command */

        memset(pcl_dbf.dirbuf, 0, sizeof(pcl_dbf.dirbuf));

        if ((handle > 15) || (iodesc[handle].fps.file == NULL)) {
            ESP_LOGD(TAG, "bad handle 5 %d", handle);
            device[cunit].status.err = 134; /* bad file handle */
        } else {
            int eof_flg, match = 0;

            do {
                struct stat ts;

                memset(&ts, 0, sizeof(ts));
                memset(pcl_dbf.dirbuf, 0, sizeof(pcl_dbf.dirbuf));
                iodesc[handle].fppos += dir_read(pcl_dbf.dirbuf, sizeof(pcl_dbf.dirbuf), handle, &eof_flg);

                if (!eof_flg) {
                    /* fake stat to satisfy match_dos_names() */
                    if ((pcl_dbf.dirbuf[0] & 0x01) == 0)
                        ts.st_mode |= S_IWUSR;
                    if (pcl_dbf.dirbuf[0] & 0x20)
                        ts.st_mode |= S_IFDIR;
                    else
                        ts.st_mode |= S_IFREG;

                    match = !match_dos_names((char *) pcl_dbf.dirbuf + 6, iodesc[handle].fpname, iodesc[handle].fatr1, &ts);
                }

            } while (!eof_flg && !match);

            if (eof_flg) {
                ESP_LOGD(TAG, "FNEXT: EOF");
                device[cunit].status.err = 136;
            } else if (iodesc[handle].fppos == iodesc[handle].fpstat.st_size)
                device[cunit].status.err = 3;
        }

        /* avoid the 4th execution stage */
        pcl_dbf.handle = device[cunit].status.err;

        sio_complete();
        sio_send_frame((uint8_t *) &pcl_dbf, sizeof(pcl_dbf));

        goto exit;
    }

    if (fno == 0x07) /* FCLOSE */
    {
        uchar fpmode;
        time_t mtime;
        char pathname[PCL_PATH];

        if (ccom == 'R') {
            sio_ack(); /* ack the command */
            device[cunit].status.err = 176;
            ESP_LOGD(TAG, "bad exec");
            goto complete;
        }

        if ((handle > 15) || (iodesc[handle].fps.file == NULL)) {
            ESP_LOGD(TAG, "bad handle 6 %d", handle);
            device[cunit].status.err = 134; /* bad file handle */
            goto complete;
        }

        ESP_LOGD(TAG, "handle %d", handle);

        device[cunit].status.err = 1;

        fpmode = iodesc[handle].fpmode;
        mtime = iodesc[handle].fpstat.st_mtime;

        strcpy(pathname, iodesc[handle].pathname);

        fps_close(handle); /* this clears out iodesc[handle] */

        if (mtime && (fpmode & 0x08)) {
            struct utimbuf ub;
            ub.actime = mtime;
            ub.modtime = mtime;
            utime(pathname, &ub);
        }
        goto complete;
    }

    if (fno == 0x08) /* INIT */
    {
        if (ccom == 'R') {
            sio_ack(); /* ack the command */
            device[cunit].status.err = 176;
            ESP_LOGD(TAG, "bad exec");
            goto complete;
        }

        do_pclink_init(0);

        device[cunit].parbuf.handle = 0xff;
        device[cunit].status.none = PCLINK_CDEVIC;
        device[cunit].status.err = 1;
        goto complete;
    }

    if ((fno == 0x09) || (fno == 0x0a)) /* FOPEN/FFIRST */
    {
        if (ccom == 'P') {
            ESP_LOGD(TAG, "mode: $%02X, atr1: $%02X, atr2: $%02X, path: '%s', name: '%.11s'",
                     device[cunit].parbuf.fmode, device[cunit].parbuf.fatr1, device[cunit].parbuf.fatr2,
                     (const char *) device[cunit].parbuf.path, (const char *) device[cunit].parbuf.name);

            device[cunit].status.err = 1;

            if (fno == 0x0a)
                device[cunit].parbuf.fmode |= 0x10;
            goto complete;
        } else /* ccom not 'P', execution stage */
        {
            PCLDIR *dh;
            uchar i;
            long sl;
            struct stat tempstat;
            char newpath[PCL_PATH], raw_name[12];

            if ((ccom == 'R') && (old_ccom == 'R')) {
                sio_nak();
                ESP_LOGD(TAG, "serial communication error, abort");
                return;
            }

            sio_ack(); /* ack the command */

            memset(&pcl_dbf, 0, sizeof(pcl_dbf));
            memset(raw_name, 0, sizeof(raw_name));
            memcpy(raw_name, device[cunit].parbuf.name, 8 + 3);

            if (((device[cunit].parbuf.fmode & 0x0c) == 0) ||
                ((device[cunit].parbuf.fmode & 0x18) == 0x18)) {
                ESP_LOGD(TAG, "unsupported fmode ($%02X)", device[cunit].parbuf.fmode);
                device[cunit].status.err = 146;
                goto complete_fopen;
            }

            create_user_path(cunit, newpath);
            sio_trace("path[%s]", newpath);

            if (!validate_user_path(device[cunit].dirname, newpath)) {
                ESP_LOGD(TAG, "invalid path 1 '%s'", newpath);
                device[cunit].status.err = 150;
                goto complete_fopen;
            }

            ESP_LOGD(TAG, "local path '%s'", newpath);

            for (i = 0; i < 16; i++) {
                if (iodesc[i].fps.file == NULL)
                    break;
            }
            if (i > 15) {
                ESP_LOGD(TAG, "FOPEN: too many channels open");
                device[cunit].status.err = 161;
                goto complete_fopen;
            }

            if (pcl_stat(newpath, &tempstat) < 0) {
                ESP_LOGD(TAG, "FOPEN: cannot stat '%s'", newpath);
                device[cunit].status.err = 150;
                goto complete_fopen;
            }

            sio_trace("valid");
            dh = pcl_opendir(newpath);
            sio_trace("opendir%s", dh ? "" : "-fail");
            if (dh == NULL) {
                ESP_LOGD(TAG, "FOPEN: cannot open dir '%s'", newpath);
                device[cunit].status.err = 150;
                goto complete_fopen;
            }

            if (device[cunit].parbuf.fmode & 0x10) {
                iodesc[i].fps.dir = dh;
                memcpy(&sb, &tempstat, sizeof(sb));
            } else {
                while ((dp = pcl_readdir(dh)) != NULL) {
                    if (check_dos_name(newpath, dp, &sb))
                        continue;

                    /* convert 8+3 to NNNNNNNNXXX */
                    ugefina(dp->d_name, raw_name);

                    /* match */
                    if (match_dos_names(raw_name,
                                        (char *) device[cunit].parbuf.name,
                                        device[cunit].parbuf.fatr1, &sb) == 0)
                        break;
                }

                sl = strlen(newpath);
                if (sl && (newpath[sl - 1] != HOST_SEPARATOR_CHAR)) {
                    newpath[sl] = HOST_SEPARATOR_CHAR;
                    newpath[sl + 1] = 0;
                }

                if (dp) {
                    if (is_fname_reserved(dp->d_name, -1)) {
                        strlcat(newpath, RESERVED_NAME_PREFIX_STR, sizeof(newpath));
                    }
                    strlcat(newpath, dp->d_name, sizeof(newpath));
                    /* convert 8+3 to NNNNNNNNXXX */
                    ugefina(dp->d_name, raw_name);
                    if ((device[cunit].parbuf.fmode & 0x0c) == 0x08)
                        sb.st_mtime = timestamp2mtime(&device[cunit].parbuf.f1);
                } else {
                    if ((device[cunit].parbuf.fmode & 0x0c) == 0x04) {
                        ESP_LOGD(TAG, "FOPEN: file not found");
                        device[cunit].status.err = 170;
                        pcl_closedir(dh);
                        goto complete_fopen;
                    } else {
                        char name83[13];

                        ESP_LOGD(TAG, "FOPEN: creating file");

                        /* convert NNNNNNNNXXX to 8+3 */
                        uexpand(device[cunit].parbuf.name, name83);

                        if (validate_dos_name(name83)) {
                            ESP_LOGD(TAG, "FOPEN: bad filename '%s'", name83);
                            device[cunit].status.err = 165; /* bad filename */
                            pcl_closedir(dh);
                            goto complete_fopen;
                        }

                        if (is_fname_reserved(name83, -1)) {
                            strlcat(newpath, RESERVED_NAME_PREFIX_STR, sizeof(newpath));
                        }
                        strlcat(newpath, name83, sizeof(newpath));
                        /* convert 8+3 to NNNNNNNNXXX */
                        ugefina(name83, raw_name);

                        memset(&sb, 0, sizeof(struct stat));
                        sb.st_mode = S_IFREG | S_IRUSR | S_IWUSR;

                        sb.st_mtime = timestamp2mtime(&device[cunit].parbuf.f1);
                    }
                }

                pcl_closedir(dh);

                ESP_LOGD(TAG, "FOPEN: full local path '%s'", newpath);

                if (pcl_stat(newpath, &tempstat) < 0) {
                    if ((device[cunit].parbuf.fmode & 0x0c) == 0x04) {
                        ESP_LOGD(TAG, "FOPEN: cannot stat '%s'", newpath);
                        device[cunit].status.err = 170;
                        goto complete_fopen;
                    }
                } else {
                    if (device[cunit].parbuf.fmode & 0x08) {
                        if ((tempstat.st_mode & S_IWUSR) == 0) {
                            ESP_LOGD(TAG, "FOPEN: '%s' is read-only", newpath);
                            device[cunit].status.err = 151;
                            goto complete_fopen;
                        }
                    }
                }

                if ((device[cunit].parbuf.fmode & 0x0d) == 0x04)
                    iodesc[i].fps.file = fopen(newpath, "rb");
                else if ((device[cunit].parbuf.fmode & 0x0d) == 0x08) {
                    iodesc[i].fps.file = fopen(newpath, "wb");
                    if (iodesc[i].fps.file)
                        sb.st_size = 0;
                } else if ((device[cunit].parbuf.fmode & 0x0d) == 0x09) {
                    iodesc[i].fps.file = fopen(newpath, "rb+");
                    if (iodesc[i].fps.file)
                        fseek(iodesc[i].fps.file, sb.st_size, SEEK_SET);
                } else if ((device[cunit].parbuf.fmode & 0x0d) == 0x0c)
                    iodesc[i].fps.file = fopen(newpath, "rb+");
            }

            if (iodesc[i].fps.file == NULL) {
                ESP_LOGD(TAG, "FOPEN: cannot open '%s', %s (%d)", newpath, strerror(errno), errno);
                if (device[cunit].parbuf.fmode & 0x04)
                    device[cunit].status.err = 170;
                else
                    device[cunit].status.err = 151;
                goto complete_fopen;
            }

            handle = device[cunit].parbuf.handle = i;

            iodesc[handle].devno = devno;
            iodesc[handle].cunit = cunit;
            iodesc[handle].fpmode = device[cunit].parbuf.fmode;
            iodesc[handle].fatr1 = device[cunit].parbuf.fatr1;
            iodesc[handle].fatr2 = device[cunit].parbuf.fatr2;
            iodesc[handle].t1 = device[cunit].parbuf.f1;
            iodesc[handle].t2 = device[cunit].parbuf.f2;
            iodesc[handle].t3 = device[cunit].parbuf.f3;
            iodesc[handle].d1 = device[cunit].parbuf.f4;
            iodesc[handle].d2 = device[cunit].parbuf.f5;
            iodesc[handle].d3 = device[cunit].parbuf.f6;
            iodesc[handle].fppos = 0L;
            strcpy(iodesc[handle].pathname, newpath);
            memcpy((void *) &iodesc[handle].fpstat, (void *) &sb, sizeof(struct stat));

            if (iodesc[handle].fpmode & 0x10)
                memcpy(iodesc[handle].fpname, device[cunit].parbuf.name, sizeof(iodesc[i].fpname));
            else
                memcpy(iodesc[handle].fpname, raw_name, sizeof(iodesc[handle].fpname));

            iodesc[handle].fpstat.st_size = get_file_len(handle);
            sio_trace("len%ld", (long) iodesc[handle].fpstat.st_size);

            if ((iodesc[handle].fpmode & 0x1d) == 0x09)
                iodesc[handle].fppos = iodesc[handle].fpstat.st_size;

            memset(pcl_dbf.dirbuf, 0, sizeof(pcl_dbf.dirbuf));

            pcl_dbf.handle = handle;
            s_rep_handle = handle; /* the new handle, for the display */

            unix_time_2_sdx(&iodesc[handle].fpstat.st_mtime, ob);

            ESP_LOGD(TAG, "FOPEN: %s handle %d", (iodesc[handle].fpmode & 0x08) ? "write" : "read", handle);

            if (iodesc[handle].fpmode & 0x10) {
                int eof_sig;

                iodesc[handle].dir_cache = cache_dir(handle);
                sio_trace("cached");
                if (iodesc[handle].dir_cache == NULL) {
                    ESP_LOGW(TAG, "FOPEN: no memory for the directory");
                    fps_close(handle);
                    device[cunit].status.err = 255;
                    pcl_dbf.handle = 255;
                    goto complete_fopen;
                }
                iodesc[handle].fppos += dir_read(pcl_dbf.dirbuf, sizeof(pcl_dbf.dirbuf), handle, &eof_sig);

                if (eof_sig) {
                    ESP_LOGD(TAG, "FOPEN: dir EOF?");
                    device[cunit].status.err = 136;
                } else if (iodesc[handle].fppos == iodesc[handle].fpstat.st_size)
                    device[cunit].status.err = 3;
            } else {
                int x;
                ulong dlen = iodesc[handle].fpstat.st_size;

                memset(pcl_dbf.dirbuf + 6, 0x20, 11);
                pcl_dbf.dirbuf[3] = (uchar) (dlen & 0x000000ffL);
                pcl_dbf.dirbuf[4] = (uchar) ((dlen & 0x0000ff00L) >> 8);
                pcl_dbf.dirbuf[5] = (uchar) ((dlen & 0x00ff0000L) >> 16);
                memcpy(pcl_dbf.dirbuf + 17, ob, 6);

                pcl_dbf.dirbuf[0] = 0x08;

                if ((iodesc[handle].fpstat.st_mode & S_IWUSR) == 0)
                    pcl_dbf.dirbuf[0] |= 0x01; /* protected */
                if (S_ISDIR(iodesc[handle].fpstat.st_mode))
                    pcl_dbf.dirbuf[0] |= 0x20; /* directory */

                x = 0;
                while (iodesc[handle].fpname[x] && (x < 11)) {
                    pcl_dbf.dirbuf[6 + x] = iodesc[handle].fpname[x];
                    x++;
                }
            }

        complete_fopen:
            sio_trace("err%d", device[cunit].status.err);
            sio_complete();
            sio_send_frame((uint8_t *) &pcl_dbf, sizeof(pcl_dbf));

            goto exit;
        }
    }

    if (fno == 0x0b) /* RENAME/RENDIR */
    {
        char newpath[PCL_PATH];
        PCLDIR *renamedir;
        ulong fcnt = 0;

        if (ccom == 'R') {
            sio_ack(); /* ack the command */
            device[cunit].status.err = 176;
            ESP_LOGD(TAG, "bad exec");
            goto complete;
        }

        create_user_path(cunit, newpath);

        if (!validate_user_path(device[cunit].dirname, newpath)) {
            ESP_LOGD(TAG, "invalid path 2 '%s'", newpath);
            device[cunit].status.err = 150;
            goto complete;
        }

        renamedir = pcl_opendir(newpath);

        if (renamedir == NULL) {
            ESP_LOGD(TAG, "cannot open dir '%s'", newpath);
            device[cunit].status.err = 255;
            goto complete;
        }

        device[cunit].status.err = 1;

        while ((dp = pcl_readdir(renamedir)) != NULL) {
            char raw_name[12];

            if (check_dos_name(newpath, dp, &sb))
                continue;

            /* convert 8+3 to NNNNNNNNXXX */
            ugefina(dp->d_name, raw_name);

            /* match */
            if (match_dos_names(raw_name, (char *) device[cunit].parbuf.name,
                                device[cunit].parbuf.fatr1 | RA_NO_PROTECT, &sb) == 0) {
                char xpath[PCL_PATH], xpath2[PCL_PATH], newname[16];
                uchar names[12];
                struct stat dummy;
                ushort x;

                fcnt++;

                strcpy(xpath, newpath);
                strlcat(xpath, HOST_SEPARATOR_STR, sizeof(xpath));
                if (is_fname_reserved(dp->d_name, -1)) {
                    strlcat(xpath, RESERVED_NAME_PREFIX_STR, sizeof(xpath));
                }
                strlcat(xpath, dp->d_name, sizeof(xpath));

                memcpy(names, device[cunit].parbuf.names, 12);

                for (x = 0; x < 11; x++) {
                    if (names[x] == '?')
                        names[x] = raw_name[x];
                }

                /* convert NNNNNNNNXXX to 8+3 */
                uexpand(names, newname);

                strcpy(xpath2, newpath);
                strlcat(xpath2, HOST_SEPARATOR_STR, sizeof(xpath2));
                if (is_fname_reserved(newname, -1)) {
                    strlcat(xpath2, RESERVED_NAME_PREFIX_STR, sizeof(xpath2));
                }
                strlcat(xpath2, newname, sizeof(xpath2));

                ESP_LOGD(TAG, "RENAME: renaming '%s' -> '%s'", dp->d_name, newname);

                /* FAT is case-insensitive: a rename that only changes case finds itself */
                if (strcasecmp(xpath, xpath2) != 0 && pcl_stat(xpath2, &dummy) == 0) {
                    ESP_LOGD(TAG, "RENAME: '%s' already exists", xpath2);
                    device[cunit].status.err = 151;
                    break;
                }

                if (rename(xpath, xpath2)) {
                    ESP_LOGD(TAG, "RENAME: %s", strerror(errno));
                    device[cunit].status.err = 255;
                }
            }
        }

        pcl_closedir(renamedir);

        if ((fcnt == 0) && (device[cunit].status.err == 1))
            device[cunit].status.err = 170;
        goto complete;
    }

    if (fno == 0x0c) /* REMOVE */
    {
        char newpath[PCL_PATH];
        PCLDIR *deldir;
        ulong delcnt = 0;

        if (ccom == 'R') {
            sio_ack(); /* ack the command */
            device[cunit].status.err = 176;
            ESP_LOGD(TAG, "bad exec");
            goto complete;
        }

        create_user_path(cunit, newpath);

        if (!validate_user_path(device[cunit].dirname, newpath)) {
            ESP_LOGD(TAG, "invalid path 3 '%s'", newpath);
            device[cunit].status.err = 150;
            goto complete;
        }

        ESP_LOGD(TAG, "local path '%s'", newpath);

        deldir = pcl_opendir(newpath);

        if (deldir == NULL) {
            ESP_LOGD(TAG, "cannot open dir '%s'", newpath);
            device[cunit].status.err = 255;
            goto complete;
        }

        device[cunit].status.err = 1;

        while ((dp = pcl_readdir(deldir)) != NULL) {
            char raw_name[12];

            if (check_dos_name(newpath, dp, &sb))
                continue;

            /* convert 8+3 to NNNNNNNNXXX */
            ugefina(dp->d_name, raw_name);

            /* match */
            if (match_dos_names(raw_name, (char *) device[cunit].parbuf.name,
                                RA_NO_PROTECT | RA_NO_SUBDIR | RA_NO_HIDDEN, &sb) == 0) {
                char xpath[PCL_PATH];

                strcpy(xpath, newpath);
                strlcat(xpath, HOST_SEPARATOR_STR, sizeof(xpath));
                if (is_fname_reserved(dp->d_name, -1)) {
                    strlcat(xpath, RESERVED_NAME_PREFIX_STR, sizeof(xpath));
                }
                strlcat(xpath, dp->d_name, sizeof(xpath));

                if (!S_ISDIR(sb.st_mode)) {
                    ESP_LOGD(TAG, "REMOVE: delete '%s'", xpath);
                    if (unlink(xpath)) {
                        ESP_LOGD(TAG, "REMOVE: cannot delete '%s'", xpath);
                        device[cunit].status.err = 255;
                    }
                    delcnt++;
                }
            }
        }
        pcl_closedir(deldir);
        if (delcnt == 0)
            device[cunit].status.err = 170;
        goto complete;
    }

    if (fno == 0x0d) /* CHMOD */
    {
        char newpath[PCL_PATH];
        PCLDIR *chmdir;
        ulong fcnt = 0;
        uchar fatr2 = device[cunit].parbuf.fatr2;

        if (ccom == 'R') {
            sio_ack(); /* ack the command */
            device[cunit].status.err = 176;
            ESP_LOGD(TAG, "bad exec");
            goto complete;
        }

        if (fatr2 & (SA_SUBDIR | SA_UNSUBDIR)) {
            ESP_LOGD(TAG, "illegal fatr2 $%02X", fatr2);
            device[cunit].status.err = 146;
            goto complete;
        }

        create_user_path(cunit, newpath);

        if (!validate_user_path(device[cunit].dirname, newpath)) {
            ESP_LOGD(TAG, "invalid path 4 '%s'", newpath);
            device[cunit].status.err = 150;
            goto complete;
        }

        chmdir = pcl_opendir(newpath);

        if (chmdir == NULL) {
            ESP_LOGD(TAG, "CHMOD: cannot open dir '%s'", newpath);
            device[cunit].status.err = 255;
            goto complete;
        }

        device[cunit].status.err = 1;

        while ((dp = pcl_readdir(chmdir)) != NULL) {
            char raw_name[12];

            if (check_dos_name(newpath, dp, &sb))
                continue;

            /* convert 8+3 to NNNNNNNNXXX */
            ugefina(dp->d_name, raw_name);

            /* match */
            if (match_dos_names(raw_name, (char *) device[cunit].parbuf.name,
                                device[cunit].parbuf.fatr1, &sb) == 0) {
                char xpath[PCL_PATH];

                strcpy(xpath, newpath);
                strlcat(xpath, HOST_SEPARATOR_STR, sizeof(xpath));
                if (is_fname_reserved(dp->d_name, -1)) {
                    strlcat(xpath, RESERVED_NAME_PREFIX_STR, sizeof(xpath));
                }
                strlcat(xpath, dp->d_name, sizeof(xpath));
                ESP_LOGD(TAG, "CHMOD: change atrs in '%s'", xpath);

                /* Only the protect bit maps to FAT (read-only); hidden and archive are ignored */
                if (fatr2 & (SA_PROTECT | SA_UNPROTECT)) {
                    if (fatvol_set_readonly(xpath, (fatr2 & SA_PROTECT) != 0) != ESP_OK) {
                        ESP_LOGD(TAG, "CHMOD: failed on '%s'", xpath);
                        device[cunit].status.err = 255;
                    }
                }
                fcnt++;
            }
        }
        pcl_closedir(chmdir);
        if (fcnt == 0)
            device[cunit].status.err = 170;
        goto complete;
    }

    if (fno == 0x0e) /* MKDIR - warning, fatr2 is bogus */
    {
        char newpath[PCL_PATH], fname[13];
        uchar dt[6];
        struct stat dummy;

        if (ccom == 'R') {
            sio_ack(); /* ack the command */
            device[cunit].status.err = 176;
            ESP_LOGD(TAG, "bad exec");
            goto complete;
        }

        create_user_path(cunit, newpath);

        if (!validate_user_path(device[cunit].dirname, newpath)) {
            ESP_LOGD(TAG, "invalid path 5 '%s'", newpath);
            device[cunit].status.err = 150;
            goto complete;
        }

        /* convert NNNNNNNNXXX to 8+3 */
        uexpand(device[cunit].parbuf.name, fname);

        if (validate_dos_name(fname)) {
            ESP_LOGD(TAG, "bad dir name '%s'", fname);
            device[cunit].status.err = 165;
            goto complete;
        }

        strlcat(newpath, HOST_SEPARATOR_STR, sizeof(newpath));
        if (is_fname_reserved(fname, -1)) {
            strlcat(newpath, RESERVED_NAME_PREFIX_STR, sizeof(newpath));
        }
        strlcat(newpath, fname, sizeof(newpath));

        memcpy(dt, &device[cunit].parbuf.f1, sizeof(dt));

        ESP_LOGD(TAG, "making dir '%s', time %d-%d-%d %d:%d:%d", newpath, dt[0], dt[1], dt[2], dt[3], dt[4], dt[5]);

        if (pcl_stat(newpath, &dummy) == 0) {
            ESP_LOGD(TAG, "MKDIR: '%s' already exists", newpath);
            device[cunit].status.err = 151;
            goto complete;
        }

        if (mkdir(newpath, S_IRWXU | S_IRWXG | S_IRWXO)) {
            ESP_LOGD(TAG, "MKDIR: cannot make dir '%s'", newpath);
            device[cunit].status.err = 255;
        } else {
            time_t mtime = timestamp2mtime(dt);
            device[cunit].status.err = 1;
            if (mtime) {
                struct utimbuf ub;
                ub.actime = mtime;
                ub.modtime = mtime;
                utime(newpath, &ub);
            }
        }
        goto complete;
    }

    if (fno == 0x0f) /* RMDIR */
    {
        char newpath[PCL_PATH], fname[13];

        if (ccom == 'R') {
            sio_ack(); /* ack the command */
            device[cunit].status.err = 176;
            ESP_LOGD(TAG, "bad exec");
            goto complete;
        }

        create_user_path(cunit, newpath);

        if (!validate_user_path(device[cunit].dirname, newpath)) {
            ESP_LOGD(TAG, "invalid path 6 '%s'", newpath);
            device[cunit].status.err = 150;
            goto complete;
        }

        /* convert NNNNNNNNXXX to 8+3 */
        uexpand(device[cunit].parbuf.name, fname);

        if (validate_dos_name(fname)) {
            ESP_LOGD(TAG, "bad dir name '%s'", fname);
            device[cunit].status.err = 165;
            goto complete;
        }

        strlcat(newpath, HOST_SEPARATOR_STR, sizeof(newpath));
        if (is_fname_reserved(fname, -1)) {
            strlcat(newpath, RESERVED_NAME_PREFIX_STR, sizeof(newpath));
        }
        strlcat(newpath, fname, sizeof(newpath));

        if (pcl_stat(newpath, &sb) < 0) {
            ESP_LOGD(TAG, "cannot stat '%s'", newpath);
            device[cunit].status.err = 170;
            goto complete;
        }

        if (!S_ISDIR(sb.st_mode)) {
            ESP_LOGD(TAG, "'%s' is not a directory", newpath);
            device[cunit].status.err = 170;
            goto complete;
        }

        if ((sb.st_mode & S_IWUSR) == 0) {
            ESP_LOGD(TAG, "dir '%s' is write-protected", newpath);
            device[cunit].status.err = 170;
            goto complete;
        }

        ESP_LOGD(TAG, "delete dir '%s'", newpath);

        device[cunit].status.err = 1;

        if (rmdir(newpath)) {
            ESP_LOGD(TAG, "RMDIR: cannot del '%s', %s (%d)", newpath, strerror(errno), errno);
            /* FatFs reports a non-empty directory as FR_DENIED, which the VFS maps to EACCES */
            if (errno == ENOTEMPTY || errno == EACCES)
                device[cunit].status.err = 167;
            else
                device[cunit].status.err = 255;
        }
        goto complete;
    }

    if (fno == 0x10) /* CHDIR */
    {
        ulong i;
        char newpath[PCL_PATH];

        if (ccom == 'R') {
            sio_ack(); /* ack the command */
            device[cunit].status.err = 176;
            ESP_LOGD(TAG, "bad exec");
            goto complete;
        }

        create_user_path(cunit, newpath);

        /* also resolves ".." and checks it is a directory, so no chdir() is needed */
        if (!validate_user_path(device[cunit].dirname, newpath)) {
            ESP_LOGD(TAG, "invalid path 7 '%s'", newpath);
            device[cunit].status.err = 150;
            goto complete;
        }

        /* validate_user_path() guarantees that .dirname is part of newpath */
        i = strlen(device[cunit].dirname);

        // copy the new working directory to cwd (current working directory)
        // and remove RESERVED_NAME_PREFIX_CHAR (i.e. replace "!com1" with "com1")
        // to report proper names to SDX
        char *src_ptr = newpath + i;
        char *dst_ptr = (char *) device[cunit].cwd;
        char *dst_end = dst_ptr + sizeof(device[cunit].cwd) - 1;
        while (*src_ptr && dst_ptr < dst_end) {
            if (*src_ptr != RESERVED_NAME_PREFIX_CHAR) {
                *dst_ptr++ = *src_ptr;
            }
            src_ptr++;
        }
        *dst_ptr = 0;

        ESP_LOGD(TAG, "new current dir '%s'", (char *) device[cunit].cwd);

        device[cunit].status.err = 1;

        goto complete;
    }

    if (fno == 0x11) /* GETCWD */
    {
        int i;
        uchar tempcwd[65];

        device[cunit].status.err = 1;

        if (ccom == 'P')
            goto complete;

        sio_ack(); /* ack the command */

        memset(tempcwd, 0, sizeof(tempcwd));

        for (i = 0; device[cunit].cwd[i] && (i < 64); i++) {
            uchar a;

            a = toupper(device[cunit].cwd[i]);
            if (a == HOST_SEPARATOR_CHAR)
                a = '>';
            tempcwd[i] = a;
        }

        tempcwd[i] = 0;

        ESP_LOGD(TAG, "send '%s'", (const char *) tempcwd);

        sio_complete();
        sio_send_frame(tempcwd, sizeof(tempcwd) - 1);

        goto exit;
    }

    if (fno == 0x13) /* DFREE */
    {
        FILE *vf;
        int x;
        uchar c = 0, volname[8];
        char lpath[PCL_PATH + sizeof(DEVICE_LABEL) + 1];
        static uchar dfree[65] =
            {
                0x21,                                           /* data format version */
                0x00, 0x00,                                     /* main directory ptr */
                0xff, 0xff,                                     /* total sectors */
                0xff, 0xff,                                     /* free sectors */
                0x00,                                           /* bitmap length */
                0x00, 0x00,                                     /* bitmap begin */
                0x00, 0x00,                                     /* filef */
                0x00, 0x00,                                     /* dirf */
                0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, /* volume name */
                0x00,                                           /* number of tracks */
                0x01,                                           /* bytes per sector, encoded */
                0x80,                                           /* version number */
                0x00, 0x02,                                     /* real bps */
                0x00, 0x00,                                     /* fmapen */
                0x01,                                           /* sectors per cluster */
                0x00, 0x00,                                     /* nr seq and rnd */
                0x00, 0x00,                                     /* bootp */
                0x00,                                           /* lock */

                0, 0, 0, 0, 0, 0, 0, 0,
                0, 0, 0, 0, 0, 0, 0, 0,
                0, 0, 0, 0, 0, 0, 0, 0,
                0, 0, 0, 0, 0,
                0 /* CRC */
            };

        device[cunit].status.err = 1;

        if (ccom == 'P')
            goto complete;

        sio_ack(); /* ack the command */

        memset(dfree + 0x0e, 0x020, 8);

        snprintf(lpath, sizeof(lpath), "%s" HOST_SEPARATOR_STR DEVICE_LABEL, device[cunit].dirname);

        ESP_LOGD(TAG, "reading '%s'", lpath);

        vf = fopen(lpath, "rb");

        if (vf) {
            int r;
            uchar a;

            r = fread(volname, sizeof(uchar), 8, vf);

            fclose(vf);

            for (x = 0; x < r; x++) {
                a = volname[x];
                if (a == 0x9b)
                    break;
                dfree[14 + x] = a;
            }
        }

        x = 0;
        while (x < 8) {
            c |= dfree[14 + x];
            x++;
        }

        if (c == 0x20) {
            memcpy(dfree + 14, "PCLink  ", 8);
            dfree[21] = cunit + 0x40;
        }

        sio_complete();
        sio_send_frame(dfree, sizeof(dfree) - 1);

        goto exit;
    }

    if (fno == 0x14) /* CHVOL */
    {
        FILE *vf;
        ulong nl;
        char lpath[PCL_PATH + sizeof(DEVICE_LABEL) + 1];

        device[cunit].status.err = 1;

        if (ccom == 'R') {
            sio_ack(); /* ack the command */
            device[cunit].status.err = 176;
            ESP_LOGD(TAG, "bad exec");
            goto complete;
        }

        nl = strnlen((char *) device[cunit].parbuf.name, sizeof(device[cunit].parbuf.name));

        if (nl == 0) {
            ESP_LOGD(TAG, "invalid name");
            device[cunit].status.err = 156;
            goto complete;
        }

        snprintf(lpath, sizeof(lpath), "%s" HOST_SEPARATOR_STR DEVICE_LABEL, device[cunit].dirname);

        ESP_LOGD(TAG, "writing '%s'", lpath);

        vf = fopen(lpath, "wb");

        if (vf) {
            int x;
            uchar a;

            for (x = 0; x < 8; x++) {
                a = device[cunit].parbuf.name[x];
                if (!a || (a == 0x9b))
                    a = 0x20;
                (void) fwrite(&a, sizeof(uchar), 1, vf);
            }
            fclose(vf);
        } else {
            ESP_LOGD(TAG, "CHVOL: %s", strerror(errno));
            device[cunit].status.err = 255;
        }
        goto complete;
    }

    ESP_LOGD(TAG, "fno $%02X not implemented", fno);
    device[cunit].status.err = 146;

complete:
    sio_complete();

exit:
    old_ccom = ccom;
}

/*************************************************************************
 * The display: what the last command did, to which file, and where in it.
 *************************************************************************/

static void report_status(uchar cunit)
{
    static const char *const op[PCL_MAX_FNO + 1] = {
        "READ", "WRITE", "SEEK", "TELL", "LEN", "?", "NEXT", "CLOSE", "INIT", "OPEN", "DIR",
        "RENAME", "DELETE", "CHMOD", "MKDIR", "RMDIR", "CD", "GETCWD", "BOOT", "DFREE", "CHVOL"};
    uchar fno = s_rep_fno, h = s_rep_handle;

    if (fno > PCL_MAX_FNO || cunit == 0)
        return;

    int err = device[cunit].status.err;
    if (err < 128)
        err = 0;

    char file[96];
    uint32_t pos = STATUS_NO_POS, len = 0;
    const char *name = NULL; /* keep the file of the last report */

    if (h <= 15 && iodesc[h].fps.file != NULL && fno != 0x07) {
        /* an open handle: its path below the unit's folder */
        const char *path = iodesc[h].pathname;
        size_t root = strlen(device[cunit].dirname);
        if (strncmp(path, device[cunit].dirname, root) == 0)
            path += root;
        while (*path == HOST_SEPARATOR_CHAR)
            path++;
        name = path;
        if (!S_ISDIR(iodesc[h].fpstat.st_mode)) {
            pos = iodesc[h].fppos;
            len = iodesc[h].fpstat.st_size;
        }
    } else if (fno >= 0x09 && fno <= 0x10) {
        /* by name (or an open that failed): the SDX path and name as the Atari sent them */
        PARBUF *pb = &device[cunit].parbuf;
        size_t n = 0;
        for (size_t i = 0; i < sizeof(pb->path) && pb->path[i] && pb->path[i] != 0x9b && n + 1 < sizeof(file); i++)
            file[n++] = pb->path[i] >= 0x20 && pb->path[i] < 0x7f ? pb->path[i] : '?';
        file[n] = 0;
        char name83[13];
        uexpand(pb->name, name83);
        if (name83[0] && n && file[n - 1] != '>' && file[n - 1] != '\\' && file[n - 1] != ':')
            strlcat(file, ">", sizeof(file));
        strlcat(file, name83, sizeof(file));
        name = file;
    } else if (fno == 0x11) {
        name = (const char *) device[cunit].cwd;
    }

    status_report("PCL", cunit, op[fno], name, pos, len, err);
}

/*************************************************************************
 * check if a file name (without a suffix) is a reserved file name, for example:
 * fname = "com1.txt"
 * length = 4
 *************************************************************************/

static bool is_fname_reserved(const char *fname, int length)
{
    bool fname_reserved = false;
    const char *const *p = invalid_file_names;
    const char *s;

    if (length == -1) {
        const char *dot_ptr = strchr(fname, '.');
        length = (dot_ptr == NULL) ? (int) strlen(fname) : (int) (dot_ptr - fname);
    }

    while ((s = *p++)) {
        int reserved_str_len = strlen(s);
        if (length == reserved_str_len && strncasecmp(s, fname, reserved_str_len) == 0) {
            fname_reserved = true;
            break;
        }
    }
    return fname_reserved;
}

/*************************************************************************
 * check if a file name is an encoded reserved file name, for example:
 * fname = "!com1.txt"
 *************************************************************************/

static bool is_fname_encoded(const char *fname)
{
    bool fname_encoded = false;
    const char *const *p = invalid_file_names;
    const char *s;

    const char *dot_ptr = strchr(fname, '.');
    int length = (dot_ptr == NULL) ? (int) strlen(fname) : (int) (dot_ptr - fname);

    while ((s = *p++)) {
        int reserved_str_len = strlen(s);
        if (length == reserved_str_len + 1 &&
            RESERVED_NAME_PREFIX_CHAR == fname[0] &&
            strncasecmp(s, fname + 1, reserved_str_len) == 0) {
            fname_encoded = true;
            break;
        }
    }
    return fname_encoded;
}
