// battery.cpp — the battery level and the battery limits (battery.h).

#include "battery.h"
#include "power_dev.h"
#include "../meshpunk_sync.h"   // SLog
#include "../notify.h"          // notify_post

#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <stdio.h>

// A lithium cell's discharge curve under a light load: millivolts to
// percent, straight lines between the points.
static const uint16_t kCurveMv[]  = { 4200, 4150, 4110, 4080, 4020, 3980, 3950,
                                      3910, 3870, 3850, 3840, 3820, 3800, 3790,
                                      3770, 3750, 3730, 3710, 3690, 3610, 3270 };
static const uint8_t  kCurvePct[] = {  100,   95,   90,   85,   80,   75,   70,
                                         65,   60,   55,   50,   45,   40,   35,
                                         30,   25,   20,   15,   10,    5,    0 };
#define CURVE_N (sizeof(kCurveMv) / sizeof(kCurveMv[0]))
static_assert(sizeof(kCurveMv) / sizeof(kCurveMv[0]) == sizeof(kCurvePct),
              "one percent per curve point");

static TaskHandle_t s_task = nullptr;   // battery_begin's: the loop task

// The last reading (read by any task) and the readings averaged.
static volatile uint16_t s_mv  = 0;
static volatile int      s_pct = -1;
static volatile bool     s_ext = false;
static int      s_win[BATT_WINDOW];
static int      s_win_n = 0, s_win_i = 0;
static bool     s_sampled = false;
static uint32_t s_last_ms = 0;

// The limits and their state (the loop task's).
static int      s_warn = 15;
static int      s_off  = 5;
static bool     s_warn_armed = true;
static volatile bool     s_warn_new = false;
static uint32_t          s_below_ms = 0;   // at or under power off since (0: not)
static volatile uint32_t s_end_ms   = 0;   // the countdown's end (0: none)

static int pct_from_mv(uint16_t mv) {
  if (mv >= kCurveMv[0]) return 100;
  for (size_t i = 1; i < CURVE_N; i++) {
    if (mv >= kCurveMv[i]) {
      const int span = kCurveMv[i - 1] - kCurveMv[i];
      return kCurvePct[i] + (kCurvePct[i - 1] - kCurvePct[i]) * (mv - kCurveMv[i]) / span;
    }
  }
  return 0;
}

static void sample(void) {
  const uint16_t mv  = power_dev_battery_mv();
  const int      soc = power_dev_battery_soc();
  s_ext = power_dev_external_power(mv);
  s_mv  = mv;
  if (mv == 0 && soc < 0) { s_pct = -1; return; }
  s_win[s_win_i] = soc >= 0 ? soc : pct_from_mv(mv);
  s_win_i = (s_win_i + 1) % BATT_WINDOW;
  if (s_win_n < BATT_WINDOW) s_win_n++;
  int sum = 0;
  for (int i = 0; i < s_win_n; i++) sum += s_win[i];
  s_pct = (sum + s_win_n / 2) / s_win_n;
}

// The limits' state after a reading (battery.h).
static void step(uint32_t now) {
  const int pct = s_pct;
  if (pct < 0) {
    s_below_ms = 0;
    s_end_ms   = 0;
    return;
  }
  if (s_warn_armed && pct <= s_warn && !s_ext) {
    s_warn_armed = false;
    char t[40];
    snprintf(t, sizeof(t), "Battery low: %d%%", pct);
    notify_post(t);
    s_warn_new = true;
    SLog.printf("[BATT] %s (%u mV)\n", t, (unsigned)s_mv);
  } else if (!s_warn_armed && pct >= s_warn + BATT_REARM_PTS) {
    s_warn_armed = true;
  }

  const bool low = s_off > 0 && pct <= s_off && !s_ext;
  if (!low) s_below_ms = 0;
  else if (!s_below_ms) s_below_ms = now ? now : 1;
  if (!s_end_ms) {
    if (low && now - s_below_ms >= BATT_HOLD_MS) {
      const uint32_t end = now + BATT_COUNTDOWN_MS;
      s_end_ms = end ? end : 1;
      char t[48];
      snprintf(t, sizeof(t), "Battery %d%%: powering off", pct);
      notify_post(t);
      SLog.printf("[BATT] %d%% (%u mV) for %u s: power off in %u s\n", pct, (unsigned)s_mv,
                  (unsigned)(BATT_HOLD_MS / 1000), (unsigned)(BATT_COUNTDOWN_MS / 1000));
    }
  } else if (s_ext || s_off == 0 || pct >= s_off + BATT_CANCEL_PTS) {
    s_end_ms = 0;
    SLog.printf("[BATT] power off cancelled: %s (%d%%)\n",
                s_ext ? "outside power" : s_off == 0 ? "power off set to never" : "the level rose",
                pct);
  }
}

void battery_begin(void) {
  s_task = xTaskGetCurrentTaskHandle();
  battery_tick();   // the first reading
}

void battery_tick(void) {
  if (!s_task || xTaskGetCurrentTaskHandle() != s_task) return;
  const uint32_t now = millis();
  if (s_sampled && now - s_last_ms < BATT_SAMPLE_MS) return;
  s_sampled = true;
  s_last_ms = now;
  sample();
  step(now);
}

enum BattState battery_state(void) {
  if (s_pct < 0) return BATT_NONE;
  const uint32_t end = s_end_ms;
  if (!end) return BATT_OK;
  return (int32_t)(millis() - end) >= 0 ? BATT_EMPTY : BATT_COUNTDOWN;
}

uint32_t battery_countdown_left_ms(void) {
  const uint32_t end = s_end_ms;
  if (!end) return 0;
  const int32_t left = (int32_t)(end - millis());
  return left > 0 ? (uint32_t)left : 0;
}

uint16_t battery_mv(void)       { return s_mv; }
int      battery_pct(void)      { return s_pct; }
bool     battery_external(void) { return s_ext; }

bool battery_take_warning(void) {
  if (!s_warn_new) return false;
  s_warn_new = false;
  return true;
}

void battery_limits(int* warn, int* off) {
  if (warn) *warn = s_warn;
  if (off)  *off  = s_off;
}

const char* battery_set_limits(int warn, int off) {
  static char why[64];
  if (warn < BATT_WARN_MIN || warn > BATT_WARN_MAX) {
    snprintf(why, sizeof(why), "warn is %d to %d%%", BATT_WARN_MIN, BATT_WARN_MAX);
    return why;
  }
  if (off < 0 || off > BATT_OFF_MAX) {
    snprintf(why, sizeof(why), "power off is 0 to %d%% (0 = never)", BATT_OFF_MAX);
    return why;
  }
  if (off > 0 && warn < off + BATT_GAP_MIN) {
    snprintf(why, sizeof(why), "warn must be at least %d%% above power off", BATT_GAP_MIN);
    return why;
  }
  s_warn = warn;
  s_off  = off;
  s_warn_armed = true;   // a new warn level warns afresh
  return nullptr;
}
