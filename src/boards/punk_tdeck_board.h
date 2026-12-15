// punk_tdeck_board.h — board object for the LilyGo T-Deck.
//
// The battery read returns the power backend's, keeping one battery number
// for the UI, Lua, the BLE companion and the protocol modules
// (firmware_batt_mv in main.cpp).

#pragma once

#if defined(BOARD_TDECK)

#include "punk_board.h"
#include "../power/power_dev.h"

class PunkTDeckBoard : public PunkBoard {
public:
  uint16_t getBattMilliVolts() override { return power_dev_battery_mv(); }
};

#endif // BOARD_TDECK
