// battery.h — the battery level and the battery limits.
//
// One reading for the whole firmware: battery_tick() reads the board
// (power_dev.h) every BATT_SAMPLE_MS, on the loop task only (loop(), a
// running game's host_should_exit(), standby's wakes), and everything else
// takes the last reading: the top bar and Lua (_get_battery_mv), the BLE
// companion (firmware_batt_mv). The percent comes from the board's fuel
// gauge where it has one (T-Display P4), else from the voltage on a
// lithium cell's discharge curve; decisions use its average over the last
// minute, so a dip under load (WiFi sending, a game) moves it little.
//
// The limits, two percents saved with the firmware prefs:
//  - warn (5-50): reaching it posts "Battery low: N%" (notify_post: the bell
//    list, sound, blink) and offers the UI a toast (battery_take_warning);
//    again only after charging lifted the level BATT_REARM_PTS above it.
//  - power off (0-30, 0 = never; at least 5 under warn): at or under it for
//    BATT_HOLD_MS without outside power starts a BATT_COUNTDOWN_MS
//    countdown (BATT_COUNTDOWN; a running game is asked to quit, standby
//    ends); outside power, or the level BATT_CANCEL_PTS above it, ends it.
//    When it runs out the state is BATT_EMPTY: loop() powers off.
// Boards without a measurement (a reading of 0) report BATT_NONE and never
// warn or power off.

#pragma once

#include <stdint.h>

#define BATT_SAMPLE_MS     10000u   // between readings
#define BATT_WINDOW        6        // readings averaged (one minute)
#define BATT_HOLD_MS       60000u   // at or under power off this long first
#define BATT_COUNTDOWN_MS  60000u   // then the countdown
#define BATT_REARM_PTS     5        // the warning comes again this far above it
#define BATT_CANCEL_PTS    2        // this far above power off ends the countdown

#define BATT_WARN_MIN      5
#define BATT_WARN_MAX      50
#define BATT_OFF_MAX       30       // a charging cell reads above it: never locks a board out
#define BATT_GAP_MIN       5        // warn at least this far above power off

enum BattState {
  BATT_NONE = 0,     // no measurement on this board
  BATT_OK,           // no countdown
  BATT_COUNTDOWN,    // powering off when battery_countdown_left_ms() reaches 0
  BATT_EMPTY,        // the countdown ran out: power off now
};

// setup(), once the board's buses are up and before Lua starts: records the
// calling task (the loop task) as the one that reads the board, and takes
// the first reading.
void battery_begin(void);

// A reading when BATT_SAMPLE_MS passed since the last one, then the limits'
// state moved on. Any task may call; only the loop task reads the board.
void battery_tick(void);

enum BattState battery_state(void);
uint32_t battery_countdown_left_ms(void);

// The last reading: millivolts (0 = none yet or no measurement), the
// averaged percent (-1 = no measurement), outside power seen.
uint16_t battery_mv(void);
int      battery_pct(void);
bool     battery_external(void);

// True once after each warning, for the UI's toast.
bool battery_take_warning(void);

// The limits. battery_set_limits checks the ranges above and returns NULL,
// or what is wrong (nothing is changed then).
void        battery_limits(int* warn, int* off);
const char* battery_set_limits(int warn, int off);
