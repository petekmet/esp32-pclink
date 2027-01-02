# esp32-pclink

An Atari 8-bit storage device on an ESP32-S3. A USB flash stick and a USB floppy
drive are served over SIO at standard speed (19200 baud) in two ways at once:

- **PCLINK (`$6F`)** for SpartaDOS X, as `PCL1:` and `PCL2:`.
- **pclink-ng (`$6E`)** for the [pclink-ng](https://github.com/petekmet/pclink-ng)
  `H:` handler, as `H1:` and `H2:`, with long file names and real folders and
  no DOS needed. The board can also boot the handler as `D1:` at power-on.
- **WiFi and a clock:** it keeps the time from the internet for file dates, the
  OLED and an APE-style clock (`$45`), and answers FujiNet's WiFi setup commands
  (`$70`). See [WiFi, clock and FujiNet](#wifi-clock-and-fujinet).
- **A web page on the home network:** upload, download, rename and delete files
  on the floppy and the stick from a browser, and update the firmware and the
  handler files, so the board can stay closed in its case. See
  [Web page and updates](#web-page-and-updates).

![The ESP32-S3 carrier with a Sony USB floppy drive and the 128x64 OLED](docs/board.jpg)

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
DOS 2 disk images (ATR) as `H:` units.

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
| SIO PROCEED (pin 9, through an inverting NPN on the routed carrier; unused on the perfboard) | 16 |
| Atari power sense (SIO +5V through a divider) | 9 |
| OLED SSD1306 128x64 SDA / SCL (3.3V) | 1 / 2 |
| BOOT button: `D1:` boot on/off | 0 |

All pins are in `idf.py menuconfig`, under "PCLINK board". The older SD-card build
(`PCL_STORAGE_SD`) is still there for boards with an SD slot instead of USB host.

When the S3 is on the carrier with its power jack on, connect the console USB-C
with a cable that doesn't carry 5V.

## Booting the H: handler

`hng.boot` and `menu.xex` live on a 1 MB FAT partition in the S3's own flash
(`atari` in `partitions.csv`). They come from a pinned
[pclink-ng release](https://github.com/petekmet/pclink-ng/releases): the build
downloads them (see below) and `idf.py flash` writes the partition with the app. At power-on the
board answers as `D1:` and serves `hng.boot`, so the Atari boots straight into
BASIC with `H:` installed. `DOS` then opens the menu.

- **Updating the handler:** put a new `hng.boot` or `menu.xex` in the root of the
  USB stick. When the stick mounts, a changed file is copied into flash.
- **Turning `D1:` off:** for a real drive or SDX, press the BOOT button. The setting
  is kept in NVS, and the OLED's top line shows `PCL+NG D1:on`, `off`, or `no img`.

## Status display

A standard SSD1306 128x64 I2C OLED (address 0x3C or 0x3D) shows 16 x 8 characters
in an Atari-style 8x8 font:

![OLED during a read from H2: and after a failed PCLINK open](docs/oled-preview.png)

| Line | Shows |
| --- | --- |
| 0 | Title, inverse: whether `D1:` boots the H: handler (`on`, `off`, `no img`) |
| 1 | What unit 1 and 2 serve (`PCL1:`/`H1:`, `PCL2:`/`H2:`): `stick`, `floppy`, `sd` or `-`; with WiFi, the web page's IP address for 2 s in every 8 |
| 2 | Atari power, and the time once WiFi has set it (before that `wifi..` or `time..` while it connects, or the count of SIO commands seen without WiFi). While it can't join: `pass?` (the handshake failed: most often a wrong password in `WIFI.TXT`, sometimes a weak signal), `no net` (no network of that name on 2.4 GHz) or `wifi!`; `nowifi` when WiFi was held back after two resets |
| 3 | The unit of the last operation (`PCL1`, `H2`, `D1`), the operation, and `OK`, `EOF` or the error (`E170`) |
| 4-5 | The file or folder it was about: the folder above the name when it doesn't fit one line |
| 6-7 | Position and length in the open file, and the same as a bar |

`$6F` (PCLINK) reports `READ`, `WRITE`, `SEEK`, `OPEN`, `DIR`, `CLOSE`, `RENAME`,
`DELETE`, `MKDIR`, `CD` and the rest; `$6E` (pclink-ng) reports its commands and XIO
calls by name, and the `D1:` boot shows `BOOT` with the bytes of `hng.boot` sent.
The display is redrawn five times a second from another core, so it never holds up SIO.

The font is drawn in `tools/atari_font.py`, which writes
`components/oled/font_atari8x8.h`. To use another character set instead, for
example a dump of your own Atari's ROM font, give it a 1024-byte `.fnt` file:
`tools/atari_font.py --fnt atari.fnt`.

## WiFi, clock and FujiNet

WiFi is optional: until a network is set it stays off, and everything else works
as before. Once set, the board stays connected, reconnects on its own, and sets
its clock from NTP (once an hour). The ESP32-S3 joins 2.4 GHz networks only.

**Setting it up:** put a `WIFI.TXT` in the root of the USB stick or a floppy:

```
SSID=My network
PASSWORD=my secret
TZ=Europe/Prague
```

The board reads it when the disk mounts, and again after a file is saved through
`H:` on that disk, so it can also be written from BASIC:

```basic
10 OPEN #1,8,0,"H:WIFI.TXT"
20 PRINT #1;"SSID=My network"
30 PRINT #1;"PASSWORD=my secret"
40 PRINT #1;"TZ=Europe/Prague"
50 CLOSE #1
```

The settings are kept in NVS, so the file can be deleted afterwards. Lines end in
LF, CR LF or the Atari's EOL; keys are not case sensitive, `#` starts a comment, and
quotes keep spaces at the ends of a value. The keys:

| Key | Value |
| --- | --- |
| `SSID` | The network name. A file with `SSID` but no `PASSWORD` sets an open network. |
| `PASSWORD` | The WPA2/WPA3 passphrase. |
| `TZ` | A zone name such as `Europe/Prague`, `Europe/London`, `America/New_York`, `UTC` (the list is in `components/netwifi/wificonf.c`), or a POSIX TZ string such as `CET-1CEST,M3.5.0,M10.5.0/3`. Default `UTC`. |
| `NTP` | The time server, default `pool.ntp.org`. |
| `WIFI` | `off` turns WiFi off and keeps the settings; `on` turns it back on. |

The log shows what was read, without the password. The password is stored
unencrypted in the board's flash.

**What uses it:**

- **File dates:** files saved through `H:` get the real date and time, and so do
  files saved through `PCL:` unless SDX sends a date of its own.
- **The OLED** shows the time on line 2.
- **The clock device `$45`:** APETIME (`$93`, and `$9A`) returns the local date and
  time, for SDX's `APETIME`, the BW-DOS and MyDOS APE clock drivers, and pclink-ng's
  `CLOCK.LST`. It answers only once the time is set, so a PC server on the same bus
  still can before that.
- **FujiNet's `$70` commands** for the network: scan (`$FD`), scan result (`$FC`),
  set SSID (`$FB`), get SSID (`$FE`), WiFi status (`$FA`), WiFi enabled (`$EA`),
  adapter config (`$E8`, and the extended `$C4`) and `?`. So FujiNet programs can
  join a network and show its address. A network set this way is stored too. Get
  SSID returns the name only, never the password. Everything else of FujiNet
  (disk slots, TNFS hosts, `N:`) is not there yet and gets a NAK.

These were written from the protocol as FujiNet's firmware answers it
(github.com/FujiNetWIFI/fujinet-firmware); no code is taken from it. WiFi, lwIP and
the UART interrupt are kept on separate cores: WiFi on core 0, SIO and its UART
on core 1.

## Web page and updates

Once WiFi has connected, the board serves a page at **http://esp32-pclink.local/**
(mDNS; or its IP address, which the OLED shows on line 1 for 2 s in every 8, and
the serial log prints). It has no password, so use it on a home network only. The page is drawn in the
same Atari-style 8x8 font as the OLED, as a 2.5 KB web font made by
`tools/web_font.py`.

**Files:** one tab for each disk (the stick and the floppy in the drive). Open
folders, download a file by clicking it, upload files with the button or by
dropping them on the page, make folders, rename and delete. Uploads go to a
`<name>.part` file first and replace the old file only when complete, so a broken
upload leaves the old one as it was. A `WIFI.TXT` uploaded to the root of a disk
is read as if it had been saved through `H:`.

The Atari can keep using the same disk meanwhile: the page reads and writes in
4 KB pieces under the same lock as the SIO handlers, so commands from the Atari
get in between (both go slower while the floppy is busy). FatFs' file lock
(`CONFIG_FATFS_FS_LOCK`) makes a delete, rename or overwrite of a file that the
Atari has open fail with "the Atari has it open" instead of breaking it. If the
disk is taken out during a transfer, the transfer stops and the page says so.

**Firmware:** *Install firmware* takes `esp32-pclink.bin` from a release (or
`build/esp32-pclink.bin`). It is checked (an esp32-pclink image for the ESP32-S3,
hash intact), written to the app slot not running, and the board restarts into
it. The new firmware is on trial: it is kept once it has been up for 30 s with
WiFi connected and the page served. If it resets before that (a crash, the
watchdog) the bootloader starts the old one again, and if it runs but can't get
on the network within 5 minutes it rolls itself back. *Go back to ...* restarts
into the firmware in the other slot. The Atari should not be used during the
upload: writing the flash pauses both cores for moments, which can break an SIO
transfer.

**hng.boot and menu.xex:** *Install hng.boot / menu.xex* takes the files from a
pclink-ng release and puts them in the `atari` flash partition; the Atari uses
them at its next boot. A stick with these files in its root still updates them
too, as before.

**Moving to this version** needs one flash over USB, because the partition table
changes to two app slots (`ota_0`, `ota_1`) and the bootloader gets rollback:
`idf.py -p /dev/ttyACM0 flash` (or the release files at the offsets in
`flash-offsets.txt`, including `ota_data_initial.bin`). NVS stays where it was, so
the WiFi settings and the `D1:` boot setting are kept. After that, every update
can go through the page.

## Build and flash

ESP-IDF v6.1, for example in Docker:

```bash
docker run --rm -v $PWD:/work -w /work -u $(id -u):$(id -g) -e HOME=/tmp espressif/idf:v6.1.1 idf.py build
```

The build downloads `hng.boot` and `menu.xex` from the pclink-ng release named in
`cmake/pclink_ng.cmake`, checks their SHA-256 and keeps them in
`.cache/pclink-ng/<version>/`, so later builds work offline. It packs them into
`build/atari.bin`, and `idf.py flash` writes it to the `atari` partition together
with the app:

```bash
idf.py -p /dev/ttyACM0 flash
```

To try a handler you built yourself, point the build at its folder:
`idf.py -DPCLINK_NG_DIR=../pclink-ng/handler/build build`
(`-DPCLINK_NG_DIR=` goes back to the release). To move to a new pclink-ng
release, change the version and the hashes (from the release's `SHA256SUMS`) in
`cmake/pclink_ng.cmake`.

Once this firmware is on the board, updates go through the web page (see
above). Over USB, `idf.py flash` still works at any time; it starts from `ota_0`
again.

GitHub Actions builds every push and pull request; a `v*` tag publishes the
flash files (with `flash-offsets.txt`) as a release.

## Layout

| Path | What it does |
| --- | --- |
| `cmake/pclink_ng.cmake` | Pins the pclink-ng release whose `hng.boot` and `menu.xex` go into flash |
| `main/main.c` | Starts SIO and storage, assigns units as devices mount, the OLED, the BOOT button |
| `main/Kconfig.projbuild` | Board pins and options ("PCLINK board") |
| `partitions.csv` | Two app slots for updates, NVS and the `atari` FAT partition for the handler files |
| `components/sio` | SIO bus: command frames on the COMMAND edge, ACK/NAK/COMPLETE, data frames, several device ids |
| `components/usbdisk` | USB flash stick (Bulk-Only), mounted at `/usb` |
| `components/ufidisk` | USB floppy (UFI over CBI, TEAC 0644:0000), mounted at `/fd`, disk change by polling |
| `components/fatvol` | FAT directory listing, the read-only bit, free space |
| `components/pclink` | The PCLINK protocol (FREAD through CHVOL), device `$6F` |
| `components/ng` | pclink-ng, device `$6E`: paths and long names, XIO, xexfix for the menu's loader, and the `D1:` boot disk |
| `components/sdcard` | SD card over SPI (SD builds only) |
| `components/oled` | SSD1306 128x64 display, Atari-style 8x8 font |
| `components/webui` | The web page: file manager, firmware and handler-file updates, rollback, mDNS |
| `components/status` | The last SIO operation, as the handlers report it, for the display |
| `tools/atari_font.py` | Draws the font, or converts an Atari `.fnt` character set |
| `tools/web_font.py` | Makes the web page's font (`components/webui/www/atari8x8.woff`) from the OLED font |

## Differences from RespeQt (PCLINK)

- Paths are normalised in code instead of with `chdir()`/`getcwd()`, which the ESP VFS
  lacks; `..` cannot climb above a volume's root.
- The SDX protect bit is the FAT read-only attribute. Hidden and archive are ignored.
- File names are upper case. Long names that aren't valid 8.3 names are hidden
  from SDX; use `H:` for those.
- In BASIC, use `"DPCL2:NAME.EXT"` (CIO only looks at the first letter); `PCLB:`
  works only at the SDX prompt.
