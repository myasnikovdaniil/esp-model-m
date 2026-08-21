# Power Management Plan

## Current State

- CPU: 160 MHz constant, no frequency scaling
- BLE: always active, no modem sleep
- WiFi: not enabled (good)
- Matrix scan: every 1ms (1000 Hz), busy loop with `vTaskDelay`
- No sleep modes used at all
- Estimated active current: ~160-230 mA

## 1. CPU Frequency

160 MHz is overkill for a keyboard. The work is trivial: scan 4x4 matrix + send BLE HID reports.

**Recommendation:** Drop to 80 MHz. This halves power consumption from the CPU with zero impact on keyboard responsiveness. A 4x4 matrix scan with 5µs row settle time is nothing.

To set: `CONFIG_ESP32_DEFAULT_CPU_FREQ_MHZ=80` in sdkconfig.defaults.

With power management enabled, ESP-IDF can also do dynamic frequency scaling (DFS) — automatically dropping to 40 MHz APB when idle and boosting when needed. This requires `CONFIG_PM_ENABLE=y`.

## 2. Disabling Unused Modules

WiFi is already not enabled, but the WiFi stack code might still be compiled in. Explicitly disabling saves flash and removes any background overhead.

Things to verify/disable in sdkconfig:
- `CONFIG_ESP_WIFI_ENABLED=n` — disable WiFi completely
- `CONFIG_BTDM_CTRL_MODE_BLE_ONLY=y` — already set, good (no Classic BT)
- `CONFIG_BT_NIMBLE_ROLE_CENTRAL=n` — we're peripheral only
- `CONFIG_BT_NIMBLE_ROLE_OBSERVER=n` — don't need scanning
- Consider disabling unused peripherals (I2C, SPI, UART1/2, etc.) if their drivers are pulled in

## 3. Matrix Scan Rate

Currently scanning at 1000 Hz (1ms interval). This is unnecessarily fast.

**Human key press timing:**
- Fastest typists: ~50ms between keystrokes
- Debounce period: 10 scans × 1ms = 10ms currently
- USB HID poll rate on most keyboards: 125 Hz (8ms) or 1000 Hz (gaming)
- BLE connection interval: typically 7.5ms–30ms

**Recommendation:** 125 Hz (8ms interval) is more than sufficient. Even 100 Hz (10ms) would feel instant to a human. At 125 Hz with 10-scan debounce, debounce time becomes 80ms which is too long — so adjust `DEBOUNCE_SCANS` to 2-3 (giving ~16-24ms debounce, still fine).

This alone reduces CPU active time by 8x compared to current setup.

### Sleeping Between Scans — Is It Worth It?

**Light sleep between scans: NO, not worth it.**

Light sleep entry/exit takes ~1ms on ESP32. With an 8ms scan interval, you'd spend ~25% of the time just entering/exiting sleep. The overhead destroys the benefit. Light sleep makes sense for longer idle periods (100ms+), not for inter-scan gaps.

**What actually helps between scans:** Just `vTaskDelay()`. With power management + tickless idle enabled (`CONFIG_FREERTOS_USE_TICKLESS_IDLE=y`), FreeRTOS automatically enters light sleep when no tasks are ready for long enough (configurable, default 3 ticks). So if nothing else is happening, the system will sleep on its own during the delay — you don't need to manage it manually.

## 4. Idle Sleep (No Keys Pressed)

This is where the big power savings come from. When nobody is typing, the keyboard should enter a low-power state.

### Strategy: Two-Tier Sleep

#### Tier 1: BLE Modem Sleep + Auto Light Sleep (after ~1 second idle)

When no keys are pressed for ~1 second:
- Stop active matrix scanning task
- Enable automatic light sleep (ESP-IDF handles this)
- BLE stays connected via modem sleep — the controller wakes periodically for connection events, then sleeps again
- **Power: ~1.9 mA** (ESP32 with 32kHz XTAL) or ~14 mA (modem sleep only without light sleep)

**Wake from Tier 1:** GPIO interrupt on any column pin going high.

How it works:
1. Before sleeping, drive ALL row pins HIGH
2. Configure column pins (GPIO 25, 26, 32, 33) with `gpio_wakeup_enable()` on HIGH level
3. Any key press pulls a column HIGH → GPIO wakeup triggers
4. Resume matrix scanning task
5. All row/col pins are RTC-capable, so this works perfectly

**Important:** All your GPIO pins (rows: 13, 12, 14, 27; cols: 26, 25, 33, 32) are RTC GPIOs, so they work for both light sleep and deep sleep wakeup. This is lucky.

#### Tier 2: Deep Sleep (after ~30 minutes idle)

When no keys are pressed for a long time (configurable, e.g. 30 min):
- Enter deep sleep
- BLE connection is lost (unavoidable)
- **Power: ~10 µA**

**Wake from Tier 2:** EXT1 wakeup source.

How it works:
1. Before deep sleep, drive ALL row pins HIGH
2. Configure column pins as EXT1 wakeup with `ESP_EXT1_WAKEUP_ANY_HIGH`
3. Any key press → ESP32 reboots, re-initializes BLE, re-pairs
4. User sees ~2-3 second delay on first keypress after deep sleep

Use `esp_sleep_enable_ext1_wakeup()` with column pin bitmask:
```c
uint64_t col_mask = (1ULL << 25) | (1ULL << 26) | (1ULL << 32) | (1ULL << 33);
esp_sleep_enable_ext1_wakeup(col_mask, ESP_EXT1_WAKEUP_ANY_HIGH);
```

## 5. BLE Power Optimization

Enable BLE modem sleep so the radio isn't running continuously:

```
CONFIG_BTDM_MODEM_SLEEP=y
CONFIG_BTDM_MODEM_SLEEP_MODE_ORIG=y
CONFIG_BTDM_LPCLK_SEL_EXT_32K_XTAL=y   (if 32kHz crystal is present on board)
```

Also tune connection parameters after pairing:
- Increase connection interval to 30-50ms (saves radio time)
- Increase slave latency to 10-30 (allows skipping connection events when idle)

```c
// Request from peripheral side after connection:
ble_gap_update_params(conn_handle, &(struct ble_gap_upd_params){
    .itvl_min = 24,    // 30ms (units of 1.25ms)
    .itvl_max = 40,    // 50ms
    .latency = 20,     // skip up to 20 intervals when idle
    .supervision_timeout = 400, // 4 seconds
});
```

## 6. Required sdkconfig Changes

```
# Power management
CONFIG_PM_ENABLE=y
CONFIG_PM_DFS_INIT_AUTO=y

# CPU
CONFIG_ESP32_DEFAULT_CPU_FREQ_MHZ=80

# FreeRTOS tickless idle
CONFIG_FREERTOS_USE_TICKLESS_IDLE=y

# BLE modem sleep
CONFIG_BTDM_MODEM_SLEEP=y
CONFIG_BTDM_MODEM_SLEEP_MODE_ORIG=y

# Disable WiFi explicitly
CONFIG_ESP_WIFI_ENABLED=n
```

**32kHz crystal note:** The esp32dev board (generic DevKit) typically does NOT have a 32kHz crystal. Without it, light sleep power is higher (~14 mA modem sleep vs ~1.9 mA with crystal). Check your specific board. If no 32kHz XTAL, use `CONFIG_BTDM_LPCLK_SEL_MAIN_XTAL=y` instead, but power savings will be limited.

## 7. Implementation Priority

1. **Quick wins (config only):** Lower CPU to 80 MHz, enable PM, enable BLE modem sleep, disable WiFi → saves significant power with zero code changes
2. **Reduce scan rate:** Change `vTaskDelay(pdMS_TO_TICKS(1))` to `pdMS_TO_TICKS(8)`, adjust debounce → trivial code change
3. **Tier 1 idle sleep:** Implement idle detection + GPIO wakeup → moderate code change, biggest impact
4. **BLE connection params:** Tune intervals after pairing → small code change
5. **Tier 2 deep sleep:** Implement deep sleep timer + EXT1 wakeup → moderate code change, matters for long-term battery

## 8. Why auto light sleep is off (and stays off)

`sdkconfig.defaults` enables `CONFIG_PM_ENABLE` and `CONFIG_FREERTOS_USE_TICKLESS_IDLE`,
but `app_main()` passes `light_sleep_enable = false`. That is deliberate, not an
unfinished Tier 1 — the pinout rules it out.

Accurate light sleep alongside a live BLE link needs a 32 kHz clock source the radio
can trust across sleep. On the ESP32 the external 32 kHz crystal lands on **GPIO32 and
GPIO33**, and both are wired as matrix columns (indices 6 and 7). There is nowhere to
put the crystal, so `CONFIG_RTC_CLK_SRC_INT_RC` is the only option, and with the
internal RC the connection interval drifts far enough to drop the link. The commented
`CONFIG_BTDM_CTRL_LPCLK_SEL_MAIN_XTAL` line in `sdkconfig.defaults` is the other half
of the same wall — it aborts on coexist in ESP-IDF 5.5.

So the idle path is what section 4 calls Tier 1 minus the sleep: the scan task blocks
on a semaphore with a GPIO interrupt as the wake source, DFS drops the CPU to 40 MHz,
and BLE modem sleep does the rest. Real light sleep would need columns moved off
GPIO32/33 first — a rewire, not a config change.

Tier 2 deep sleep does work, with a caveat of its own: `ext1` accepts RTC pads only,
and of `rows[]` just GPIO4 and GPIO2 qualify. Deep sleep therefore wakes on the keys in
those two rows (space, B, N, Z through M, enter and the two right-hand control keys)
and not on the rest. `arm_keypress_wakeup()` refuses to sleep rather than arm nothing,
which is what the earlier all-pins mask silently did — `esp_sleep_enable_ext1_wakeup()`
rejects the whole mask on the first non-RTC pin, so the chip slept with no wake source
and only a power cycle brought it back.
