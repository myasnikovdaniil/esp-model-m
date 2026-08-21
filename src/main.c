// SPDX-License-Identifier: MIT
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/rtc_io.h"
#include "debug_config.h"
#include "diag.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_rom_sys.h"
#include "esp_pm.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "ble_hid.h"
#include "hid_keycode_map.h"

static const char *TAG = "keyboard";

// Matrix
// const gpio_num_t rows[] = {GPIO_NUM_2, GPIO_NUM_4, GPIO_NUM_16, GPIO_NUM_17, GPIO_NUM_5, GPIO_NUM_18, GPIO_NUM_19, GPIO_NUM_21};
// const gpio_num_t cols[] = {GPIO_NUM_3, GPIO_NUM_1, GPIO_NUM_22, GPIO_NUM_23, GPIO_NUM_36, GPIO_NUM_39, GPIO_NUM_34, GPIO_NUM_35, GPIO_NUM_32, GPIO_NUM_33, GPIO_NUM_25, GPIO_NUM_26, GPIO_NUM_27, GPIO_NUM_14, GPIO_NUM_12, GPIO_NUM_13};
const gpio_num_t rows[] = {GPIO_NUM_21, GPIO_NUM_19, GPIO_NUM_18, GPIO_NUM_5, GPIO_NUM_17, GPIO_NUM_16, GPIO_NUM_4, GPIO_NUM_2};
const gpio_num_t cols[] = {GPIO_NUM_13, GPIO_NUM_12, GPIO_NUM_14, GPIO_NUM_27, GPIO_NUM_26, GPIO_NUM_25, GPIO_NUM_33, GPIO_NUM_32, GPIO_NUM_35, GPIO_NUM_34, GPIO_NUM_39, GPIO_NUM_36, GPIO_NUM_23, GPIO_NUM_22, GPIO_NUM_1, GPIO_NUM_3};

#define row_count 8
#define col_count 16

const uint8_t keymap[row_count][col_count] = {
{KC_NO, KC_NO, KC_ESC, KC_LGUI, KC_F4, KC_G, KC_F5, KC_H, KC_F6, KC_NO, KC_QUOT, KC_NO, KC_P0, KC_PDOT, KC_UP, KC_LALT},
{KC_NO, KC_LSFT, KC_TAB, KC_CAPS, KC_F3, KC_T, KC_BSPC, KC_Y, KC_RBRC, KC_F7, KC_LBRC, KC_P4, KC_P5, KC_P6, KC_NO, KC_NO},
{KC_LCTL, KC_NO, KC_GRV, KC_F1, KC_F2, KC_5, KC_F9, KC_6, KC_EQL, KC_F8, KC_MINS, KC_DEL, KC_INS, KC_PGUP, KC_HOME, KC_NO},
{KC_NO, KC_NO, KC_1, KC_2, KC_3, KC_4, KC_F10, KC_7, KC_8, KC_9, KC_0, KC_F11, KC_F12, KC_PGDN, KC_END, KC_PSCR},
{KC_NO, KC_NO, KC_Q, KC_W, KC_E, KC_R, KC_NO, KC_U, KC_I, KC_O, KC_P, KC_P7, KC_P8, KC_P9, KC_PPLS, KC_SCRL},
{KC_NO, KC_NO, KC_A, KC_S, KC_D, KC_F, KC_NO, KC_J, KC_K, KC_L, KC_SCLN, KC_P1, KC_P2, KC_P3, KC_PENT, KC_NO},
{KC_RCTL, KC_RSFT, KC_Z, KC_X, KC_C, KC_V, KC_ENT, KC_M, KC_COMM, KC_DOT, KC_BSLS, KC_NUM, KC_PSLS, KC_PAST, KC_PAUS, KC_NO},
{KC_NO, KC_NO, KC_NO, KC_NO, KC_NO, KC_B, KC_SPC, KC_N, KC_NO, KC_NO, KC_SLSH, KC_DOWN, KC_RGHT, KC_PMNS, KC_LEFT, KC_RALT},
};

typedef struct {
  uint8_t keycode;
  bool event_type;
} key_event_t;

// Timing
#define SCAN_INTERVAL_MS 8
#define DEBOUNCE_SCANS 3
// A full queue must never stall the scan task: matrix scanning is what
// produces key releases, so blocking here turns one late report into a stuck
// key. Drop the event instead and record it.
#define KEY_QUEUE_SEND_TIMEOUT_MS 20
#define IDLE_TIMEOUT_US      (5LL * 1000 * 1000)          // 5 seconds
#define DEEP_SLEEP_TIMEOUT_US (30LL * 60 * 1000 * 1000)   // 30 minutes

typedef struct {
  QueueHandle_t chan;
  bool key_state[row_count][col_count];
  uint8_t debounce[row_count][col_count];
} scan_ctx_t;

static SemaphoreHandle_t s_wake_sem;

static void IRAM_ATTR gpio_isr_handler(void *arg) {
  BaseType_t woken = pdFALSE;
  xSemaphoreGiveFromISR(s_wake_sem, &woken);
  if (woken) portYIELD_FROM_ISR();
}

// Arm a key press as the deep-sleep wake source.
//
// Two constraints the previous version ignored, both of which left the chip
// asleep with no way out but a power cycle:
//
//   * ext1 accepts RTC pads only. esp_sleep_enable_ext1_wakeup() walks the
//     mask from GPIO0 up and bails with ESP_ERR_INVALID_ARG on the first
//     non-RTC pin, after having already cleared any previous ext1 config.
//     cols[] starts at GPIO1, so the whole-matrix mask armed nothing at all
//     and the return value was never checked.
//   * a pad driven with gpio_set_level() is released on entry to deep sleep.
//     Rows have to be held by the RTC domain to still be HIGH when a key is
//     pressed.
//
// Of this matrix only rows GPIO4/GPIO2 and cols GPIO12-14/25-27/32-36/39 are
// RTC pads, so deep sleep wakes on those keys (space, B, N, Z..M, enter, ...)
// and not on the rest. Returns false when nothing could be armed, in which
// case the caller must not sleep.
static bool arm_keypress_wakeup(void) {
  uint64_t col_mask = 0;
  for (int i = 0; i < col_count; i++) {
    if (rtc_gpio_is_valid_gpio(cols[i])) {
      col_mask |= (1ULL << cols[i]);
    }
  }
  if (col_mask == 0) {
    return false;
  }

  bool have_rtc_row = false;
  for (int i = 0; i < row_count; i++) {
    if (rtc_gpio_is_valid_gpio(rows[i])) {
      have_rtc_row = true;
      break;
    }
  }
  if (!have_rtc_row) {
    return false;
  }

  if (esp_sleep_enable_ext1_wakeup(col_mask, ESP_EXT1_WAKEUP_ANY_HIGH) != ESP_OK) {
    return false;
  }

  // Past the point of no return: only now touch the pads, so a failure above
  // never leaves rows latched HIGH against the running matrix scan.
  for (int i = 0; i < row_count; i++) {
    if (!rtc_gpio_is_valid_gpio(rows[i])) {
      continue;
    }
    rtc_gpio_init(rows[i]);
    rtc_gpio_set_direction(rows[i], RTC_GPIO_MODE_OUTPUT_ONLY);
    rtc_gpio_set_level(rows[i], 1);
    rtc_gpio_hold_en(rows[i]);
  }
  return true;
}

static void enter_deep_sleep(void) {
  if (!arm_keypress_wakeup()) {
    diag_log(DIAG_SLEEP_REFUSED, 0);
    return;
  }
  diag_log(DIAG_SLEEP_ENTER, 0);
  esp_deep_sleep_start();
}

static void enter_idle_mode(void) {
  // Drive all rows HIGH so any key press pulls a column HIGH
  for (int i = 0; i < row_count; i++) {
    gpio_set_level(rows[i], 1);
  }
  // Enable GPIO interrupt on column pins
  for (int i = 0; i < col_count; i++) {
    gpio_set_intr_type(cols[i], GPIO_INTR_HIGH_LEVEL);
    gpio_intr_enable(cols[i]);
  }
}

static void exit_idle_mode(void) {
  for (int i = 0; i < col_count; i++) {
    gpio_intr_disable(cols[i]);
  }
  for (int i = 0; i < row_count; i++) {
    gpio_set_level(rows[i], 0);
  }
}

void scan_matrix_task(void *arg) {
  scan_ctx_t *ctx = (scan_ctx_t *)arg;
  int64_t last_activity_us = esp_timer_get_time();

  while (1) {
    bool any_pressed = false;
    int row_press_count[row_count] = {0};
    int col_press_count[col_count] = {0};
    bool raw[row_count][col_count] = {0};

    for (int i = 0; i < row_count; i++) {
      gpio_set_level(rows[i], 1);
      esp_rom_delay_us(5);
      for (int y = 0; y < col_count; y++) {
        bool gpio_level = gpio_get_level(cols[y]);
        row_press_count[i] += gpio_level ? 1 : 0;
        col_press_count[y] += gpio_level ? 1 : 0;
        raw[i][y] = gpio_level;
        if (gpio_level) any_pressed = true;
      }
      gpio_set_level(rows[i], 0);
    }

    for (int i = 0; i < row_count; i++) {
      for (int y = 0; y < col_count; y++) {
        if (ctx->debounce[i][y] > 0) {
          ctx->debounce[i][y]--;
          continue;
        }
        // A press is ambiguous only if it shares a row and a column with
        // other pressed keys -- the diodeless-matrix rectangle. A key already
        // known to be down was resolved when it went down, so re-testing it
        // only serves to swallow its state changes; restrict the filter to
        // keys that are newly appearing.
        if (raw[i][y] && !ctx->key_state[i][y] &&
            (row_press_count[i] >= 2 && col_press_count[y] >= 2)) {
            continue;
        }
        if (raw[i][y] != ctx->key_state[i][y]) {
          ctx->key_state[i][y] = raw[i][y];
          ctx->debounce[i][y] = DEBOUNCE_SCANS;
          key_event_t key_event = {
            .keycode = keymap[i][y],
            .event_type = raw[i][y],
          };
          if (xQueueSend(ctx->chan, &key_event, pdMS_TO_TICKS(KEY_QUEUE_SEND_TIMEOUT_MS)) != pdTRUE) {
            diag_log(DIAG_EVENT_DROP, key_event.keycode);
          }
        }
      }
    }

    if (any_pressed) {
      last_activity_us = esp_timer_get_time();
    }

    int64_t idle_us = esp_timer_get_time() - last_activity_us;

    if (idle_us >= DEEP_SLEEP_TIMEOUT_US) {
      // Returns only when no wake source could be armed. Fall through to the
      // idle wait below rather than sleeping with no way to come back.
      enter_deep_sleep();
    }

    if (idle_us >= IDLE_TIMEOUT_US) {
      DBG_LOGI(TAG, "Idle, entering light sleep");
      xSemaphoreTake(s_wake_sem, 0);  // Clear any stale signal
      enter_idle_mode();

      // Block until key press or deep sleep timeout
      int64_t remaining_us = DEEP_SLEEP_TIMEOUT_US - idle_us;
      TickType_t wait_ticks = remaining_us > 0
                                  ? pdMS_TO_TICKS(remaining_us / 1000)
                                  : portMAX_DELAY;
      if (wait_ticks == 0) wait_ticks = 1;

      if (xSemaphoreTake(s_wake_sem, wait_ticks) == pdFALSE) {
        // Timed out with no key press — deep sleep
        enter_deep_sleep();
      }

      exit_idle_mode();
      last_activity_us = esp_timer_get_time();
      DBG_LOGI(TAG, "Woke from idle");
      continue;  // Scan immediately, don't waste 8ms on delay
    }

    vTaskDelay(pdMS_TO_TICKS(SCAN_INTERVAL_MS));
  }
}

// Chords handled on the keyboard instead of being forwarded to the host.
// Both control keys are held down, which no application binds, and the
// trigger key is swallowed so the host never sees a stray press.
static bool handle_chord(uint8_t keycode, bool pressed) {
  static bool lctl, rctl;
  static char dump[512];

  if (keycode == KC_LCTL) { lctl = pressed; return false; }
  if (keycode == KC_RCTL) { rctl = pressed; return false; }
  if (!pressed || !(lctl && rctl)) {
    return false;
  }

  switch (keycode) {
  case KC_D:
    diag_dump(dump, sizeof(dump));
    ble_hid_type_ascii(dump);
    return true;
  case KC_BSPC:
    ble_hid_clear_bonds();
    return true;
  default:
    return false;
  }
}

void send_keys_task(void *arg) {
  QueueHandle_t chan = (QueueHandle_t)arg;
  key_event_t key_event;
  while (1) {
    xQueueReceive(chan, &key_event, portMAX_DELAY);
    DBG_LOGI(TAG, "0x%02X %d", key_event.keycode, key_event.event_type);
    if (handle_chord(key_event.keycode, key_event.event_type)) {
      continue;
    }
    ble_hid_send_key(key_event.keycode, key_event.event_type);
  }
}


void app_main(void) {
  diag_init();
  diag_log(DIAG_BOOT, (int32_t)esp_reset_reason());
  if (esp_reset_reason() == ESP_RST_DEEPSLEEP) {
    diag_log(DIAG_WAKE, (int32_t)esp_sleep_get_wakeup_cause());
  }

  // Configure power management: 80 MHz max, 40 MHz idle.
  // light_sleep_enable stays false on purpose -- see power.md, the 32 kHz
  // crystal pads it would need are wired as matrix columns.
  esp_pm_config_t pm_config = {
    .max_freq_mhz = 80,
    .min_freq_mhz = 40,
    .light_sleep_enable = false,
  };
  ESP_ERROR_CHECK(esp_pm_configure(&pm_config));

  // A deep-sleep wake resumes here with the row pads still latched HIGH by
  // the RTC domain; release them or the matrix reads every key as pressed.
  for (int i = 0; i < row_count; i++) {
    if (rtc_gpio_is_valid_gpio(rows[i])) {
      rtc_gpio_hold_dis(rows[i]);
    }
  }

  // GPIO setup
  for (int i = 0; i < row_count; i++) {
    gpio_reset_pin(rows[i]);
    gpio_set_direction(rows[i], GPIO_MODE_OUTPUT);
    gpio_set_level(rows[i], 0);
  }
  for (int i = 0; i < col_count; i++) {
    gpio_reset_pin(cols[i]);
    gpio_set_direction(cols[i], GPIO_MODE_INPUT);
    gpio_set_pull_mode(cols[i], GPIO_PULLDOWN_ONLY);
  }

  // GPIO ISR for waking scan task from idle
  gpio_install_isr_service(0);
  for (int i = 0; i < col_count; i++) {
    gpio_isr_handler_add(cols[i], gpio_isr_handler, NULL);
    gpio_intr_disable(cols[i]);  // Only enabled during idle mode
  }

  s_wake_sem = xSemaphoreCreateBinary();

  ble_hid_init();

  // GPIO 1 (TX0) and GPIO 3 (RX0) are matrix columns — disable logging
  // so UART0 TX cannot toggle GPIO 1 during scanning.
  esp_log_level_set("*", ESP_LOG_NONE);

  static scan_ctx_t scan_ctx_main = {0};
  scan_ctx_main.chan = xQueueCreate(10, sizeof(key_event_t));

  xTaskCreate(scan_matrix_task, "scan", 2048, &scan_ctx_main, 5, NULL);
  xTaskCreate(send_keys_task, "send", 4096, scan_ctx_main.chan, 2, NULL);
}
