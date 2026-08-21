// SPDX-License-Identifier: MIT
#pragma once

#include <stddef.h>
#include <stdint.h>

// Black box.
//
// There is no serial console at runtime -- GPIO1 and GPIO3 are matrix columns,
// so logging is switched off at boot -- and a keyboard that has gone quiet is
// invisible from the host too. Without somewhere to record what happened, the
// only way to diagnose silence is to read the stack sources and guess.
//
// These events live in RTC slow memory, so they survive deep sleep and a
// software reset, and can be typed out on demand with the dump chord (see the
// Diagnostics section of the README).
//
// Codes are append-only: a dump read out of a keyboard running older firmware
// is only useful if the numbers still mean what they meant.
typedef enum {
  DIAG_BOOT = 1,           // arg: esp_reset_reason()
  DIAG_WAKE = 2,           // arg: esp_sleep_get_wakeup_cause()
  DIAG_CONNECT = 3,        // arg: 0
  DIAG_DISCONNECT = 4,     // arg: BLE disconnect reason
  DIAG_ADV_START = 5,      // arg: ble_gap_adv_start() rc, 0 on success
  DIAG_ADV_COMPLETE = 6,   // arg: adv_complete reason
  DIAG_SLEEP_ENTER = 7,    // arg: 0
  DIAG_SLEEP_REFUSED = 8,  // arg: 0, no RTC wake source could be armed
  DIAG_REPORT_FAIL = 9,    // arg: esp_hidd_dev_input_set() error
  DIAG_EVENT_DROP = 10,    // arg: keycode that never reached the host
  DIAG_BONDS_CLEARED = 11, // arg: ble_store_clear() rc
} diag_code_t;

// Clears the log on a cold boot and keeps it across everything else. Call
// before any other diag function.
void diag_init(void);

void diag_log(diag_code_t code, int32_t arg);

// Renders the log as printable lowercase ASCII into buf, NUL-terminated, and
// returns the length written excluding the terminator. Truncates rather than
// overflowing. The character set is restricted to what the dump chord knows
// how to type: digits, lowercase letters, space, '-' and newline.
size_t diag_dump(char *buf, size_t cap);
