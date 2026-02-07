# esp-model-m

A wireless **BLE HID keyboard firmware** for the ESP32, built on ESP-IDF + NimBLE.
Scans an 8×16 key matrix, debounces and de-ghosts in software, and presents itself
as a standard Bluetooth Low Energy keyboard to any host (Linux, macOS, Windows,
Android, iOS) — no dongle, no pairing app.

![License](https://img.shields.io/badge/license-MIT-blue.svg)
![Platform](https://img.shields.io/badge/platform-ESP32-orange.svg)
![Framework](https://img.shields.io/badge/framework-ESP--IDF%20%2F%20PlatformIO-green.svg)

## Features

- **Full keyboard** — 8×16 matrix, QMK-style `KC_*` keymap (see `src/main.c`).
- **Modifiers** — Ctrl / Shift / Alt / GUI handled via the HID modifier byte.
- **6 KRO** — up to 6 simultaneous non-modifier keys (standard boot-keyboard report).
- **Software de-ghosting** — ambiguous 2×2 press patterns are suppressed (no diodes
  required, at the cost of true NKRO — see [Hardware notes](#hardware-notes)).
- **Power management** — DFS (80/40 MHz), light sleep after 5 s idle (GPIO wake),
  deep sleep after 30 min (EXT1 wake on any key). See [`power.md`](power.md).
- **Single connection** — advertising stops on connect, so no other host can hijack
  the session while in use.

## Hardware

- **Board:** generic ESP32 DevKit (`esp32dev`), 4 MB flash.
- **Matrix:** 8 rows × 16 columns. Rows are driven `OUTPUT`; one row is pulled HIGH
  at a time and every column is read as `INPUT` with a pull-down. A pressed key ties
  its row to its column, so the column reads HIGH (active-high scan).

### Pinout

| Role | GPIOs |
|------|-------|
| Rows (output, driven HIGH one at a time) | 21, 19, 18, 5, 17, 16, 4, 2 |
| Columns (input, pull-down, sampled) | 13, 12, 14, 27, 26, 25, 33, 32, 35, 34, 39, 36, 23, 22, 1, 3 |

### Hardware notes

These are real gotchas baked into the pin map above — read before wiring:

- **Input-only pins need external pull-downs.** GPIO **34, 35, 36, 39** are
  input-only *and have no internal pull resistors*. They're used as columns, so the
  `GPIO_PULLDOWN_ONLY` call is a no-op on them — add an external **~10 kΩ pull-down to
  GND** on each, or those four columns will float and misfire.
- **No serial console at runtime.** GPIO **1 (TX0)** and **3 (RX0)** double as matrix
  columns, so the firmware disables logging at boot to stop UART0 from toggling GPIO 1.
  Flashing still works (the ROM bootloader uses these pins *before* the app runs), but
  you can't `monitor` serial while the matrix is connected.
- **Strapping pins.** GPIO **12 (MTDI)** is a column and a flash-voltage strapping pin
  — it must read LOW at reset (the pull-down handles this), but a key on that column
  held *during* power-up can select 1.8 V flash and prevent boot. GPIO **2** and **5**
  are rows, driven LOW at idle, which is boot-safe.
- **No diodes → ghosting, not NKRO.** The matrix has no per-key diodes; chords that
  form a rectangle are dropped to avoid phantom keys. For true N-key rollover, add a
  `1N4148` per key (cathode toward the column) and remove the ghost-suppression branch
  in `scan_matrix_task()`.
- **Brownout.** BLE TX draws current spikes — keep 3.3 V well decoupled (a bulk cap
  near the module helps), especially on battery, or the radio can trigger brownout
  resets.

## Build & flash

This is a [PlatformIO](https://platformio.org/) + ESP-IDF project.

```sh
pio run                 # build
pio run -t upload       # flash over USB-UART
```

Or with raw ESP-IDF:

```sh
idf.py build flash
```

> Note: serial `monitor` shows nothing useful at runtime — logging is disabled because
> the UART0 pins are wired into the matrix (see Hardware notes).

## Configuration

- **Keymap** — edit the `keymap[8][16]` table in `src/main.c` using `KC_*` names from
  `src/hid_keycode_map.h`. `KC_NO` = no key at that matrix position.
- **Pins** — `rows[]` / `cols[]` in `src/main.c`.
- **Timings** — `SCAN_INTERVAL_MS`, `DEBOUNCE_SCANS`, `IDLE_TIMEOUT_US`,
  `DEEP_SLEEP_TIMEOUT_US` in `src/main.c`.
- **Debug logging** — toggle `DEBUG_LOG_ENABLED` in `src/debug_config.h` (keep it off
  in the shipped config because the UART pins are repurposed).
- **HID identity** — `manufacturer_name` / `serial_number` / device name in
  `src/ble_hid.c`.

## Project layout

```
src/
  main.c             matrix scan, debounce/de-ghost, power management, app_main
  ble_hid.c/.h       BLE HID device: report map, key/modifier reporting
  hid_keycode_map.h  KC_* name -> USB HID usage ID table
  esp_hid_gap.c/.h   BLE GAP/advertising glue (Espressif example, Unlicense/CC0)
  debug_config.h     DBG_LOGI logging macro
plan.md              design notes / changelog
power.md             power-management deep dive & current budget
```

## License

[MIT](LICENSE) © 2026 Myasnikov Daniil.

### Credits & third-party

- **`src/esp_hid_gap.c` / `.h`** — derived from Espressif's ESP-IDF examples,
  released under `Unlicense OR CC0-1.0` (public domain). Headers retained.
- **Keycode names** (`KC_*`) follow the [QMK](https://github.com/qmk/qmk_firmware)
  naming convention. The keycode *values* in `hid_keycode_map.h` are from the USB HID
  Usage Tables 1.12 (specification facts). QMK itself is GPLv2+; no QMK source is
  compiled into this firmware.
