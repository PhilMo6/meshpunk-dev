#pragma once

#include <stddef.h>

// Memory for protocol modules: a module's segments and the protocol's own
// heap (its host API's mem_alloc). Two pools (proto_pool.cpp):
//  - the shared pool, reserved once, very early in setup(): the slots whose
//    protocols switch while the Lua session runs (BLE, WiFi, the keyboard
//    radios);
//  - the LoRa block, which exists while the LoRa slot holds a module: made
//    for that module (its image plus the heap its package declares) and
//    freed as a whole at its unload.

// The shared pool.
void   proto_pool_init(void);
void*  proto_pool_alloc(size_t size);
void   proto_pool_free(void* p);
size_t proto_pool_free_bytes(void);
// The least the shared pool has had free since it was reserved: its heap's
// low-water mark.
size_t proto_pool_least_free_bytes(void);

// The LoRa block. create: one PSRAM block that can hold `bytes` of
// allocations; false (logged) when it cannot be made or one exists. destroy:
// logs what the block's heap still held and frees the block; nothing to do
// without one. alloc and free are the LoRa host API's mem_alloc and
// mem_free, and the segment allocator of the LoRa slot's module.
bool   proto_lora_block_create(size_t bytes);
void   proto_lora_block_destroy(void);
void*  proto_lora_alloc(size_t size);
void   proto_lora_free(void* p);
size_t proto_lora_free_bytes(void);
