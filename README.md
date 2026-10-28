# esp32-pclink

Standalone PCLINK device for SpartaDOS X, running on the custom "atari-franken"
FujiNet board (classic ESP32 WROVER, 4 MB flash). The SD card is served to the
Atari as `PCL1:` over SIO, device `$6F`, at standard speed (19200 baud).

The PCLINK protocol is ported from RespeQt's `pclink.cpp` (itself based on SIO2BSD
by KMK), so this firmware is GPL-2; see `LICENSE`.

This is a prototype. It builds cleanly but has not run on hardware yet.

## Build and flash

ESP-IDF v6.1 lives in `~/esp/esp-idf`.

```bash
. ~/esp/esp-idf/export.sh && idf.py build
```

Flashing overwrites the FujiNet firmware. A full backup of the board's flash is in
`~/Projects/atari/franken-flash-backup-2026-10-28.bin`.

```bash
idf.py -p /dev/cu.usbserial-XXXX flash monitor
```

## Layout

| Path | What it does |
| --- | --- |
| `main/main.c` | Starts SIO, mounts the SD card and links it as `PCL1:`, unlinks it if the card stops answering |
| `main/Kconfig.projbuild` | Board pins, defaulting to the franken pinmap (`idf.py menuconfig`, "PCLINK board pins") |
| `components/sio` | SIO bus: command frames on the COMMAND edge, ACK/NAK/COMPLETE, data frames with checksums |
| `components/sdcard` | SD card over SPI (HSPI) mounted at `/sd`, plus the FAT read-only bit for CHMOD |
| `components/pclink` | The PCLINK protocol (FREAD through CHVOL) |

## Pins (atari-franken)

| Signal | GPIO |
| --- | --- |
| SIO DATA IN (ESP TX, UART2) | 27 |
| SIO DATA OUT (ESP RX, UART2) | 33 |
| SIO COMMAND | 18 |
| PROCEED / INTERRUPT / CLOCK IN (held released) | 22 / 26 / 21 |
| SD MISO / MOSI / SCK / CS | 2 / 15 / 14 / 13 |
| LED: SIO activity / SD mounted (active low) | 4 / 23 |

The board's own SIO level shifting is used as is. Buttons, MOTOR, CLOCK OUT, the DAC
and card detect (GPIO 12, a strapping pin) are not used.

## Differences from RespeQt

- Paths are normalised in code instead of with `chdir()`/`getcwd()`, which the ESP VFS
  lacks; `..` cannot climb above the SD card root.
- The SDX protect bit is the FAT read-only attribute. Hidden and archive are ignored.
- File names are upper case. Long names that aren't valid 8.3 names are hidden from the Atari.
- High-speed SIO is not supported: `?` reports the standard-speed divisor.

## Test plan

1. Flash, open the monitor, and check the log shows the card mounted and `PCL1: is /sd`.
2. On the Atari, power the board first, load `PCLINK.SYS` (`DEVICE PCLINK` in CONFIG.SYS), then `DIR PCLA:` (SDX names units by letter, so unit 1 is `PCLA:`).
3. Copy a file from and to `PCL1:`, then `MD`, `CD`, `RD`, `REN`, `DEL`, and protect/unprotect.
