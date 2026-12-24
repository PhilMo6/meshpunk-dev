// power_tdeck.cpp — T-Deck power/battery backend (contract: power_dev.h).
//
// Peripheral power rail on BOARD_POWERON, battery on a 1:2 divider read by
// the ESP32-S3 ADC (PIN_BAT_ADC, boards/board_pins.h). The averaging and
// scaling are MeshCore's ESP32Board::getBattMilliVolts(); the board object
// in main.cpp (boards/punk_tdeck_board.h) reports this function's number to
// MeshCore and the protocol modules.
//
// Power tree (LilyGo schematic, decoded 2026-08-18): BOARD_POWERON (GPIO10)
// drives a diode-OR into an NPN+PMOS latch that switches the V3V rail
// (radio, keyboard MCU, LCD, SD, codec, trackball). A 100K pulldown on the
// latch parks V3V OFF when GPIO10 stops driving. The other OR input is
// TP_EN, a touch-pulse charge-hold from the GT911's INT line — putting the
// GT911 to sleep (input_dev_shutdown_prepare) disarms it. VDD3V3 (ESP, GPS
// port, GT911, charger) is resistor-strapped on and cannot be software-cut.

#if defined(BOARD_TDECK)

#include <Arduino.h>
#include <driver/gpio.h>     // gpio_hold_en (standby pad holds)
#include <driver/rtc_io.h>
#include <driver/usb_serial_jtag.h>   // usb_serial_jtag_is_connected
#include <esp_sleep.h>
#include <esp_system.h>      // esp_reset_reason

#include "power_dev.h"
#include "usb_wires.h"
#include "../utilities.h"   // BOARD_POWERON, BOARD_BOOT_PIN
#include "../boards/board_pins.h"   // PIN_BAT_ADC

void power_dev_init(void) {
  // GPIO10's hold is released at every boot, or the pinMode/digitalWrite
  // below (and the next power-off's LOW) do nothing against a frozen pad.
  // Power-off holds it LOW (power_dev_shutdown) and standby holds it HIGH
  // (power_dev_standby_enter); a hold stays through every reset that keeps
  // the RTC domain (software, USB, watchdog), so a restart in the middle of
  // a standby leaves it held.
  rtc_gpio_hold_dis((gpio_num_t)BOARD_POWERON);
  if (esp_reset_reason() == ESP_RST_DEEPSLEEP) {
    // Waking from power-off: release the RTC routing the shutdown path
    // armed, or input_dev_preinit's GPIO0 pull does nothing.
    rtc_gpio_deinit((gpio_num_t)BOARD_POWERON);
    rtc_gpio_deinit((gpio_num_t)BOARD_BOOT_PIN);
    // input_dev_preinit() already ran with GPIO0 possibly still RTC-routed;
    // re-assert its digital config now that the pad is released.
    pinMode(BOARD_BOOT_PIN, INPUT_PULLUP);
  }

  // The board peripheral power control pin needs to be set to HIGH when using
  // the peripheral
  pinMode(BOARD_POWERON, OUTPUT);
  digitalWrite(BOARD_POWERON, HIGH);
}

uint16_t power_dev_battery_mv(void) {
  analogReadResolution(12);

  uint32_t raw = 0;
  for (int i = 0; i < 4; i++) {
    raw += analogReadMilliVolts(PIN_BAT_ADC);
  }
  raw = raw / 4;

  return (uint16_t)(2 * raw);   // 1:2 divider
}

// No fuel gauge.
int power_dev_battery_soc(void) { return -1; }

// No charger or VBUS signal reaches the ESP32-S3. Two things tell a cable:
//
// The battery reading. A USB cable lifts the battery divider's node: 4340 to
// 4654 mV read with a cable in on one board, against the 4200 mV a lithium
// cell gives at most. It tells at once, both ways, on a board that reads
// true; one that reads 2 % high takes a full cell for a cable.
//
// The USB data lines (usb_wires.h), whatever the reading: a cable that has
// them is out once they were loose for two readings, and in once they showed
// it for two. While they show the cable, a reading back at the cell's level
// (its charger lost power, or a dip under load) counts the second time.
#define TDECK_USB_MV 4250

static bool     s_ext       = false;        // outside power
static bool     s_wired     = false;        // the cable that is in has data lines
static bool     s_lifted    = false;        // the reading was lifted since it went in
static bool     s_low       = false;        // the last reading was not lifted
static bool     s_wires_off = false;        // power went with the cable in: the lines count
                                            // again once they were loose
static bool     s_high_off  = false;        // the cable went with the reading still lifted:
                                            // that counts again once it was not
static UsbWires s_wires     = WIRES_LOOSE;  // the data lines at the last reading

bool power_dev_external_power(uint16_t mv) {
  if (mv == 0) return s_ext;
  const bool     pc    = usb_serial_jtag_is_connected();
  const UsbWires wires = pc ? WIRES_CABLE : usb_wires();
  const bool     twice = wires == s_wires;
  const bool     high  = mv >= TDECK_USB_MV;
  if (wires == WIRES_LOOSE) s_wires_off = false;
  if (!high)                s_high_off  = false;

  if (!s_ext) {
    s_ext    = pc || (high && !s_high_off) || (wires == WIRES_CABLE && twice && !s_wires_off);
    s_wired  = false;
    s_lifted = false;
  } else if (!pc) {
    const bool loose = s_wired && wires == WIRES_LOOSE && twice;
    const bool fell  = s_lifted && !high && (wires == WIRES_LOOSE || s_low);
    if (loose || fell) {
      s_ext       = false;
      s_wires_off = wires == WIRES_CABLE;
      s_high_off  = high;
    }
  }
  if (s_ext && wires == WIRES_CABLE) s_wired = true;
  if (s_ext && high)                 s_lifted = true;
  s_wires = wires;
  s_low   = !high;
  return s_ext;
}

const char* power_dev_external_power_kind(void) { return "voltage"; }

// The level is fixed (TDECK_USB_MV): nothing to learn or store.
uint16_t power_dev_cable_level(void)            { return 0; }
void     power_dev_cable_level_set(uint16_t mv) { (void)mv; }
bool     power_dev_cable_level_unsaved(void)    { return false; }

void power_dev_shutdown(void) {
  // Kill the V3V rail deterministically: drive the latch input LOW and hold
  // it through deep sleep (an undriven pad would also park the rail off via
  // the latch's pulldown, but a held LOW doesn't depend on it).
  digitalWrite(BOARD_POWERON, LOW);
  rtc_gpio_hold_en((gpio_num_t)BOARD_POWERON);

  // Wake: trackball click (GPIO0, active LOW). The pad's normal pull-up dies
  // in deep sleep; the RTC-domain pull-up persists. Without it the pad
  // floats LOW and the ext0 wake fires the instant we sleep.
  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
  rtc_gpio_init((gpio_num_t)BOARD_BOOT_PIN);
  rtc_gpio_set_direction((gpio_num_t)BOARD_BOOT_PIN, RTC_GPIO_MODE_INPUT_ONLY);
  rtc_gpio_pullup_en((gpio_num_t)BOARD_BOOT_PIN);
  rtc_gpio_pulldown_dis((gpio_num_t)BOARD_BOOT_PIN);
  esp_sleep_enable_ext0_wakeup((gpio_num_t)BOARD_BOOT_PIN, 0);

  esp_deep_sleep_start();   // never returns; a click reboots
}

// The radio lives on V3V, so standby's light sleep must keep GPIO10 driving
// HIGH. Output levels normally persist through light sleep; the RTC-domain
// pad hold makes that independent of any sleep-mode pad switching (GPIO10
// is an RTC pad — the same hold mechanism the deep-sleep shutdown uses).
// The backlight pulse line (GPIO42) is deliberately NOT held: it is a
// digital-only pad whose separate hold hardware released unreliably after
// light-sleep cycles, leaving the pad latched LOW through the exit's
// backlight re-init (intermittent dark screen on an otherwise awake
// device). Float noise on it during sleep is harmless — the exit path runs
// display_dev_backlight_reset(), which forces the chip through a full
// shutdown regardless. The Plus GPS sits on the always-on rail with no
// power control — nothing to park for it.
void power_dev_standby_enter(void) {
  gpio_hold_en((gpio_num_t)BOARD_POWERON);   // V3V stays up (radio RX)
}

void power_dev_standby_exit(void) {
  gpio_hold_dis((gpio_num_t)BOARD_POWERON);
  digitalWrite(BOARD_POWERON, HIGH);
}

// DIO1 is a GPIO here: the shared standby code arms it.
bool power_dev_standby_arm(bool radio) { (void)radio; return true; }
void power_dev_standby_disarm(bool radio) { (void)radio; }

// USB host port power: no port power control on this board.
bool power_dev_usb_host_begin(void) { return false; }
void power_dev_usb_host_tick(void) {}
void power_dev_usb_host_end(void) {}
bool power_dev_usb_port_power(void) { return false; }

#endif // BOARD_TDECK
