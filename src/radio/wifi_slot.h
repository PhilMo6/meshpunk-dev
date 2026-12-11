#pragma once

#include "proto_slot.h"

// ── The WiFi protocol slot ──────────────────────────────────────────────────
// The slot's description and host API (wifi_slot.cpp): the saved choice is
// wifi_protocol= in the settings file, its built-in protocol is "station"
// (wifi_station.h: joins saved networks), "none" is the empty slot (the
// radio stays off, station's stop() turned it off), its modules are
// <id>.wifiproto.elf files under /meshpunk/wifi_protos/<id>/ on the internal
// drive or the card, and a choice
// applies at once. The row sets unlocked_startstop: a WiFi start blocks for
// seconds on the T-Display P4 while its C6 re-initialises, and the mesh task
// does not wait for it. The slot engine (proto_slot.h) does the rest.

// Register the slot. Call once in setup(), before the settings file is read.
ProtoSlot* wifi_slot_register(void);
// The registered slot; NULL before wifi_slot_register().
ProtoSlot* wifi_slot(void);
