/*
 * PCLink-NG for the H: handler (github.com/petekmet/pclink-ng, docs/DESIGN.md):
 * SIO device $6E with long names and real folders on the same FAT volumes
 * that PCLINK ($6F) serves, and an optional D1: that boots the handler.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "sio.h"

#define NG_DEVICE 0x6E
#define NG_DISK1 0x31

// Where the handler boot image and the menu live: a FAT partition in the
// ESP32's own flash, mounted at NG_FLASH_MOUNT.
#define NG_FLASH_MOUNT "/flash"
#define NG_BOOT_FILE "hng.boot"
#define NG_MENU_FILE "menu.xex"

void ng_init(void);

// Units are numbered 1 to 15 (H1: to H15:; H: is H1:). Both lock themselves.
void ng_set_unit(int unit, const char *mount_point);
void ng_reset_unit(int unit);

// Like pclink_sync(): commits the H: channels written since their last sync
void ng_sync(void);

// The units that had a file written and closed through H: since the last call,
// as a bit mask (bit 1 = H1:), so the caller can look at what was saved there.
uint32_t ng_take_written_units(void);

// SIO handler for device $6E.
void ng_handle(const sio_cmd_t *cmd);

// Mounts the flash partition and loads the boot image and menu from it.
void ng_files_init(void);
// Copies hng.boot / menu.xex from the root of a newly mounted volume into
// flash when they differ, then reloads them.
void ng_files_update_from(const char *mount_point);
// Puts a new hng.boot or menu.xex into flash (from the web page) and reloads
// it. Returns NULL when done, else why not.
const char *ng_files_install(const char *name, const uint8_t *data, size_t len);
// The sizes of the loaded boot image (padded to sectors) and menu, 0 when none.
void ng_files_info(size_t *boot_len, size_t *menu_len);

// D1: boot of the handler. Answers only when the setting is on (kept in NVS,
// so a real drive or SDX can boot instead) and a boot image was loaded.
bool ng_boot_image_present(void);
bool ng_boot_enabled(void);
bool ng_boot_setting(void);
void ng_boot_set(bool on);
void ng_boot_handle(const sio_cmd_t *cmd);
