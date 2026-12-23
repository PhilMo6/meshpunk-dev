// power_dev.h — per-device power/battery backend contract.
//
// One backend per build via the board define. Owns the peripheral power
// rail and the battery measurement path (divider ratio, ADC setup,
// averaging, or a PMU chip on boards that have one).

#pragma once

#include <stdint.h>

// Enable the board's peripheral power rail. Called EARLY in setup(), before
// any peripheral that needs the rail is touched.
void power_dev_init(void);

// Battery voltage in millivolts, or 0 on boards with no measurement path.
// Read only by src/power/battery.cpp's sampler, on the loop task: the rest
// of the firmware (the top bar, Lua's _get_battery_mv, the BLE companion)
// takes battery.cpp's last reading, so they never differ.
uint16_t power_dev_battery_mv(void);

// The battery's state of charge in percent from a fuel gauge, or -1 on a
// board without one (battery.cpp then reads the voltage on its discharge
// curve). T-Display P4: the BQ27220's StateOfCharge. Same task as above.
int power_dev_battery_soc(void);

// True while the board sees outside power (a charger or a USB cable), false
// on the cell alone. `mv` is the reading power_dev_battery_mv() just gave:
// battery.cpp's sampler calls this once per reading, on the same task as
// above. The function below says how the board tells.
bool power_dev_external_power(uint16_t mv);

// How this board tells outside power (_device_caps().outside_power):
//   "sensor"   a chip reports it. Wio L2: VBUS at the USB-C port while the
//              board is not sourcing it itself. T-Display P4: the gauge's
//              current is zero or positive.
//   "voltage"  the battery reading's level: a cable holds it above what the
//              cell gives without one. T-Deck: a fixed level. Heltec: a level
//              the board learns.
//   "learning" that level is not learned yet (Heltec): outside power is seen
//              only while a computer is on the USB port. A minute on a
//              computer teaches it, or a minute on a charger after a rise of
//              100 mV (a plug in below about 70 %).
// NULL when the board cannot tell (the chip did not answer at boot);
// power_dev_external_power() is false then.
const char* power_dev_external_power_kind(void);

// The battery reading a cable holds, on a board that learns it (Heltec); 0
// when it is not learned and on the other boards. main.cpp hands the stored
// one over before the first reading and stores it again when _unsaved() says
// it moved; _unsaved() is true once per move.
uint16_t power_dev_cable_level(void);
void     power_dev_cable_level_set(uint16_t mv);
bool     power_dev_cable_level_unsaved(void);

// Board tail of the power-off path: park board-specific peripherals/rails,
// arm the wake button (GPIO0 on the S3 boards, active LOW), enter deep sleep.
// Never returns; waking is a full reboot (reset reason ESP_RST_DEEPSLEEP).
// T-Display P4: its button (GPIO35) cannot wake deep sleep, so it light-
// sleeps with GPIO35 armed and restarts on a press (reset reason ESP_RST_SW).
// The device-neutral teardown (store flush, radio off, BLE/WiFi stop, SD
// unmount) is system_shutdown() in main.cpp and has already run.
// power_dev_init() must release this path's RTC holds on the wake boot.
void power_dev_shutdown(void);

// Standby (light sleep) rail hooks. enter() parks what the board can afford
// to lose while the radio keeps receiving; exit() restores it.
// T-Deck: no-ops — the radio lives on the switched V3V rail (GPIO10 keeps
// driving through light sleep), and the Plus GPS is on the always-on rail
// with no power control. Heltec: VGNSS rail off/on (GPS). T-Display P4: the
// touch controller held in reset, audio power off/on.
void power_dev_standby_enter(void);
void power_dev_standby_exit(void);

// Per-sleep standby wake hooks, called by standby_run() under MESH_LOCK
// around each esp_light_sleep_start(), after the shared code armed the BOOT
// button and (on boards wiring it to a GPIO, PIN_LORA_DIO1 >= 0) DIO1.
// `radio` = a radio is running and armed in RX. arm() returns false when a
// received packet is already signalled: that round does not sleep, so the
// mesh task drains it first. T-Display P4: DIO1 is an expander input, so
// arm() reads the expander's input ports (releasing its INT line) and arms
// INT (GPIO5) as a level-LOW wake; disarm() disarms it. Other boards:
// arm() returns true, both do nothing.
bool power_dev_standby_arm(bool radio);
void power_dev_standby_disarm(bool radio);

// USB host port power. usb_core calls begin() when host mode starts, tick()
// from its task loop while host mode runs, and end() when host mode stops.
// begin() returns true when the board will supply 5 V on its USB-C port to
// an attached device. Boards with no port power control return false and
// do nothing in tick()/end(). Wio L2: the AW35615 port controller detects
// the device and OTG_EN (expander P13) switches VBUS (power_wio_l2.cpp).
bool power_dev_usb_host_begin(void);
void power_dev_usb_host_tick(void);
void power_dev_usb_host_end(void);

// True when host mode will supply 5 V on the board's host port to an
// attached device (_device_caps().usb_power). Wio L2: the AW35615 answered
// at boot. T-Display P4: its USB-A socket is powered while a cable feeds the
// board (the gauge sees no discharge), so the answer can change at runtime.
bool power_dev_usb_port_power(void);
