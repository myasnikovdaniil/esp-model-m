// SPDX-License-Identifier: MIT
#pragma once

#include "esp_log.h"

#define DEBUG_LOG_ENABLED 1

#if DEBUG_LOG_ENABLED
#define DBG_LOGI(tag, fmt, ...) ESP_LOGI(tag, fmt, ##__VA_ARGS__)
#else
#define DBG_LOGI(tag, fmt, ...) do {} while(0)
#endif
