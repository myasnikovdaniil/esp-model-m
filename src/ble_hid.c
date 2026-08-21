// SPDX-License-Identifier: MIT
#include <string.h>
#include "ble_hid.h"
#include "debug_config.h"
#include "diag.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "esp_hidd.h"
#include "esp_hid_gap.h"
#include "host/ble_hs.h"
#include "host/ble_store.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"

static const char *TAG = "BLE_HID";

#define MAX_SIMULTANEOUS_KEYS 6

// NimBLE publishes the PnP ID through ble_svc_dis_pnp_id_set(), which stores a
// char * and serves it with strlen() (ble_svc_dis.c). A zero byte anywhere in
// the seven-byte record truncates everything after it and the host is left
// with a partial VID/PID/version, so every byte here has to be non-zero.
//
// 0x4B42 is not an allocated pid.codes product ID -- it is picked to keep the
// record zero-free. Swap it for a real allocation before this leaves the
// bench.
#define HID_VENDOR_ID  0x1209  // pid.codes
#define HID_PRODUCT_ID 0x4B42  // "KB"
#define HID_VERSION    0x0101

_Static_assert((HID_VENDOR_ID & 0xFF) && (HID_VENDOR_ID >> 8) &&
                   (HID_PRODUCT_ID & 0xFF) && (HID_PRODUCT_ID >> 8) &&
                   (HID_VERSION & 0xFF) && (HID_VERSION >> 8),
               "every PnP ID byte must be non-zero: NimBLE serves this record "
               "with strlen() and truncates it at the first zero");

// Reports are paced to the slow end of the negotiated connection interval, so
// a burst of synthetic key presses cannot outrun the link and get dropped.
#define TYPE_REPORT_INTERVAL_MS 15

static esp_hidd_dev_t *s_hid_dev = NULL;
static bool s_connected = false;
static uint8_t s_modifiers = 0;
static uint8_t s_pressed_keys[MAX_SIMULTANEOUS_KEYS] = {0};

static const unsigned char keyboard_report_map[] = {
    0x05, 0x01,  // Usage Page (Generic Desktop Ctrls)
    0x09, 0x06,  // Usage (Keyboard)
    0xA1, 0x01,  // Collection (Application)
    0x85, 0x01,  //   Report ID (1)
    0x05, 0x07,  //   Usage Page (Kbrd/Keypad)
    0x19, 0xE0,  //   Usage Minimum (0xE0)
    0x29, 0xE7,  //   Usage Maximum (0xE7)
    0x15, 0x00,  //   Logical Minimum (0)
    0x25, 0x01,  //   Logical Maximum (1)
    0x75, 0x01,  //   Report Size (1)
    0x95, 0x08,  //   Report Count (8)
    0x81, 0x02,  //   Input (Data,Var,Abs) - Modifier byte
    0x95, 0x01,  //   Report Count (1)
    0x75, 0x08,  //   Report Size (8)
    0x81, 0x03,  //   Input (Const,Var,Abs) - Reserved byte
    0x95, 0x05,  //   Report Count (5)
    0x75, 0x01,  //   Report Size (1)
    0x05, 0x08,  //   Usage Page (LEDs)
    0x19, 0x01,  //   Usage Minimum (Num Lock)
    0x29, 0x05,  //   Usage Maximum (Kana)
    0x91, 0x02,  //   Output (Data,Var,Abs) - LED report
    0x95, 0x01,  //   Report Count (1)
    0x75, 0x03,  //   Report Size (3)
    0x91, 0x03,  //   Output (Const,Var,Abs) - LED padding
    0x95, 0x06,  //   Report Count (6)
    0x75, 0x08,  //   Report Size (8)
    0x15, 0x00,  //   Logical Minimum (0)
    0x25, 0x65,  //   Logical Maximum (101)
    0x05, 0x07,  //   Usage Page (Kbrd/Keypad)
    0x19, 0x00,  //   Usage Minimum (0x00)
    0x29, 0x65,  //   Usage Maximum (0x65)
    0x81, 0x00,  //   Input (Data,Array,Abs) - Key array (6 keys)
    0xC0,        // End Collection
};

static esp_hid_raw_report_map_t report_maps[] = {
    {
        .data = keyboard_report_map,
        .len = sizeof(keyboard_report_map),
    },
};

static esp_hid_device_config_t hid_config = {
    .vendor_id = HID_VENDOR_ID,
    .product_id = HID_PRODUCT_ID,
    .version = HID_VERSION,
    .device_name = "ESP32 Keyboard",
    .manufacturer_name = "Espressif",
    .serial_number = "1234567890",
    .report_maps = report_maps,
    .report_maps_len = 1,
};

static void send_report(void) {
    uint8_t report[8] = {0};
    report[0] = s_modifiers;  // modifier byte
    // report[1] = reserved
    for (int i = 0; i < MAX_SIMULTANEOUS_KEYS; i++) {
        report[2 + i] = s_pressed_keys[i];
    }
    // A dropped report is a key the host never sees change state -- a lost
    // release leaves it repeating until something else is typed. Nothing can
    // be retried safely from here (the state has already moved on), but it
    // must at least be visible afterwards.
    esp_err_t err = esp_hidd_dev_input_set(s_hid_dev, 0, 1, report, sizeof(report));
    if (err != ESP_OK) {
        diag_log(DIAG_REPORT_FAIL, (int32_t)err);
    }
}

// Maps the printable subset diag_dump() emits onto HID usage codes.
static bool ascii_to_hid(char c, uint8_t *usage, bool *shift) {
    *shift = false;
    if (c >= 'a' && c <= 'z') { *usage = 0x04 + (c - 'a'); return true; }
    if (c >= 'A' && c <= 'Z') { *usage = 0x04 + (c - 'A'); *shift = true; return true; }
    if (c == '0')             { *usage = 0x27; return true; }
    if (c >= '1' && c <= '9') { *usage = 0x1E + (c - '1'); return true; }
    switch (c) {
    case '\n': *usage = 0x28; return true;  // Enter
    case ' ':  *usage = 0x2C; return true;
    case '-':  *usage = 0x2D; return true;
    default:   return false;
    }
}

void ble_hid_type_ascii(const char *s) {
    if (!s_connected || s_hid_dev == NULL) {
        return;
    }

    for (; *s; s++) {
        uint8_t usage;
        bool shift;
        if (!ascii_to_hid(*s, &usage, &shift)) {
            continue;
        }

        // Built here rather than through s_modifiers/s_pressed_keys so that
        // whatever the operator is physically holding stays untouched.
        uint8_t report[8] = {0};
        report[0] = shift ? 0x02 : 0x00;  // Left Shift
        report[2] = usage;
        esp_hidd_dev_input_set(s_hid_dev, 0, 1, report, sizeof(report));
        vTaskDelay(pdMS_TO_TICKS(TYPE_REPORT_INTERVAL_MS));

        memset(report, 0, sizeof(report));
        esp_hidd_dev_input_set(s_hid_dev, 0, 1, report, sizeof(report));
        vTaskDelay(pdMS_TO_TICKS(TYPE_REPORT_INTERVAL_MS));
    }

    send_report();  // hand the host back the real key state
}

void ble_hid_clear_bonds(void) {
    int rc = ble_store_clear();
    diag_log(DIAG_BONDS_CLEARED, rc);
    // Drop the live link too, otherwise the host keeps reconnecting with a key
    // this side has just forgotten. Disconnecting puts advertising back up
    // through the usual path; when there is no link it does nothing and
    // advertising is already running.
    esp_hid_ble_gap_disconnect();
}

void ble_hid_send_key(uint8_t keycode, bool pressed) {
    if (!s_connected || s_hid_dev == NULL) {
        return;
    }

    if (keycode >= 0xE0) {
        // Modifier key: map to modifier byte bitmask
        uint8_t bit = 1u << (keycode - 0xE0);
        if (pressed) s_modifiers |= bit;
        else         s_modifiers &= ~bit;
    } else if (pressed) {
        for (int i = 0; i < MAX_SIMULTANEOUS_KEYS; i++) {
            if (s_pressed_keys[i] == keycode) return;
        }
        for (int i = 0; i < MAX_SIMULTANEOUS_KEYS; i++) {
            if (s_pressed_keys[i] == 0) { s_pressed_keys[i] = keycode; break; }
        }
    } else {
        for (int i = 0; i < MAX_SIMULTANEOUS_KEYS; i++) {
            if (s_pressed_keys[i] == keycode) { s_pressed_keys[i] = 0; break; }
        }
    }

    send_report();
}

static void nimble_host_task(void *param) {
    DBG_LOGI(TAG, "BLE Host Task Started");
    nimble_port_run();
    nimble_port_freertos_deinit();
}

static void hidd_event_callback(void *handler_args, esp_event_base_t base, int32_t id, void *event_data) {
    esp_hidd_event_t event = (esp_hidd_event_t)id;
    esp_hidd_event_data_t *param = (esp_hidd_event_data_t *)event_data;

    switch (event) {
    case ESP_HIDD_START_EVENT:
        DBG_LOGI(TAG, "START");
        esp_hid_ble_gap_adv_start();
        break;
    case ESP_HIDD_CONNECT_EVENT:
        DBG_LOGI(TAG, "CONNECT");
        diag_log(DIAG_CONNECT, 0);
        s_connected = true;
        ble_gap_adv_stop();
        break;
    case ESP_HIDD_PROTOCOL_MODE_EVENT:
        DBG_LOGI(TAG, "PROTOCOL MODE[%u]: %s", param->protocol_mode.map_index,
                 param->protocol_mode.protocol_mode ? "REPORT" : "BOOT");
        break;
    case ESP_HIDD_CONTROL_EVENT:
        DBG_LOGI(TAG, "CONTROL[%u]: %sSUSPEND", param->control.map_index,
                 param->control.control ? "EXIT_" : "");
        break;
    case ESP_HIDD_OUTPUT_EVENT:
        DBG_LOGI(TAG, "OUTPUT[%u]: ID: %2u, Len: %d", param->output.map_index,
                 param->output.report_id, param->output.length);
        break;
    case ESP_HIDD_FEATURE_EVENT:
        DBG_LOGI(TAG, "FEATURE[%u]: ID: %2u, Len: %d", param->feature.map_index,
                 param->feature.report_id, param->feature.length);
        break;
    case ESP_HIDD_DISCONNECT_EVENT:
        DBG_LOGI(TAG, "DISCONNECT");
        s_connected = false;
        // Both halves of the report have to be dropped. A modifier released
        // after the link went down never reaches ble_hid_send_key(), so its
        // bit used to survive here and every report after the reconnect went
        // out with a phantom shift or ctrl held.
        s_modifiers = 0;
        memset(s_pressed_keys, 0, sizeof(s_pressed_keys));
        esp_hid_ble_gap_adv_start();
        break;
    case ESP_HIDD_STOP_EVENT:
        DBG_LOGI(TAG, "STOP");
        break;
    default:
        break;
    }
}

void ble_store_config_init(void);

esp_err_t ble_hid_init(void) {
    esp_err_t ret;

    ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    ret = esp_hid_gap_init(HIDD_BLE_MODE);
    ESP_ERROR_CHECK(ret);

    ret = esp_hid_ble_gap_adv_init(ESP_HID_APPEARANCE_KEYBOARD, hid_config.device_name);
    ESP_ERROR_CHECK(ret);

    ESP_ERROR_CHECK(
        esp_hidd_dev_init(&hid_config, ESP_HID_TRANSPORT_BLE, hidd_event_callback, &s_hid_dev));

    ble_store_config_init();
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;

    ret = esp_nimble_enable(nimble_host_task);
    if (ret) {
        ESP_LOGE(TAG, "esp_nimble_enable failed: %d", ret);
    }

    return ret;
}
