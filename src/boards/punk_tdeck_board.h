// punk_tdeck_board.h — MeshCore board object for the LilyGo T-Deck.
//
// Subclasses MeshCore's ESP32Board in OUR tree (lib/MeshCore stays
// pristine), like PunkWioL2Board. ESP32Board reads the battery only when the
// build defines PIN_VBAT_READ, and then its begin() also calls
// adcAttachPin(), which Arduino 3 does not have; the IDF 5 build leaves
// PIN_VBAT_READ out. The MeshCore-facing read returns the power backend's
// instead, keeping one battery number for the UI, Lua, the BLE companion and
// the protocol modules (firmware_batt_mv in main.cpp).

#pragma once

#if defined(BOARD_TDECK)

#include <Arduino.h>
#include <helpers/ESP32Board.h>
#include "../power/power_dev.h"

class PunkTDeckBoard : public ESP32Board {
public:
  uint16_t getBattMilliVolts() override { return power_dev_battery_mv(); }
};

#endif // BOARD_TDECK
