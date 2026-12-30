#include "ufidisk.h"

#include <stdio.h>
#include <string.h>

#include "diskio_impl.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "fatvol.h"
#include "ff.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "usb/usb_helpers.h"
#include "usb/usb_host.h"

static const char *TAG = "ufidisk";

#define POLL_MS 1500
// Every TEST UNIT READY on an empty drive makes the TEAC step its head to look
// for a disk, which ticks, so an empty drive is asked less often, and not at
// all while the Atari is off
#define POLL_EMPTY_MS 5000
static volatile bool s_quiet;
#define SECTOR 512
#define MAX_SECTORS 8 // per READ(10)/WRITE(10), one transfer buffer
#define RETRIES 3

#define CLASS_MSC 0x08
#define SUBCLASS_UFI 0x04
#define PROTO_CBI_INT 0x00 // CBI with command completion interrupt
#define PROTO_CBI 0x01     // CBI without it

// UFI commands (12-byte command blocks)
#define UFI_TEST_UNIT_READY 0x00
#define UFI_REQUEST_SENSE 0x03
#define UFI_INQUIRY 0x12
#define UFI_READ_CAPACITY 0x25
#define UFI_READ10 0x28
#define UFI_WRITE10 0x2A

typedef enum { DIR_NONE, DIR_IN, DIR_OUT } xfer_dir_t;

typedef enum { EV_NEW, EV_GONE, EV_CHECK } ev_type_t;
typedef struct {
    ev_type_t type;
    uint8_t addr;
    usb_device_handle_t dev;
} ev_t;

typedef struct {
    uint8_t key, asc, ascq;
} sense_t;

static ufidisk_cb_t s_cb;
static QueueHandle_t s_events;
static usb_host_client_handle_t s_client;
static SemaphoreHandle_t s_lock; // one CBI transaction at a time
static SemaphoreHandle_t s_done; // transfer completion

static struct {
    usb_device_handle_t dev;
    uint8_t ifnum;
    uint8_t ep_in, ep_out, ep_int;
    uint16_t mps_in;
    bool has_int;
    usb_transfer_t *ctrl, *bulk, *intr;
    volatile bool gone;
} s_drv;

static struct {
    bool mounted;
    BYTE pdrv;
    char drive[8];
    FATFS *fs;
    uint32_t sectors;
    // The drive said the disk was changed or taken out. It says so only once,
    // so from then on every sector access fails until the disk is mounted
    // afresh: FatFs still holds the old disk's FAT and directory, and must
    // not write them (say, when a file is closed) onto the new disk.
    volatile bool changed;
} s_disk;

/* ---------------------------------------------------------------- USB */

static void xfer_cb(usb_transfer_t *t)
{
    xSemaphoreGive(s_done);
}

static usb_transfer_status_t wait_xfer(usb_transfer_t *t)
{
    if (xSemaphoreTake(s_done, pdMS_TO_TICKS(t->timeout_ms)) != pdTRUE) {
        // Stop the endpoint so the transfer completes (as cancelled), then resume it
        uint8_t ep = t->bEndpointAddress;
        if (ep) {
            usb_host_endpoint_halt(t->device_handle, ep);
            usb_host_endpoint_flush(t->device_handle, ep);
            usb_host_endpoint_clear(t->device_handle, ep);
        }
        xSemaphoreTake(s_done, pdMS_TO_TICKS(1000));
        return USB_TRANSFER_STATUS_TIMED_OUT;
    }
    return t->status;
}

static esp_err_t control(const usb_setup_packet_t *setup, const uint8_t *out, size_t out_len)
{
    usb_transfer_t *t = s_drv.ctrl;
    memcpy(t->data_buffer, setup, sizeof(*setup));
    if (out_len)
        memcpy(t->data_buffer + sizeof(*setup), out, out_len);
    t->num_bytes = sizeof(*setup) + out_len;
    t->device_handle = s_drv.dev;
    t->bEndpointAddress = 0;
    t->callback = xfer_cb;
    t->timeout_ms = 3000;
    t->context = NULL;
    if (usb_host_transfer_submit_control(s_client, t) != ESP_OK)
        return ESP_FAIL;
    usb_transfer_status_t st = wait_xfer(t);
    if (st == USB_TRANSFER_STATUS_STALL)
        return ESP_ERR_NOT_SUPPORTED;
    return st == USB_TRANSFER_STATUS_COMPLETED ? ESP_OK : ESP_FAIL;
}

// After a STALL on a bulk pipe: reset the host side, then CLEAR_FEATURE(ENDPOINT_HALT)
static void clear_halt(uint8_t ep)
{
    usb_host_endpoint_halt(s_drv.dev, ep);
    usb_host_endpoint_flush(s_drv.dev, ep);
#ifdef USB_HOST_RESET_ENDPOINT_PID_SUPPORTED
    usb_host_endpoint_reset_data_toggle(s_drv.dev, ep);
#endif
    usb_host_endpoint_clear(s_drv.dev, ep);
    usb_setup_packet_t setup = {
        .bmRequestType = USB_BM_REQUEST_TYPE_DIR_OUT | USB_BM_REQUEST_TYPE_TYPE_STANDARD |
                         USB_BM_REQUEST_TYPE_RECIP_ENDPOINT,
        .bRequest = USB_B_REQUEST_CLEAR_FEATURE,
        .wValue = 0, // ENDPOINT_HALT
        .wIndex = ep,
        .wLength = 0,
    };
    control(&setup, NULL, 0);
}

static esp_err_t bulk(uint8_t ep, uint8_t *buf, size_t len, bool in, size_t *actual)
{
    usb_transfer_t *t = s_drv.bulk;
    size_t n = in ? usb_round_up_to_mps(len, s_drv.mps_in) : len;
    if (n > t->data_buffer_size)
        return ESP_ERR_INVALID_SIZE;
    if (!in)
        memcpy(t->data_buffer, buf, len);
    t->num_bytes = n;
    t->device_handle = s_drv.dev;
    t->bEndpointAddress = ep;
    t->callback = xfer_cb;
    t->timeout_ms = 10000; // first access waits for the motor and a seek
    t->context = NULL;
    if (usb_host_transfer_submit(t) != ESP_OK)
        return ESP_FAIL;
    usb_transfer_status_t st = wait_xfer(t);
    if (st == USB_TRANSFER_STATUS_STALL) {
        clear_halt(ep);
        return ESP_ERR_INVALID_STATE;
    }
    if (st != USB_TRANSFER_STATUS_COMPLETED)
        return ESP_FAIL;
    size_t got = t->actual_num_bytes;
    if (in)
        memcpy(buf, t->data_buffer, got < len ? got : len);
    if (actual)
        *actual = got;
    return ESP_OK;
}

// UFI status from the interrupt pipe: ASC, ASCQ (0, 0 = passed)
static esp_err_t read_status(uint8_t *asc, uint8_t *ascq)
{
    usb_transfer_t *t = s_drv.intr;
    t->num_bytes = 2;
    t->device_handle = s_drv.dev;
    t->bEndpointAddress = s_drv.ep_int;
    t->callback = xfer_cb;
    t->timeout_ms = 10000; // the drive reports only after spin-up and seeks
    t->context = NULL;
    if (usb_host_transfer_submit(t) != ESP_OK)
        return ESP_FAIL;
    usb_transfer_status_t st = wait_xfer(t);
    if (st == USB_TRANSFER_STATUS_STALL) {
        clear_halt(s_drv.ep_int);
        return ESP_FAIL;
    }
    if (st != USB_TRANSFER_STATUS_COMPLETED || t->actual_num_bytes < 2) {
        ESP_LOGW(TAG, "status pipe: transfer status %d, %d bytes", st, t->actual_num_bytes);
        return ESP_FAIL;
    }
    *asc = t->data_buffer[0];
    *ascq = t->data_buffer[1];
    return ESP_OK;
}

/*
 * One CBI transaction. ESP_OK = command passed; ESP_ERR_INVALID_RESPONSE =
 * the drive reported a failure (ask REQUEST SENSE why); anything else = the
 * USB side failed.
 */
static esp_err_t cbi(const uint8_t cdb[12], xfer_dir_t dir, uint8_t *buf, size_t len)
{
    if (s_drv.gone || s_drv.dev == NULL)
        return ESP_ERR_INVALID_STATE;

    // ADSC: the command block as a class request to the interface
    usb_setup_packet_t setup = {
        .bmRequestType = USB_BM_REQUEST_TYPE_DIR_OUT | USB_BM_REQUEST_TYPE_TYPE_CLASS |
                         USB_BM_REQUEST_TYPE_RECIP_INTERFACE,
        .bRequest = 0x00,
        .wValue = 0,
        .wIndex = s_drv.ifnum,
        .wLength = 12,
    };
    esp_err_t err = control(&setup, cdb, 12);
    if (err == ESP_ERR_NOT_SUPPORTED)
        return ESP_ERR_INVALID_RESPONSE; // command block refused
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "command %02X: ADSC failed", cdb[0]);
        return err;
    }

    bool data_failed = false;
    if (dir != DIR_NONE && len) {
        err = bulk(dir == DIR_IN ? s_drv.ep_in : s_drv.ep_out, buf, len, dir == DIR_IN, NULL);
        if (err == ESP_ERR_INVALID_STATE) {
            data_failed = true; // stalled: the status tells why
        } else if (err != ESP_OK) {
            ESP_LOGW(TAG, "command %02X: data phase failed", cdb[0]);
            return err;
        }
    }

    if (!s_drv.has_int)
        return data_failed ? ESP_ERR_INVALID_RESPONSE : ESP_OK;

    uint8_t asc = 0, ascq = 0;
    err = read_status(&asc, &ascq);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "command %02X: no status", cdb[0]);
        return err;
    }
    // UFI 3.2: the interrupt data of INQUIRY and REQUEST SENSE means nothing
    if (cdb[0] == UFI_INQUIRY || cdb[0] == UFI_REQUEST_SENSE)
        return data_failed ? ESP_ERR_INVALID_RESPONSE : ESP_OK;
    return (asc || ascq || data_failed) ? ESP_ERR_INVALID_RESPONSE : ESP_OK;
}

static esp_err_t request_sense(sense_t *s)
{
    uint8_t cdb[12] = {UFI_REQUEST_SENSE, 0, 0, 0, 18};
    uint8_t data[18] = {0};
    esp_err_t err = cbi(cdb, DIR_IN, data, sizeof(data));
    if (err != ESP_OK)
        return err;
    s->key = data[2] & 0x0f;
    s->asc = data[12];
    s->ascq = data[13];
    return ESP_OK;
}

// CBI 2.2: Command Block Reset, then clear the halts so the pipes are in sync again
static void cbi_reset(void)
{
    if (s_drv.gone || s_drv.dev == NULL)
        return;
    ESP_LOGW(TAG, "resetting the drive's command interface");
    uint8_t block[12];
    memset(block, 0xff, sizeof(block));
    block[0] = 0x1d;
    block[1] = 0x04;
    usb_setup_packet_t setup = {
        .bmRequestType = USB_BM_REQUEST_TYPE_DIR_OUT | USB_BM_REQUEST_TYPE_TYPE_CLASS |
                         USB_BM_REQUEST_TYPE_RECIP_INTERFACE,
        .bRequest = 0x00,
        .wValue = 0,
        .wIndex = s_drv.ifnum,
        .wLength = 12,
    };
    control(&setup, block, sizeof(block));
    vTaskDelay(pdMS_TO_TICKS(50));
    clear_halt(s_drv.ep_in);
    clear_halt(s_drv.ep_out);
    if (s_drv.ep_int)
        clear_halt(s_drv.ep_int);
}

// A command, and on failure its sense data (key 0xff when even that failed)
static esp_err_t command(const uint8_t cdb[12], xfer_dir_t dir, uint8_t *buf, size_t len, sense_t *s)
{
    esp_err_t err = cbi(cdb, dir, buf, len);
    if (err == ESP_FAIL)
        cbi_reset();
    if (err == ESP_ERR_INVALID_RESPONSE && s) {
        if (request_sense(s) != ESP_OK)
            s->key = 0xff;
    }
    return err;
}

static void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = v >> 24;
    p[1] = v >> 16;
    p[2] = v >> 8;
    p[3] = v;
}

// Remembers a disk change seen on a sector access and has the floppy task drop the mount now
static void note_change(const sense_t *s)
{
    if ((s->key == 0x06 && s->asc == 0x28) || (s->key == 0x02 && s->asc == 0x3A)) {
        if (!s_disk.changed)
            ESP_LOGW(TAG, "disk %s during file access", s->key == 0x06 ? "changed" : "removed");
        s_disk.changed = true;
        ev_t ev = {.type = EV_CHECK};
        xQueueSend(s_events, &ev, 0);
    }
}

static esp_err_t rw_sectors(bool write, uint8_t *buf, uint32_t lba, uint32_t count)
{
    while (count) {
        if (s_disk.changed)
            return ESP_ERR_INVALID_STATE;
        uint32_t n = count > MAX_SECTORS ? MAX_SECTORS : count;
        uint8_t cdb[12] = {write ? UFI_WRITE10 : UFI_READ10};
        put_be32(cdb + 2, lba);
        cdb[7] = n >> 8;
        cdb[8] = n;

        esp_err_t err = ESP_FAIL;
        for (int attempt = 0; attempt < RETRIES; attempt++) {
            sense_t s = {0};
            xSemaphoreTake(s_lock, portMAX_DELAY);
            err = command(cdb, write ? DIR_OUT : DIR_IN, buf, n * SECTOR, &s);
            xSemaphoreGive(s_lock);
            if (err == ESP_OK)
                break;
            ESP_LOGW(TAG, "%s sector %lu+%lu failed (%s, sense %02X/%02X/%02X)",
                     write ? "write" : "read", (unsigned long)lba, (unsigned long)n,
                     esp_err_to_name(err), s.key, s.asc, s.ascq);
            note_change(&s);
            if (err != ESP_ERR_INVALID_RESPONSE || s.key == 0x02 || s.key == 0x06 || s.key == 0x07)
                break; // gone, no disk, disk changed or write protected: no point retrying
        }
        if (err != ESP_OK)
            return err;
        buf += n * SECTOR;
        lba += n;
        count -= n;
    }
    return ESP_OK;
}

/* ---------------------------------------------------------------- FatFs */

static DSTATUS fd_init(BYTE pdrv)
{
    return 0;
}

static DSTATUS fd_status(BYTE pdrv)
{
    return s_drv.gone || s_disk.changed ? STA_NOINIT : 0;
}

static DRESULT fd_read(BYTE pdrv, BYTE *buff, LBA_t sector, UINT count)
{
    return rw_sectors(false, buff, sector, count) == ESP_OK ? RES_OK : RES_ERROR;
}

static DRESULT fd_write(BYTE pdrv, const BYTE *buff, LBA_t sector, UINT count)
{
    return rw_sectors(true, (uint8_t *)buff, sector, count) == ESP_OK ? RES_OK : RES_ERROR;
}

static DRESULT fd_ioctl(BYTE pdrv, BYTE cmd, void *buff)
{
    switch (cmd) {
    case CTRL_SYNC:
        return RES_OK;
    case GET_SECTOR_COUNT:
        *(LBA_t *)buff = s_disk.sectors;
        return RES_OK;
    case GET_SECTOR_SIZE:
        *(WORD *)buff = SECTOR;
        return RES_OK;
    case GET_BLOCK_SIZE:
        *(DWORD *)buff = 1;
        return RES_OK;
    }
    return RES_PARERR;
}

static const ff_diskio_impl_t s_diskio = {
    .init = fd_init,
    .status = fd_status,
    .read = fd_read,
    .write = fd_write,
    .ioctl = fd_ioctl,
};

static void unmount(void)
{
    if (!s_disk.mounted)
        return;
    if (s_cb)
        s_cb(false, UFIDISK_MOUNT_POINT);
    fatvol_clear(UFIDISK_MOUNT_POINT);
    f_mount(NULL, s_disk.drive, 0);
    esp_vfs_fat_unregister_path(UFIDISK_MOUNT_POINT);
    ff_diskio_unregister(s_disk.pdrv);
    s_disk.mounted = false;
    ESP_LOGI(TAG, "floppy unmounted");
}

static void mount(void)
{
    s_disk.changed = false;
    uint8_t cdb[12] = {UFI_READ_CAPACITY};
    uint8_t cap[8];
    sense_t s = {0};
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = command(cdb, DIR_IN, cap, sizeof(cap), &s);
    xSemaphoreGive(s_lock);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "READ CAPACITY failed (%s, sense %02X/%02X/%02X)", esp_err_to_name(err), s.key, s.asc,
                 s.ascq);
        return;
    }
    uint32_t last = (uint32_t)cap[0] << 24 | cap[1] << 16 | cap[2] << 8 | cap[3];
    uint32_t bsize = (uint32_t)cap[4] << 24 | cap[5] << 16 | cap[6] << 8 | cap[7];
    if (bsize != SECTOR) {
        ESP_LOGW(TAG, "unsupported sector size %lu", (unsigned long)bsize);
        return;
    }
    s_disk.sectors = last + 1;
    ESP_LOGI(TAG, "disk in drive: %lu sectors (%lu KB)", (unsigned long)s_disk.sectors,
             (unsigned long)(s_disk.sectors / 2));

    if (ff_diskio_get_drive(&s_disk.pdrv) != ESP_OK) {
        ESP_LOGE(TAG, "no free FatFs drive");
        return;
    }
    ff_diskio_register(s_disk.pdrv, &s_diskio);
    snprintf(s_disk.drive, sizeof(s_disk.drive), "%u:", s_disk.pdrv);

    esp_vfs_fat_conf_t conf = {
        .base_path = UFIDISK_MOUNT_POINT,
        .fat_drive = s_disk.drive,
        .max_files = 18,
    };
    err = esp_vfs_fat_register_cfg(&conf, &s_disk.fs);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "VFS register failed: %s", esp_err_to_name(err));
        ff_diskio_unregister(s_disk.pdrv);
        return;
    }
    FRESULT fr = f_mount(s_disk.fs, s_disk.drive, 1);
    if (fr != FR_OK) {
        ESP_LOGW(TAG, "no FAT file system on the disk (FatFs error %d)", fr);
        esp_vfs_fat_unregister_path(UFIDISK_MOUNT_POINT);
        ff_diskio_unregister(s_disk.pdrv);
        return;
    }

    s_disk.mounted = true;
    fatvol_set(UFIDISK_MOUNT_POINT, s_disk.drive);
    ESP_LOGI(TAG, "floppy mounted at %s (FatFs drive %s)", UFIDISK_MOUNT_POINT, s_disk.drive);
    fatvol_benchmark(UFIDISK_MOUNT_POINT);
    if (s_cb)
        s_cb(true, UFIDISK_MOUNT_POINT);
}

/* ---------------------------------------------------------------- device */

static void release_device(void)
{
    if (s_drv.dev == NULL)
        return;
    usb_host_interface_release(s_client, s_drv.dev, s_drv.ifnum);
    usb_host_device_close(s_client, s_drv.dev);
    s_drv.dev = NULL;
}

// Opens the device and claims its UFI/CBI interface; false when it is something else
static bool attach(uint8_t addr)
{
    usb_device_handle_t dev;
    if (usb_host_device_open(s_client, addr, &dev) != ESP_OK)
        return false;

    const usb_config_desc_t *cfg;
    if (usb_host_get_active_config_descriptor(dev, &cfg) != ESP_OK) {
        usb_host_device_close(s_client, dev);
        return false;
    }

    int offset = 0;
    const usb_intf_desc_t *intf = NULL;
    const usb_standard_desc_t *d = (const usb_standard_desc_t *)cfg;
    while ((d = usb_parse_next_descriptor_of_type(d, cfg->wTotalLength, USB_B_DESCRIPTOR_TYPE_INTERFACE,
                                                  &offset)) != NULL) {
        const usb_intf_desc_t *i = (const usb_intf_desc_t *)d;
        if (i->bInterfaceClass == CLASS_MSC && i->bInterfaceSubClass == SUBCLASS_UFI &&
            (i->bInterfaceProtocol == PROTO_CBI_INT || i->bInterfaceProtocol == PROTO_CBI) &&
            i->bAlternateSetting == 0) {
            intf = i;
            break;
        }
    }
    if (intf == NULL) {
        usb_host_device_close(s_client, dev);
        return false; // not a floppy; usb_host_msc handles flash sticks
    }

    s_drv.dev = dev;
    s_drv.ifnum = intf->bInterfaceNumber;
    s_drv.has_int = false;
    s_drv.ep_in = s_drv.ep_out = s_drv.ep_int = 0;
    s_drv.mps_in = 64;
    for (int n = 0; n < intf->bNumEndpoints; n++) {
        int eoff = offset;
        const usb_ep_desc_t *ep = usb_parse_endpoint_descriptor_by_index(intf, n, cfg->wTotalLength, &eoff);
        if (ep == NULL)
            break;
        uint8_t type = ep->bmAttributes & USB_BM_ATTRIBUTES_XFERTYPE_MASK;
        bool in = ep->bEndpointAddress & USB_B_ENDPOINT_ADDRESS_EP_DIR_MASK;
        if (type == USB_BM_ATTRIBUTES_XFER_BULK && in) {
            s_drv.ep_in = ep->bEndpointAddress;
            s_drv.mps_in = USB_EP_DESC_GET_MPS(ep);
        } else if (type == USB_BM_ATTRIBUTES_XFER_BULK) {
            s_drv.ep_out = ep->bEndpointAddress;
        } else if (type == USB_BM_ATTRIBUTES_XFER_INT && in) {
            s_drv.ep_int = ep->bEndpointAddress;
            s_drv.has_int = intf->bInterfaceProtocol == PROTO_CBI_INT;
        }
    }
    if (!s_drv.ep_in || !s_drv.ep_out) {
        ESP_LOGE(TAG, "floppy interface without bulk endpoints");
        usb_host_device_close(s_client, dev);
        s_drv.dev = NULL;
        return false;
    }
    if (usb_host_interface_claim(s_client, dev, s_drv.ifnum, 0) != ESP_OK) {
        ESP_LOGE(TAG, "cannot claim interface %u", s_drv.ifnum);
        usb_host_device_close(s_client, dev);
        s_drv.dev = NULL;
        return false;
    }
    s_drv.gone = false;

    const usb_device_desc_t *dd;
    usb_host_get_device_descriptor(dev, &dd);
    ESP_LOGI(TAG, "USB floppy %04X:%04X, interface %u: bulk in %02X out %02X, interrupt %02X%s",
             dd->idVendor, dd->idProduct, s_drv.ifnum, s_drv.ep_in, s_drv.ep_out, s_drv.ep_int,
             s_drv.has_int ? "" : " (unused)");

    uint8_t cdb[12] = {UFI_INQUIRY, 0, 0, 0, 36};
    uint8_t inq[36] = {0};
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = command(cdb, DIR_IN, inq, sizeof(inq), NULL);
    xSemaphoreGive(s_lock);
    if (err == ESP_OK)
        ESP_LOGI(TAG, "INQUIRY: '%.8s' '%.16s' '%.4s'", inq + 8, inq + 16, inq + 32);
    else
        ESP_LOGW(TAG, "INQUIRY failed: %s", esp_err_to_name(err));
    return true;
}

// Checks the drive: mounts a newly inserted disk, drops one that was taken out
static void poll_drive(void)
{
    if (s_disk.changed && s_disk.mounted) {
        ESP_LOGI(TAG, "dropping the old disk's mount");
        unmount();
    }
    uint8_t cdb[12] = {UFI_TEST_UNIT_READY};
    sense_t s = {0};
    xSemaphoreTake(s_lock, portMAX_DELAY);
    esp_err_t err = command(cdb, DIR_NONE, NULL, 0, &s);
    xSemaphoreGive(s_lock);

    if (err == ESP_OK) {
        if (!s_disk.mounted)
            mount();
        return;
    }
    if (err != ESP_ERR_INVALID_RESPONSE) {
        ESP_LOGW(TAG, "TEST UNIT READY: %s", esp_err_to_name(err));
        return;
    }
    if (s.key == 0x06 && s.asc == 0x28) {
        // Medium may have changed: the next poll mounts whatever is in there now.
        // Latch it first, so files closed by the unmount can't write to the new disk.
        ESP_LOGI(TAG, "disk changed");
        s_disk.changed = true;
        unmount();
    } else if (s.key == 0x02 && s.asc == 0x3A) {
        if (s_disk.mounted)
            ESP_LOGI(TAG, "disk removed");
        s_disk.changed = true;
        unmount();
    } else if (s.key != 0x02 || s.asc != 0x04) { // 02/04/xx = becoming ready
        ESP_LOGW(TAG, "TEST UNIT READY: sense %02X/%02X/%02X", s.key, s.asc, s.ascq);
    }
}

static void client_event_cb(const usb_host_client_event_msg_t *msg, void *arg)
{
    ev_t ev = {0};
    if (msg->event == USB_HOST_CLIENT_EVENT_NEW_DEV) {
        ev.type = EV_NEW;
        ev.addr = msg->new_dev.address;
    } else if (msg->event == USB_HOST_CLIENT_EVENT_DEV_GONE) {
        ev.type = EV_GONE;
        ev.dev = msg->dev_gone.dev_hdl;
        if (ev.dev == s_drv.dev)
            s_drv.gone = true; // fail pending commands fast
    } else {
        return;
    }
    xQueueSend(s_events, &ev, 0);
}

// Pumps this client's USB events; transfer callbacks run here too
static void client_task(void *arg)
{
    for (;;)
        usb_host_client_handle_events(s_client, portMAX_DELAY);
}

static void floppy_task(void *arg)
{
    for (;;) {
        ev_t ev;
        TickType_t wait = s_drv.dev ? pdMS_TO_TICKS(s_disk.mounted ? POLL_MS : POLL_EMPTY_MS) : portMAX_DELAY;
        if (xQueueReceive(s_events, &ev, wait) == pdTRUE) {
            if (ev.type == EV_NEW && s_drv.dev == NULL) {
                attach(ev.addr);
            } else if (ev.type == EV_GONE && ev.dev == s_drv.dev && s_drv.dev) {
                ESP_LOGI(TAG, "USB floppy unplugged");
                unmount();
                release_device();
            } else if (ev.type == EV_CHECK && s_drv.dev && !s_drv.gone) {
                poll_drive();
            }
            continue;
        }
        if (s_drv.dev && !s_drv.gone && (s_disk.mounted || !s_quiet))
            poll_drive();
    }
}

esp_err_t ufidisk_init(ufidisk_cb_t cb)
{
    s_cb = cb;
    s_events = xQueueCreate(4, sizeof(ev_t));
    s_lock = xSemaphoreCreateMutex();
    s_done = xSemaphoreCreateBinary();
    if (!s_events || !s_lock || !s_done)
        return ESP_ERR_NO_MEM;

    esp_err_t err = usb_host_transfer_alloc(64, 0, &s_drv.ctrl);
    if (err == ESP_OK)
        err = usb_host_transfer_alloc(MAX_SECTORS * SECTOR, 0, &s_drv.bulk);
    if (err == ESP_OK)
        err = usb_host_transfer_alloc(64, 0, &s_drv.intr);
    if (err != ESP_OK)
        return err;

    const usb_host_client_config_t client = {
        .is_synchronous = false,
        .max_num_event_msg = 5,
        .async = {
            .client_event_callback = client_event_cb,
            .callback_arg = NULL,
        },
    };
    err = usb_host_client_register(&client, &s_client);
    if (err != ESP_OK)
        return err;

    xTaskCreatePinnedToCore(client_task, "ufi_usb", 4096, NULL, 6, NULL, 0);
    xTaskCreatePinnedToCore(floppy_task, "ufi", 4096, NULL, 5, NULL, 0);
    ESP_LOGI(TAG, "waiting for a USB floppy drive");
    return ESP_OK;
}

void ufidisk_set_quiet(bool quiet)
{
    s_quiet = quiet;
}

bool ufidisk_is_mounted(void)
{
    return s_disk.mounted;
}
