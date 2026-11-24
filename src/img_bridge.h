#pragma once

// In-memory image buffers: Lua -> C++ (see img_bridge.cpp).
// Registers the _img_* binding family on the given Lua state.

#include <stdint.h>

struct lua_State;

void img_bridge_register(lua_State* L);

// The pixels of an open image: dsc is a handle _img_open or _img_scale gave
// Lua. Rows top to bottom, w * 2 bytes each, RGB565 low byte first. Valid
// until that image is closed. False when dsc is not an open image.
bool img_bridge_rgb565(const void* dsc, const uint16_t** px, uint32_t* w, uint32_t* h);
