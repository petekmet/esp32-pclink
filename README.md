# esp32-pclink

An Atari 8-bit storage device on an ESP32-S3. A USB flash stick and a USB floppy
drive are served over SIO at standard speed (19200 baud) in two ways at once:

- **PCLINK (`$6F`)** for SpartaDOS X, as `PCL1:` and `PCL2:`.
- **pclink-ng (`$6E`)** for the [pclink-ng](https://github.com/petekmet/pclink-ng)
  `H:` handler, as `H1:` and `H2:`, with long file names and real folders and
  no DOS needed. The board can also boot the handler as `D1:` at power-on.

Units are handed out in the order the devices mount: the first is unit 1
(`PCL1:` / `H1:`), the next one unit 2.

The PCLINK protocol is ported from RespeQt's `pclink.cpp` (itself based on SIO2BSD
by KMK), so this firmware is GPL-2; see `LICENSE`. The pclink-ng part is a C port
of the pclink-ng Python server.

## Status

Tested on real hardware (December 2026: an Atari with BASIC and SpartaDOS X, the
ESP32-S3-N16R8 perfboard carrier):

| What | Result |
| --- | --- |
| SDX `PCL1:` on a USB stick, `PCL2:` on a USB floppy (TEAC UFI/CBI board) | works |
| Booting the `H:` handler from the board as `D1:` | works |
| `SAVE`/`LIST`/`ENTER` through `H1:` on the floppy | works |
| pclink-ng menu (`DOS`), loading games from the floppy | works |

The pclink-ng server answers byte for byte like the Python reference server
(checked on a 253-command session, and 918 XEX files through xexfix). Not ported:
DOS 2 disk images (ATR) as `H:` units, and the APE time device.

Known limits:

- High-speed SIO is not supported: `?` reports the standard-speed divisor.
- The S3's USB host has only 8 channels, so a hub with both the stick and the
  floppy behind it does not fit; one device at a time behind a hub works.
- The floppy needs external power. Through the S3's OTG port alone it browns out
  at spin-up, so use a powered hub.

## Hardware

ESP32-S3-N16R8 (16 MB flash, 8 MB PSRAM) on a perfboard carrier. The USB host port
(GPIO 19/20) takes the stick or floppy. The console is UART0 on the CH343 USB-C port.

| Signal | GPIO |
| --- | --- |
| SIO DATA IN (ESP TX, UART2, through an inverting NPN) | 7 |
| SIO DATA OUT (ESP RX, UART2) | 15 |
| SIO COMMAND | 6 |
| Atari power sense (SIO +5V through a divider) | 9 |
| OLED SSD1306 128x32 SDA / SCL | 1 / 2 |
| BOOT button: `D1:` boot on/off | 0 |

All pins are in `idf.py menuconfig`, under "PCLINK board". The older SD-card build
(`PCL_STORAGE_SD`) is still there for boards with an SD slot instead of USB host.

When the S3 is on the carrier with its power jack on, connect the console USB-C
with a cable that doesn't carry 5V.

## Booting the H: handler

`hng.boot` and `menu.xex` (from pclink-ng's `handler/`, `make`) live on a 1 MB FAT
partition in the S3's own flash (`atari` in `partitions.csv`). At power-on the
board answers as `D1:` and serves `hng.boot`, so the Atari boots straight into
BASIC with `H:` installed. `DOS` then opens the menu.

- **Updating the handler:** put a new `hng.boot` or `menu.xex` in the root of the
  USB stick. When the stick mounts, a changed file is copied into flash.
- **Turning `D1:` off:** for a real drive or SDX, press the BOOT button. The setting
  is kept in NVS, and the OLED's top line shows `PCL+NG D1:on`, `off`, or `no img`.

## Build and flash

ESP-IDF v6.1, for example in Docker:

```bash
docker run --rm -v $PWD:/work -w /work -u $(id -u):$(id -g) -e HOME=/tmp espressif/idf:v6.1.1 idf.py build
```

The first flash needs the whole image, because of the custom partition table. To
fill the handler partition as well, make a FAT image of a folder holding
`hng.boot` and `menu.xex`:

```bash
python $IDF_PATH/components/fatfs/wl_fatfsgen.py handler-files --partition_size 1048576 \
    --sector_size 4096 --long_name_support --output_file build/atari-partition.img
cd build && python -m esptool --chip esp32s3 -p /dev/ttyACM0 -b 460800 write-flash @flash_args \
    0x410000 atari-partition.img
```

After that, `write-flash 0x10000 esp32-pclink.bin` updates just the app.

## Layout

| Path | What it does |
| --- | --- |
| `main/main.c` | Starts SIO and storage, assigns units as devices mount, the OLED, the BOOT button |
| `main/Kconfig.projbuild` | Board pins and options ("PCLINK board") |
| `partitions.csv` | App, NVS and the `atari` FAT partition for the handler files |
| `components/sio` | SIO bus: command frames on the COMMAND edge, ACK/NAK/COMPLETE, data frames, several device ids |
| `components/usbdisk` | USB flash stick (Bulk-Only), mounted at `/usb` |
| `components/ufidisk` | USB floppy (UFI over CBI, TEAC 0644:0000), mounted at `/fd`, disk change by polling |
| `components/fatvol` | FAT directory listing, the read-only bit, free space |
| `components/pclink` | The PCLINK protocol (FREAD through CHVOL), device `$6F` |
| `components/ng` | pclink-ng, device `$6E`: paths and long names, XIO, xexfix for the menu's loader, and the `D1:` boot disk |
| `components/sdcard` | SD card over SPI (SD builds only) |
| `components/oled` | SSD1306 status display |

## Differences from RespeQt (PCLINK)

- Paths are normalised in code instead of with `chdir()`/`getcwd()`, which the ESP VFS
  lacks; `..` cannot climb above a volume's root.
- The SDX protect bit is the FAT read-only attribute. Hidden and archive are ignored.
- File names are upper case. Long names that aren't valid 8.3 names are hidden
  from SDX; use `H:` for those.
- In BASIC, use `"DPCL2:NAME.EXT"` (CIO only looks at the first letter); `PCLB:`
  works only at the SDX prompt.
