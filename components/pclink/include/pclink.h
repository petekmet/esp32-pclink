/*
 * PCLINK device for SpartaDOS X, ported from RespeQt's pclink.cpp
 * (which contains code from the SIO2BSD project by KMK (drac030)).
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License version 2.
 */
#pragma once

#include <stdbool.h>
#include "sio.h"

#define PCLINK_CDEVIC 0x6f

// Units are numbered 1 to 15 (PCL1: to PCL15:).
void pclink_init(void);
bool pclink_has_link(int no);
void pclink_set_link(int no, const char *dirname);
void pclink_reset_link(int no);

// Commits files written since their last sync to the disk (f_sync), so a
// device pulled with a file still open keeps what was written. Call it when
// the bus is idle: it takes the PCLINK lock and may wait for the floppy motor.
void pclink_sync(void);

// Holds off SIO command handling, e.g. while probing the card from another task.
void pclink_lock(void);
void pclink_unlock(void);

// SIO handler for device $6F.
void pclink_handle(const sio_cmd_t *cmd);
