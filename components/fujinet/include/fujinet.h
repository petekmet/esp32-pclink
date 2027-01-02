#pragma once

/*
 * The parts of FujiNet's SIO protocol that need only WiFi, so that FujiNet
 * programs can set up and check the network, and an APE-style clock.
 * Written from the protocol as FujiNet documents and answers it
 * (github.com/FujiNetWIFI/fujinet-firmware); no code is taken from it.
 *
 * $70 FujiNet control: scan, join and check the network, adapter config.
 * $45 clock: APETIME $93 (and $9A) returns day, month, year % 100, hour,
 *     minute, second, local time. It answers only once the time is known,
 *     so a PC server on the same bus still can.
 */

#include <stdbool.h>
#include "sio.h"

#define FUJINET_DEVICE 0x70
#define CLOCK_DEVICE 0x45

void fujinet_handle(const sio_cmd_t *cmd);

void clock_handle(const sio_cmd_t *cmd);
bool clock_enabled(void);
