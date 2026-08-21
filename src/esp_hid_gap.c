/*
 * SPDX-FileCopyrightText: 2021-2024 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */

#include <string.h>
#include <stdbool.h>
#include <inttypes.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_hid_gap.h"
#include "debug_config.h"
#include "diag.h"

#include "host/ble_hs.h"
#include "nimble/nimble_port.h"
#include "host/ble_gap.h"
#include "host/ble_hs_adv.h"
#include "nimble/ble.h"
#include "host/ble_sm.h"

static const char *TAG = "ESP_HID_GAP";

#define GATT_SVR_SVC_HID_UUID 0x1812

/* Advertise until a central connects, rather than for a fixed window.
 * NimBLE stops advertising when the duration expires and nothing here used
 * to restart it, so any host absence longer than the window (a laptop
 * hibernating overnight) left the keyboard silent until a power cycle. */
#define BLE_ADV_DURATION_MS BLE_HS_FOREVER

static struct ble_hs_adv_fields fields;
static ble_uuid16_t adv_uuid16;

static bool initialized = false;
static bool connected = false;
static uint16_t conn_handle;

esp_err_t esp_hid_ble_gap_adv_init(uint16_t appearance, const char *device_name)
{
    ble_uuid16_t *uuid16;

    memset(&fields, 0, sizeof fields);

    fields.flags = BLE_HS_ADV_F_DISC_GEN |
                   BLE_HS_ADV_F_BREDR_UNSUP;

    fields.appearance = appearance;
    fields.appearance_is_present = 1;

    fields.tx_pwr_lvl_is_present = 1;
    fields.tx_pwr_lvl = BLE_HS_ADV_TX_PWR_LVL_AUTO;

    fields.name = (uint8_t *)device_name;
    fields.name_len = strlen(device_name);
    fields.name_is_complete = 1;

    // Static because fields.uuids16 must outlive this function; there is
    // exactly one of these for the lifetime of the process.
    adv_uuid16 = (ble_uuid16_t)BLE_UUID16_INIT(GATT_SVR_SVC_HID_UUID);
    uuid16 = &adv_uuid16;
    fields.uuids16 = uuid16;
    fields.num_uuids16 = 1;
    fields.uuids16_is_complete = 1;

    /* Security configuration */
    ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_NO_IO;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_mitm = 0;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ID | BLE_SM_PAIR_KEY_DIST_ENC;
    ble_hs_cfg.sm_their_key_dist |= BLE_SM_PAIR_KEY_DIST_ID | BLE_SM_PAIR_KEY_DIST_ENC;

    return ESP_OK;
}

static int
nimble_hid_gap_event(struct ble_gap_event *event, void *arg)
{
    struct ble_gap_conn_desc desc;
    int rc;

    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        DBG_LOGI(TAG, "connection %s; status=%d",
                event->connect.status == 0 ? "established" : "failed",
                event->connect.status);
        if (event->connect.status != 0) {
            /* The link never came up, and advertising already stopped when
             * the attempt began. Get back on the air. */
            esp_hid_ble_gap_adv_start();
        } else {
            connected = true;
            conn_handle = event->connect.conn_handle;
            // Request power-friendly connection parameters
            struct ble_gap_upd_params params = {
                .itvl_min = 6,              // 7.5ms (units of 1.25ms)
                .itvl_max = 12,             // 15ms
                .latency = 4,               // skip up to 4 events when idle (~60ms)
                // 4s, comfortably above the (1 + latency) * itvl_max * 2 =
                // 150ms floor. The old 2s dropped the link on brief 2.4 GHz
                // interference that a keyboard should just ride out.
                .supervision_timeout = 400, // 4s    (units of 10ms)
            };
            ble_gap_update_params(event->connect.conn_handle, &params);
        }
        return 0;
    case BLE_GAP_EVENT_DISCONNECT:
        DBG_LOGI(TAG, "disconnect; reason=%d", event->disconnect.reason);
        diag_log(DIAG_DISCONNECT, event->disconnect.reason);
        connected = false;
        return 0;
    case BLE_GAP_EVENT_CONN_UPDATE:
        DBG_LOGI(TAG, "connection updated; status=%d",
                event->conn_update.status);
        return 0;
    case BLE_GAP_EVENT_ADV_COMPLETE:
        DBG_LOGI(TAG, "advertise complete; reason=%d",
                event->adv_complete.reason);
        diag_log(DIAG_ADV_COMPLETE, event->adv_complete.reason);
        /* Advertising stopped for a reason other than a central connecting.
         * Nothing else restarts it, so get back on the air instead of going
         * quiet until the next power cycle. */
        if (!connected) {
            esp_hid_ble_gap_adv_start();
        }
        return 0;
    case BLE_GAP_EVENT_SUBSCRIBE:
        DBG_LOGI(TAG, "subscribe event; conn_handle=%d attr_handle=%d",
                event->subscribe.conn_handle,
                event->subscribe.attr_handle);
        return 0;
    case BLE_GAP_EVENT_MTU:
        DBG_LOGI(TAG, "mtu update event; conn_handle=%d mtu=%d",
                event->mtu.conn_handle,
                event->mtu.value);
        return 0;
    case BLE_GAP_EVENT_ENC_CHANGE:
        DBG_LOGI(TAG, "encryption change event; status=%d",
                event->enc_change.status);
        return 0;
    case BLE_GAP_EVENT_NOTIFY_TX:
        return 0;
    case BLE_GAP_EVENT_REPEAT_PAIRING:
        rc = ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc);
        assert(rc == 0);
        ble_store_util_delete_peer(&desc.peer_id_addr);
        return BLE_GAP_REPEAT_PAIRING_RETRY;
    case BLE_GAP_EVENT_PASSKEY_ACTION:
        DBG_LOGI(TAG, "PASSKEY_ACTION_EVENT started");
        if (event->passkey.params.action == BLE_SM_IOACT_NUMCMP) {
            struct ble_sm_io pkey = {0};
            pkey.action = event->passkey.params.action;
            pkey.numcmp_accept = 1;
            rc = ble_sm_inject_io(event->passkey.conn_handle, &pkey);
            DBG_LOGI(TAG, "ble_sm_inject_io result: %d", rc);
        }
        return 0;
    }
    return 0;
}

esp_err_t esp_hid_ble_gap_adv_start(void)
{
    int rc;
    struct ble_gap_adv_params adv_params;
    int32_t adv_duration_ms = BLE_ADV_DURATION_MS;

    rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) {
        ESP_LOGE(TAG, "error setting advertisement data; rc=%d", rc);
        return rc;
    }

    memset(&adv_params, 0, sizeof adv_params);
    adv_params.conn_mode = BLE_GAP_CONN_MODE_UND;
    adv_params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    adv_params.itvl_min = BLE_GAP_ADV_ITVL_MS(30);
    adv_params.itvl_max = BLE_GAP_ADV_ITVL_MS(50);
    rc = ble_gap_adv_start(BLE_OWN_ADDR_PUBLIC, NULL, adv_duration_ms,
                           &adv_params, nimble_hid_gap_event, NULL);
    /* Logged either way: "the keyboard is not in the air" is the single most
     * useful thing to know afterwards, and BLE_HS_EALREADY here is normal
     * whenever two restart paths race. */
    diag_log(DIAG_ADV_START, rc);
    if (rc != 0) {
        ESP_LOGE(TAG, "error enabling advertisement; rc=%d", rc);
        return rc;
    }
    return rc;
}

esp_err_t esp_hid_ble_gap_disconnect(void)
{
    if (!connected) {
        return ESP_OK;
    }
    ble_gap_terminate(conn_handle, BLE_ERR_REM_USER_CONN_TERM);
    return ESP_OK;
}

static esp_err_t init_low_level(uint8_t mode)
{
    esp_err_t ret;
    esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
#if CONFIG_IDF_TARGET_ESP32
    bt_cfg.mode = mode;
#endif
    ret = esp_bt_controller_init(&bt_cfg);
    if (ret) {
        ESP_LOGE(TAG, "esp_bt_controller_init failed: %d", ret);
        return ret;
    }

    ret = esp_bt_controller_enable(mode);
    if (ret) {
        ESP_LOGE(TAG, "esp_bt_controller_enable failed: %d", ret);
        return ret;
    }

    ret = esp_nimble_init();
    if (ret) {
        ESP_LOGE(TAG, "esp_nimble_init failed: %d", ret);
        return ret;
    }

    return ret;
}

esp_err_t esp_hid_gap_init(uint8_t mode)
{
    esp_err_t ret;
    if (!mode || mode > ESP_BT_MODE_BTDM) {
        ESP_LOGE(TAG, "Invalid mode given!");
        return ESP_FAIL;
    }

    if (initialized) {
        ESP_LOGE(TAG, "Already initialised");
        return ESP_FAIL;
    }

    ret = init_low_level(mode);
    if (ret != ESP_OK) {
        return ret;
    }

    initialized = true;

    return ESP_OK;
}
