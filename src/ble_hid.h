// SPDX-License-Identifier: MIT
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

esp_err_t ble_hid_init(void);
void ble_hid_send_key(uint8_t keycode, bool pressed);

// Types a string at the host as HID key presses, then restores whatever is
// physically held. Only the characters diag_dump() emits are supported;
// anything else is skipped. Rate-limited to the connection interval, so a
// few hundred characters take several seconds.
void ble_hid_type_ascii(const char *s);

// Forgets every bond and starts advertising again, so the keyboard can be
// paired afresh. NimBLE keeps at most CONFIG_BT_NIMBLE_MAX_BONDS of them and
// silently evicts the oldest, so there has to be a way to reset by hand.
void ble_hid_clear_bonds(void);
