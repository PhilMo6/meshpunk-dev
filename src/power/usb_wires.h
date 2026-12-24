// usb_wires.h — what is on an ESP32-S3 board's USB data lines, with or
// without a computer on the other end. The T-Deck and the Heltec tell a cable
// by it (power_dev_external_power in their power_*.cpp): neither has a charger
// or VBUS signal at the chip.
//
// D- (GPIO19) is read with the pad's weak pull each way. A computer's 15K
// pull-downs hold it low. A charger ties it to D+, which the chip pulls up, or
// holds it at 2 V and more. With nothing connected it follows the pull. A
// charge-only cable looks like nothing connected, and a cable whose charger
// lost its power still looks like a cable: those two take the battery reading.
#pragma once

#include <Arduino.h>
#include <driver/gpio.h>
#include <soc/rtc_cntl_struct.h>          // which USB core has the port
#include <soc/usb_serial_jtag_struct.h>   // the level of a USB data line

enum UsbWires {
  WIRES_LOOSE,   // nothing connected, or a cable without data lines
  WIRES_CABLE,
  WIRES_BUSY,    // USB host or drive mode has the port: its own pulls hide the rest
};

// About 220 us. The pull (45K) is too weak for a computer to see.
static inline UsbWires usb_wires(void) {
  if (RTCCNTL.usb_conf.sw_hw_usb_phy_sel && RTCCNTL.usb_conf.sw_usb_phy_sel) return WIRES_BUSY;
  const gpio_num_t dm = GPIO_NUM_19;
  gpio_pulldown_en(dm);
  delayMicroseconds(100);
  gpio_pulldown_dis(dm);
  delayMicroseconds(20);
  const bool held_up = USB_SERIAL_JTAG.test.test_rx_dm;
  gpio_pullup_en(dm);
  delayMicroseconds(100);
  const bool held_down = !USB_SERIAL_JTAG.test.test_rx_dm;
  gpio_pullup_dis(dm);
  return held_up || held_down ? WIRES_CABLE : WIRES_LOOSE;
}
