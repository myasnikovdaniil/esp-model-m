// SPDX-License-Identifier: MIT
#include <string.h>
#include "ble_hid.h"
#include "debug_config.h"
#include "nvs_flash.h"
#include "esp_hidd.h"
#include "esp_hid_gap.h"
#include "host/ble_hs.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"

static const char *TAG = "BLE_HID";

#define MAX_SIMULTANEOUS_KEYS 6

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
    .vendor_id = 0x1209,
    .product_id = 0x0001,
    .version = 0x0100,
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
    esp_hidd_dev_input_set(s_hid_dev, 0, 1, report, sizeof(report));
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
