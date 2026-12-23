// power_heltec.cpp — Heltec V4-R8 power/battery backend (contract:
// power_dev.h).
//
// R8-SPECIFIC PIN MAP (WiFi_LoRa_32_V4R8.pdf pinout): the base-V4 sources
// put Vext on GPIO36 and an ADC gate on GPIO37 — both are octal-PSRAM pins
// on the S3R8 and touching them corrupts the PSRAM bus (hw-confirmed hard
// hang). On the R8: Vext_Ctrl = GPIO40 (shared with GNSS wake), VGNSS_Ctrl
// = GPIO42, and the battery divider (390K/100K -> GPIO1) has NO gate.
//
// Both rails switch through AO3401 P-channel FETs: gate LOW = conducting =
// rail ON. The hardware pull-ups on their control lines therefore park the
// rails OFF at reset — hw-confirmed by a boot where everything on Vext
// (LCD, touch, SD, GPS) was dark/silent until these drives landed.
//
// Radio + FEM are on the always-on rail (NOT Vext) — power-off must park
// them explicitly (FEM LDO enable on P_LORA_PA_POWER; the SX1262 itself is
// slept by the shared shutdown path before this backend runs).

#if defined(BOARD_HELTEC_V4)

#include <Arduino.h>
#include <driver/gpio.h>     // gpio_hold_en (standby pad holds)
#include <driver/rtc_io.h>
#include <driver/usb_serial_jtag.h>   // usb_serial_jtag_is_connected
#include <esp_sleep.h>
#include <esp_system.h>      // esp_reset_reason
#include <stdlib.h>          // abs
#include <string.h>          // memmove

#include "power_dev.h"
#include "../boards/punk_heltec_board.h"   // PunkHeltecBoard, board
#include "../boards/board_pins.h"   // PIN_BOOT_BTN
#include "../meshpunk_sync.h"   // SLog

#define HELTEC_VEXT_CTRL   40   // P-FET gate: LOW = Vext rail ON
#define HELTEC_VGNSS_CTRL  42   // P-FET gate: LOW = GNSS rail ON

void power_dev_init(void) {
  if (esp_reset_reason() == ESP_RST_DEEPSLEEP) {
    // Waking from power-off: release the RTC holds the shutdown path armed
    // (rails + FEM LDO + wake button) before re-driving anything. The FEM
    // pins get their own hold_dis in LoRaFEMControl::init().
    rtc_gpio_hold_dis((gpio_num_t)HELTEC_VEXT_CTRL);
    rtc_gpio_hold_dis((gpio_num_t)HELTEC_VGNSS_CTRL);
    rtc_gpio_hold_dis((gpio_num_t)P_LORA_PA_POWER);
    rtc_gpio_deinit((gpio_num_t)PIN_BOOT_BTN);
    pinMode(PIN_BOOT_BTN, INPUT_PULLUP);
  }

  // Rails ON (active LOW). Runs before the SD mount, display init and the
  // GPS baud probe — everything downstream needs these live. NEVER touch
  // GPIO26/33/35/36/37 on this board (in-package octal PSRAM lines).
  pinMode(HELTEC_VEXT_CTRL, OUTPUT);
  digitalWrite(HELTEC_VEXT_CTRL, LOW);
  pinMode(HELTEC_VGNSS_CTRL, OUTPUT);
  digitalWrite(HELTEC_VGNSS_CTRL, LOW);
  delay(50);   // rail settle before the first peripheral access
}

uint16_t power_dev_battery_mv(void) {
  return board.getBattMilliVolts();
}

// No fuel gauge.
int power_dev_battery_soc(void) { return -1; }

// No charger or VBUS signal reaches the ESP32-S3, but a cable holds the
// battery reading at one level, whatever the load and the charge, above what
// the cell gives without it: read on one board, 4067 to 4096 mV with a cable
// and 4032 mV at most without. Each board's ADC puts that level a few percent
// elsewhere, so the board learns its own (learn_cable_level) and main.cpp
// keeps it in firmware_prefs.
//
// Outside power is two readings in a row at most CABLE_BELOW_MV under that
// level, or a computer on the USB port.
#define CABLE_BELOW_MV  40
#define CABLE_RISE_MV   100    // a cable going in; a load change makes 69 mV at most
#define CABLE_DROP_MV   25     // the known level moves down by at most this at a time
#define CABLE_FLAT_MV   15     // readings this close together are one level
#define CABLE_MIN_MV    3990   // the charger's 4200 mV, read 5 % low ...
#define CABLE_MAX_MV    4410   // ... and 5 % high
#define CABLE_SAVE_MV   10     // stored again once it moved this far
#define CABLE_MINUTE    6      // readings in a minute (BATT_SAMPLE_MS)
#define CABLE_HIST      8

static uint16_t s_hist[CABLE_HIST];   // the last readings, the newest first
static int      s_hist_n  = 0;
static int      s_rise    = 0;        // readings left of the minute after a rise
static int      s_certain = 0;        // readings in a row with a cable in for certain
static bool     s_at      = false;    // the last reading was at the cable level
static int      s_same    = 0;        // readings in a row on that side of it
static uint16_t s_level   = 0;        // the cable level (0: not learned yet)
static uint16_t s_stored  = 0;        // the one firmware_prefs has
static bool     s_ext     = false;

// The lowest and the highest of the readings `from` to `to` - 1.
static void hist_range(int from, int to, uint16_t* lo, uint16_t* hi) {
  *lo = s_hist[from];
  *hi = s_hist[from];
  for (int i = from + 1; i < to; i++) {
    if (s_hist[i] < *lo) *lo = s_hist[i];
    if (s_hist[i] > *hi) *hi = s_hist[i];
  }
}

// A minute of readings on one level is the cable level: the first one, or one
// at most CABLE_DROP_MV under the known one, only with a cable in for certain
// (a computer, or a rise no load makes); a higher one whenever outside power
// is seen, since the cell alone never reads above the cable level.
static void learn_cable_level(void) {
  if (s_hist_n < CABLE_MINUTE) return;
  uint16_t lo, hi;
  hist_range(0, CABLE_MINUTE, &lo, &hi);
  if (hi - lo > CABLE_FLAT_MV || lo < CABLE_MIN_MV || hi > CABLE_MAX_MV) return;
  const uint16_t mid = (uint16_t)((lo + hi) / 2);
  const bool certain = s_certain >= CABLE_MINUTE && mid + CABLE_DROP_MV >= s_level;
  const bool higher  = s_level && s_ext && s_at && s_same >= CABLE_MINUTE && mid > s_level;
  if (certain || higher) s_level = mid;
}

bool power_dev_external_power(uint16_t mv) {
  if (mv == 0) return s_ext;
  memmove(&s_hist[1], &s_hist[0], (CABLE_HIST - 1) * sizeof(s_hist[0]));
  s_hist[0] = mv;
  if (s_hist_n < CABLE_HIST) s_hist_n++;

  // A rise: the two newest readings CABLE_RISE_MV above every one of the
  // minute before them. Its minute is certain, the first of the two included.
  bool rise = false;
  if (s_hist_n == CABLE_HIST) {
    uint16_t lo, hi, before_lo, before_hi;
    hist_range(0, 2, &lo, &hi);
    hist_range(2, CABLE_HIST, &before_lo, &before_hi);
    rise = lo >= before_hi + CABLE_RISE_MV;
  }
  if (rise) {
    s_rise = CABLE_MINUTE - 1;
    if (s_certain == 0) s_certain = 1;
  }
  const bool pc = usb_serial_jtag_is_connected();
  s_certain = (pc || s_rise > 0) ? s_certain + 1 : 0;
  if (s_rise > 0) s_rise--;

  const bool at = s_level && mv + CABLE_BELOW_MV >= s_level;
  s_same = at == s_at ? s_same + 1 : 1;
  s_at = at;
  if (pc)               s_ext = true;
  else if (s_same >= 2) s_ext = at;

  learn_cable_level();
  return s_ext;
}

const char* power_dev_external_power_kind(void) { return s_level ? "voltage" : "learning"; }

uint16_t power_dev_cable_level(void) { return s_level; }

void power_dev_cable_level_set(uint16_t mv) {
  if (mv < CABLE_MIN_MV || mv > CABLE_MAX_MV) return;
  s_level = mv;
  s_stored = mv;
}

bool power_dev_cable_level_unsaved(void) {
  if (abs((int)s_level - (int)s_stored) < CABLE_SAVE_MV) return false;
  SLog.printf("[PWR] battery reading with a cable in: %u mV (was %u)\n", (unsigned)s_level,
              (unsigned)s_stored);
  s_stored = s_level;
  return true;
}

void power_dev_shutdown(void) {
  // FEM off: PA enables low, then the FEM LDO itself, held through sleep.
  // (wadamesh leaves the LDO enable floating here — indeterminate; we don't.)
  board.fem.setSleepModeEnable();
  digitalWrite(P_LORA_PA_POWER, LOW);
  rtc_gpio_hold_en((gpio_num_t)P_LORA_PA_POWER);

  // Rails OFF (drive the P-FET gates HIGH and hold; the pull-ups would park
  // them anyway, but a held level doesn't depend on it).
  digitalWrite(HELTEC_VEXT_CTRL, HIGH);
  rtc_gpio_hold_en((gpio_num_t)HELTEC_VEXT_CTRL);
  digitalWrite(HELTEC_VGNSS_CTRL, HIGH);
  rtc_gpio_hold_en((gpio_num_t)HELTEC_VGNSS_CTRL);

  // Wake: USER button (GPIO0, active LOW) — same recipe as the T-Deck; the
  // RTC-domain pull-up must persist or the pad floats LOW and instantly
  // re-wakes.
  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
  rtc_gpio_init((gpio_num_t)PIN_BOOT_BTN);
  rtc_gpio_set_direction((gpio_num_t)PIN_BOOT_BTN, RTC_GPIO_MODE_INPUT_ONLY);
  rtc_gpio_pullup_en((gpio_num_t)PIN_BOOT_BTN);
  rtc_gpio_pulldown_dis((gpio_num_t)PIN_BOOT_BTN);
  esp_sleep_enable_ext0_wakeup((gpio_num_t)PIN_BOOT_BTN, 0);

  esp_deep_sleep_start();   // never returns; a press reboots
}

// Standby keeps Vext (LCD sleeping, SD idle — no remount dance on exit) and
// cuts only the GNSS rail. The L76K cold-boots back to its factory 9600
// NMEA on exit, which is the rate the firmware's baud probe locked at boot;
// gps_notify_wake() then starts a fresh sync cycle.
//
// Only the FEM LDO pin (GPIO7, an RTC pad) is held across light sleep —
// RTC-domain holds are the trustworthy mechanism (the deep-sleep shutdown
// uses them). Vext (40) and VGNSS (42) are DIGITAL-only pads and are
// deliberately NOT held: the T-Deck's backlight pin proved that digital pad
// holds release unreliably after light-sleep cycles, leaving the pad
// latched through the exit's writes (here that would strand the GPS rail
// off until reboot).
//
// Light sleep switches every pad to its sleep configuration, which this
// build makes "output off, no pull" for all of them (sdkconfig
// CONFIG_ESP_SLEEP_GPIO_RESET_WORKAROUND: esp_sleep_config_gpio_isolate at
// startup). A pad taken out of that switching (gpio_sleep_sel_dis) keeps its
// runtime configuration and its driven level instead. That is done here for
// the two rail gates and the FEM's mode pins: the rail gates have hardware
// pull-ups that switch their rail off when the pad stops driving (Vext
// feeds the LCD and the card), and the FEM's pins select its receive mode.
// The mesh task still drives the FEM pins on every TX in the awake windows.
void power_dev_standby_enter(void) {
  digitalWrite(HELTEC_VGNSS_CTRL, HIGH);         // GPS rail off for the standby
  gpio_hold_en((gpio_num_t)P_LORA_PA_POWER);     // HIGH: FEM LDO stays up (RX path)
  gpio_sleep_sel_dis((gpio_num_t)HELTEC_VEXT_CTRL);
  gpio_sleep_sel_dis((gpio_num_t)HELTEC_VGNSS_CTRL);
  if (board.fem.getFEMType() == KCT8103L_PA) {
    gpio_sleep_sel_dis((gpio_num_t)P_LORA_KCT8103L_PA_CSD);
    gpio_sleep_sel_dis((gpio_num_t)P_LORA_KCT8103L_PA_CTX);
  } else if (board.fem.getFEMType() == GC1109_PA) {
    gpio_sleep_sel_dis((gpio_num_t)P_LORA_GC1109_PA_EN);
    gpio_sleep_sel_dis((gpio_num_t)P_LORA_GC1109_PA_TX_EN);
  }
}

void power_dev_standby_exit(void) {
  gpio_hold_dis((gpio_num_t)P_LORA_PA_POWER);
  pinMode(HELTEC_VEXT_CTRL, OUTPUT);             // re-latch pad config after sleep
  pinMode(HELTEC_VGNSS_CTRL, OUTPUT);
  digitalWrite(HELTEC_VEXT_CTRL, LOW);
  digitalWrite(HELTEC_VGNSS_CTRL, LOW);
  digitalWrite(P_LORA_PA_POWER, HIGH);
}

// DIO1 is a GPIO here: the shared standby code arms it.
bool power_dev_standby_arm(bool radio) { (void)radio; return true; }
void power_dev_standby_disarm(bool radio) { (void)radio; }

// USB host port power: no port power control on this board.
bool power_dev_usb_host_begin(void) { return false; }
void power_dev_usb_host_tick(void) {}
void power_dev_usb_host_end(void) {}
bool power_dev_usb_port_power(void) { return false; }

#endif // BOARD_HELTEC_V4
