# Plan

## 1. Refactoring [DONE]

### 1.1 ~~Remove unused semaphores in esp_hid_gap.c~~ DONE
### 1.2 ~~Remove empty `ble_hid_task_start_up()`~~ DONE
### 1.3 ~~Remove unused `ble_hid_is_connected()`~~ DONE
### 1.4 ~~Fix duplicate key press bug in `ble_hid_send_key()`~~ DONE
### 1.5 ~~Fix redundant condition in `send_report()`~~ DONE
### 1.6 ~~Simplify uuid16 allocation in esp_hid_gap.c~~ DONE

## 2. Improvements [DONE]

### 2.1 ~~Single-place keycode definition~~ DONE
**Problem:** Key definitions exist in two places:
- `main.c:22-27` — char keymap `{'1','2','3','A'}, ...`
- `hid_keycode_map.h` — `#define HID_KEY_*` constants + `keypad_char_to_hid()` switch

The char keymap in main.c is scanned by the matrix, then each char is converted to HID keycode via `keypad_char_to_hid()`. This double-mapping is fragile — adding/changing a key requires edits in two places.

**Plan:**
1. Change keymap in `main.c` from `char[4][4]` to `uint8_t[4][4]` containing HID keycodes directly:
   ```c
   const uint8_t keymap[4][4] = {
     {HID_KEY_1, HID_KEY_2, HID_KEY_3, HID_KEY_A},
     {HID_KEY_4, HID_KEY_5, HID_KEY_6, HID_KEY_B},
     {HID_KEY_7, HID_KEY_8, HID_KEY_9, HID_KEY_C},
     {HID_KEYPAD_MULTIPLY, HID_KEY_0, HID_KEY_HASH, HID_KEY_D},
   };
   ```
2. Change `key_event_t.keycode` from `char` to `uint8_t`
3. Remove `keypad_char_to_hid()` call from `send_keys_task()` — pass HID keycode directly to `ble_hid_send_key()`
4. Remove `keypad_char_to_hid()` function and all `#define HID_KEY_*` duplication from `hid_keycode_map.h` — move defines to remain, delete the conversion function
5. Update debug log format from `"%c %d"` to `"0x%02X %d"` since keycode is no longer a char

### 2.2 ~~Prevent reconnection from other BT hosts while connected~~ DONE
**Problem:** After a device connects, if it disconnects, the keyboard immediately re-advertises (line 156 in `ble_hid.c`). Also, there's no protection against a new device connecting while another is already paired/connected — any discoverable BLE device can be snatched.

**Plan:**
1. On `ESP_HIDD_CONNECT_EVENT` — stop BLE advertising (`ble_gap_adv_stop()`) so no other host can discover/connect while in use
2. On `ESP_HIDD_DISCONNECT_EVENT` — only then restart advertising (`esp_hid_ble_gap_adv_start()`) — this is already done, so just ensure step 1 is added
3. This way the keyboard is only connectable when no device is connected to it

Note: NimBLE BLE only supports one connection at a time by default for HID devices, so stopping advertising on connect is the correct approach. Currently advertising may still be running after a connection is established (it auto-completes, but there's a race window).

### 2.3 ~~Make serial debug optional via compile-time const~~ DONE
**Problem:** All `ESP_LOGI` calls are always active, adding overhead and serial noise.

**Plan:**
1. Add a `#define DEBUG_LOG_ENABLED 1` in a shared header (or in each file)
2. Create a wrapper macro:
   ```c
   #if DEBUG_LOG_ENABLED
   #define DBG_LOGI(tag, fmt, ...) ESP_LOGI(tag, fmt, ##__VA_ARGS__)
   #else
   #define DBG_LOGI(tag, fmt, ...) do {} while(0)
   #endif
   ```
3. Replace `ESP_LOGI` calls in `main.c`, `ble_hid.c`, and `esp_hid_gap.c` with `DBG_LOGI`
4. Keep `ESP_LOGE` (error logs) always enabled — only informational logs become optional
5. Set `DEBUG_LOG_ENABLED 1` (enabled) for now
6. Put the define + macro in a new `debug_config.h` or at the top of each file — prefer a shared header to control all files from one place

## 3. Other

### 3.1 ~~Unused defines in esp_hid_gap.h~~ DONE
### 3.2 ~~Hardcoded advertisement duration~~ DONE
### 3.3 ~~Generic vendor/product IDs~~ DONE

### 3.4 No power management
No sleep/wake implementation. The ESP32 stays fully active even when idle. For a battery-powered keyboard, light sleep between scans and BLE connection interval tuning would significantly improve battery life.

### 3.5 ~~HID report descriptor allows only 5 keys~~ DONE
