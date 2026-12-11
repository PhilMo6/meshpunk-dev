#pragma once

#include "proto_slot.h"

// ── The BLE protocol slot ───────────────────────────────────────────────────
// The slot's description and host API (ble_slot.cpp): the saved choice is
// ble_protocol= in the settings file ("none" = Bluetooth off), its modules
// are <id>.bleproto.elf files under /meshpunk/ble_protos/<id>/ on the
// internal drive or the card, and a
// choice applies at once. The slot engine (proto_slot.h) does the rest.

// Register the slot. Call once in setup(), before the settings file is read.
ProtoSlot* ble_slot_register(void);
// The registered slot; NULL before ble_slot_register().
ProtoSlot* ble_slot(void);
