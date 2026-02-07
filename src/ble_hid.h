// SPDX-License-Identifier: MIT
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

esp_err_t ble_hid_init(void);
void ble_hid_send_key(uint8_t keycode, bool pressed);
