#pragma once

#if defined(BOARD_TDISPLAY_P4)

#include "proto_slot.h"

// ── The keyboard radios' protocol slots (T-Display P4) ──────────────────────
// One slot per radio chip of the keyboard's T-MixRF module
// (kbd_chips_tdisplay_p4.h), described in kbd_slots_tdisplay_p4.cpp:
//   slot "cc1101": the saved choice is cc1101_protocol= in the settings
//     file, its modules are <id>.cc1101proto<ELF_ARCH_EXT> files under
//     L:/meshpunk/cc1101_protos/<id>/;
//   slot "nrf24": nrf24_protocol=, <id>.nrf24proto<ELF_ARCH_EXT> under
//     L:/meshpunk/nrf24_protos/<id>/;
//   slot "nfc": nfc_protocol=, <id>.nfcproto<ELF_ARCH_EXT> under
//     L:/meshpunk/nfc_protos/<id>/.
// "none" (the default) leaves a slot empty; a choice applies at once. A
// slot's chip is present when it answered the boot probe
// (kbd_<chip>_present); a slot whose chip did not answer takes no choice but
// "none" ("chip not found"). The host APIs are kbd_proto_abi.h's. The slot
// engine (proto_slot.h) does the rest. The slots are registered on every
// T-Display P4, with or without a keyboard: registration comes before the
// settings file is read, which comes before the keyboard probe.

// Register the three slots, in the order cc1101, nrf24, nfc. Call once in
// setup(), before the settings file is read.
void kbd_slots_register(void);
// The registered slots; NULL before kbd_slots_register().
ProtoSlot* kbd_cc1101_slot(void);
ProtoSlot* kbd_nrf24_slot(void);
ProtoSlot* kbd_nfc_slot(void);

#endif // BOARD_TDISPLAY_P4
