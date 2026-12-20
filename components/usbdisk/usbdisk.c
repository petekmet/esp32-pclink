#include "usbdisk.h"

#include <stdio.h>

#include "diskio_impl.h"
#include "esp_log.h"
#include "fatvol.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "usb/msc_host.h"
#include "usb/msc_host_vfs.h"
#include "usb/usb_host.h"

static const char *TAG = "usbdisk";

static usbdisk_cb_t s_cb;
static QueueHandle_t s_events;
static msc_host_device_handle_t s_dev;
static msc_host_vfs_handle_t s_vfs;

// Runs the USB host library: enumeration, hub and port events
static void usb_lib_task(void *arg)
{
    for (;;) {
        uint32_t flags = 0;
        usb_host_lib_handle_events(portMAX_DELAY, &flags);
        if (flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS)
            usb_host_device_free_all();
    }
}

// MSC driver callback: hand the event to usbdisk_task, which may block
static void msc_event_cb(const msc_host_event_t *event, void *arg)
{
    xQueueSend(s_events, event, 0);
}

static void mount(uint8_t address)
{
    if (s_dev) {
        ESP_LOGW(TAG, "second storage device at address %u ignored", address);
        return;
    }
    esp_err_t err = msc_host_install_device(address, &s_dev);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "install device %u: %s", address, esp_err_to_name(err));
        s_dev = NULL;
        return;
    }

    msc_host_device_info_t info;
    if (msc_host_get_device_info(s_dev, &info) == ESP_OK) {
        uint64_t mb = (uint64_t)info.sector_count * info.sector_size / (1024 * 1024);
        ESP_LOGI(TAG, "device %04X:%04X '%ls' '%ls', %lu sectors of %lu bytes (%llu MB)",
                 info.idVendor, info.idProduct, info.iManufacturer, info.iProduct,
                 (unsigned long)info.sector_count, (unsigned long)info.sector_size,
                 (unsigned long long)mb);
    }

    // msc_host_vfs_register takes the first free FatFs drive, the one this returns
    BYTE pdrv = 0xff;
    ff_diskio_get_drive(&pdrv);

    const esp_vfs_fat_mount_config_t cfg = {
        .format_if_mount_failed = false,
        // 16 PCLINK handles plus the volume label file
        .max_files = 18,
        .allocation_unit_size = 16 * 1024,
    };
    err = msc_host_vfs_register(s_dev, USBDISK_MOUNT_POINT, &cfg, &s_vfs);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mount failed: %s (is the stick FAT formatted?)", esp_err_to_name(err));
        msc_host_uninstall_device(s_dev);
        s_dev = NULL;
        s_vfs = NULL;
        return;
    }

    char drive[8];
    snprintf(drive, sizeof(drive), "%u:", pdrv);
    fatvol_set(USBDISK_MOUNT_POINT, drive);
    ESP_LOGI(TAG, "mounted at %s (FatFs drive %s)", USBDISK_MOUNT_POINT, drive);
    fatvol_benchmark(USBDISK_MOUNT_POINT);

    if (s_cb)
        s_cb(true, USBDISK_MOUNT_POINT);
}

static void unmount(msc_host_device_handle_t dev)
{
    if (dev != s_dev || s_dev == NULL)
        return;
    if (s_cb)
        s_cb(false, USBDISK_MOUNT_POINT);
    fatvol_clear(USBDISK_MOUNT_POINT);
    if (s_vfs)
        msc_host_vfs_unregister(s_vfs);
    msc_host_uninstall_device(s_dev);
    s_vfs = NULL;
    s_dev = NULL;
    ESP_LOGI(TAG, "unmounted");
}

static void usbdisk_task(void *arg)
{
    msc_host_event_t ev;
    for (;;) {
        if (xQueueReceive(s_events, &ev, portMAX_DELAY) != pdTRUE)
            continue;
        if (ev.event == MSC_DEVICE_CONNECTED) {
            ESP_LOGI(TAG, "storage device connected (address %u)", ev.device.address);
            mount(ev.device.address);
        } else if (ev.event == MSC_DEVICE_DISCONNECTED) {
            ESP_LOGI(TAG, "storage device disconnected");
            unmount(ev.device.handle);
        }
    }
}

esp_err_t usbdisk_init(usbdisk_cb_t cb)
{
    s_cb = cb;
    s_events = xQueueCreate(4, sizeof(msc_host_event_t));
    if (s_events == NULL)
        return ESP_ERR_NO_MEM;

    const usb_host_config_t host = {
        .skip_phy_setup = false,
        .intr_flags = ESP_INTR_FLAG_LEVEL1,
    };
    esp_err_t err = usb_host_install(&host);
    if (err != ESP_OK)
        return err;
    xTaskCreatePinnedToCore(usb_lib_task, "usb_lib", 4096, NULL, 6, NULL, 0);

    const msc_host_driver_config_t msc = {
        .create_backround_task = true,
        .task_priority = 5,
        .stack_size = 4096,
        .core_id = 0,
        .callback = msc_event_cb,
    };
    err = msc_host_install(&msc);
    if (err != ESP_OK)
        return err;

    xTaskCreatePinnedToCore(usbdisk_task, "usbdisk", 4096, NULL, 5, NULL, 0);
    ESP_LOGI(TAG, "USB host ready, waiting for a storage device");
    return ESP_OK;
}

bool usbdisk_is_mounted(void)
{
    return s_vfs != NULL;
}
