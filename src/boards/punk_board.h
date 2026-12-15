// punk_board.h — the firmware's board object base.
//
// A mesh::MainBoard (lib/MeshCore/src/MeshCore.h) written in OUR tree: the
// firmware compiles no MeshCore board helper. The firmware reads three
// things from its board object: the battery voltage (firmware_batt_mv in
// main.cpp, handed to the LoRa protocol modules) and the two transmit hooks
// the radio HAL calls around every transmission (radio_hal_set_tx_hooks).
// A board with its own battery circuit or RF front end overrides them
// (punk_heltec_board.h, punk_tdeck_board.h, punk_wio_l2_board.h); a board
// without a class of its own uses this one as it is.

#pragma once

#include <Arduino.h>
#include <MeshCore.h>

class PunkBoard : public mesh::MainBoard {
public:
  void begin() {}

  // No battery reading at this level.
  uint16_t getBattMilliVolts() override { return 0; }

  const char* getManufacturerName() const override { return "Generic ESP32"; }

  void reboot() override { esp_restart(); }

  uint8_t getStartupReason() const override { return BD_STARTUP_NORMAL; }
};
