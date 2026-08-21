// SPDX-License-Identifier: MIT
#include "diag.h"

#include <stdio.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_timer.h"

// Bump when the record layout changes, so a stale log from older firmware is
// discarded instead of being rendered as nonsense.
#define DIAG_MAGIC 0x64626B31u  // "dbk1"
#define DIAG_SLOTS 24

typedef struct {
  uint32_t sec;
  int32_t arg;
  uint16_t code;
} diag_ev_t;

// RTC slow memory is kept across deep sleep and software reset and lost on a
// power cycle, which is exactly the lifetime wanted here: a dump always
// describes the current power-on session, which is the one being asked about.
RTC_NOINIT_ATTR static struct {
  uint32_t magic;
  uint32_t count;  // total ever logged; the ring keeps the last DIAG_SLOTS
  diag_ev_t ev[DIAG_SLOTS];
} s_diag;

void diag_init(void) {
  if (s_diag.magic != DIAG_MAGIC) {
    memset(&s_diag, 0, sizeof(s_diag));
    s_diag.magic = DIAG_MAGIC;
  }
}

void diag_log(diag_code_t code, int32_t arg) {
  diag_ev_t *e = &s_diag.ev[s_diag.count % DIAG_SLOTS];
  e->sec = (uint32_t)(esp_timer_get_time() / 1000000);
  e->arg = arg;
  e->code = (uint16_t)code;
  s_diag.count++;
}

size_t diag_dump(char *buf, size_t cap) {
  if (cap == 0) {
    return 0;
  }

  uint32_t total = s_diag.count;
  uint32_t shown = total < DIAG_SLOTS ? total : DIAG_SLOTS;

  int w = snprintf(buf, cap, "diag %u of %u\n", (unsigned)shown, (unsigned)total);
  size_t n = (w < 0 || (size_t)w >= cap) ? cap - 1 : (size_t)w;

  for (uint32_t i = total - shown; i < total; i++) {
    const diag_ev_t *e = &s_diag.ev[i % DIAG_SLOTS];
    w = snprintf(buf + n, cap - n, "%us c%u a%d\n", (unsigned)e->sec,
                 (unsigned)e->code, (int)e->arg);
    if (w < 0 || (size_t)w >= cap - n) {
      break;  // out of room; keep whatever already fits
    }
    n += (size_t)w;
  }

  buf[n] = '\0';
  return n;
}
