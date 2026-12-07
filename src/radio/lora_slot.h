#pragma once

#include "proto_slot.h"
#include "lora_proto_abi.h"

// ── The LoRa protocol slot ──────────────────────────────────────────────────
// The slot's description, its host API and its built-in "none" protocol
// (lora_slot.cpp). The saved choice is lora_protocol= in the settings file;
// a module is an <id>.loraproto.elf under /meshpunk/lora_protos/<id>/ on the
// internal drive or the card; the slot's protocol changes at a restart. The
// slot engine (proto_slot.h) does the rest.
//
// The built-in "none" parks the LoRa chip in its start(). The slot holds it
// whenever no protocol module runs: the saved choice "none", a boot that
// unpacks the data pack, and a choice that could not be loaded (the bell
// notice says why).

// Register the slot. Call once in setup(), before the settings file is read.
ProtoSlot* lora_slot_register(void);
// The registered slot; NULL before lora_slot_register().
ProtoSlot* lora_slot(void);

// The table of the protocol the slot holds, never NULL: the built-in none's
// table while no protocol module is held (also before proto_slot_select()).
const LoraProtoOps* lora_slot_ops(void);

// Offline protocol settings: read and write the cfg and notify files of a
// protocol that is NOT the active one, on the mesh storage (<prefix>/<id>/).
// The protocol checks every value again at its next boot. get returns the
// value length (0 = no value); set is atomic (tmp + rename) and keeps the
// keys it does not touch. The active protocol's settings go through its
// table (get_config / set_config), never through these.
int  lora_proto_offline_config_get(const char* id, const char* key,
                                   char* out, int out_sz);
bool lora_proto_offline_config_set(const char* id, const char* key,
                                   const char* val);
