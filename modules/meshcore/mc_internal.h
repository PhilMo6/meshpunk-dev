#pragma once

// Package-internal host handle: set once in mc_init before any MeshCore code
// runs; the Arduino shim (mcshim.cpp) and every Mc* host-class implementation
// route through it. The shared services are under MCH->host (proto_abi.h's
// ProtoHost), the LoRa calls are MCH's own members (lora_proto_abi.h).

#include "lora_proto_abi.h"

extern const LoraHostApi* MCH;
