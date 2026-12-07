#pragma once

// ── spectrum: what the spectrum protocols share ─────────────────────────────
// One protocol per protocol slot, each with the id "spectrum" (README.md).
// Each binds four Lua globals through its host API's lua_bind:
// _spec_<slot>_info(), _spec_<slot>_start{...}, _spec_<slot>_read() and
// _spec_<slot>_stop(). The engine calls a binding on the Lua task with the
// mesh lock held, inside a protected call (proto_abi.h); loop() runs on the
// mesh task with the same lock held, so a binding and loop() never overlap.
// The bindings copy state and touch no chip: the measuring is loop()'s.
//
// The Lua API calls resolve through proto_exports[] (src/elf_host.cpp).
// lib/lua/luaconf.h sets LUA_32BITS: lua_Integer is a 32-bit int and
// lua_Number a float.

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "proto_abi.h"

extern "C" {
#include <lua.h>
#include <lauxlib.h>
}

// The id of every spectrum protocol: the name of its install folder.
#define SPECTRUM_ID   "spectrum"
#define SPECTRUM_NAME "Spectrum"

// A level byte: round(-2 * dBm) clamped to 0..254 (0 = 0 dBm or above, 254 =
// -127 dBm or below); SP_NO_READING where a bin has no reading.
#define SP_NO_READING 255
static inline uint8_t sp_level(float dbm) {
    if (!(dbm < 0.0f)) return 0;
    const float v = -2.0f * dbm + 0.5f;
    return v >= 254.0f ? 254 : (uint8_t)v;
}

// A frequency kept in kHz, as MHz. The division is correctly rounded, so a
// whole number of MHz comes out exact (a multiplication by 0.001f does not).
static inline float sp_mhz(int32_t khz) {
    return (float)khz / 1000.0f;
}

// host.delay_us waits at most 2000 us a call (proto_abi.h); a longer wait
// is made of several calls.
static inline void sp_wait_us(const ProtoHost* h, uint32_t us) {
    while (us > 0) {
        const uint32_t piece = us > 2000 ? 2000 : us;
        h->delay_us(piece);
        us -= piece;
    }
}

// Fields of the table on top of the stack.
static inline void sp_set_int(lua_State* L, const char* key, lua_Integer v) {
    lua_pushinteger(L, v);
    lua_setfield(L, -2, key);
}

static inline void sp_set_num(lua_State* L, const char* key, float v) {
    lua_pushnumber(L, (lua_Number)v);
    lua_setfield(L, -2, key);
}

static inline void sp_set_str(lua_State* L, const char* key, const char* v) {
    lua_pushstring(L, v);
    lua_setfield(L, -2, key);
}

static inline void sp_set_bytes(lua_State* L, const char* key, const uint8_t* p, size_t n) {
    lua_pushlstring(L, (const char*)p, n);
    lua_setfield(L, -2, key);
}

static inline void sp_set_bool(lua_State* L, const char* key, bool v) {
    lua_pushboolean(L, v ? 1 : 0);
    lua_setfield(L, -2, key);
}

// A refusal: nil and the reason. Returns 2.
static inline int sp_fail(lua_State* L, const char* reason) {
    lua_pushnil(L);
    lua_pushstring(L, reason);
    return 2;
}

// The options of _start{...}: argument 1 is a table, or nothing (every
// option then has its default). Anything else raises a Lua error.
static inline bool sp_opts(lua_State* L, const char* what) {
    const int t = lua_type(L, 1);
    if (t == LUA_TTABLE) return true;
    if (t != LUA_TNONE && t != LUA_TNIL) luaL_error(L, "%s: a table of options expected", what);
    return false;
}

// Option `key` as a number: def when there is no table or the field is nil;
// a field of another type raises a Lua error naming the key.
static inline float sp_opt_num(lua_State* L, bool have, const char* key, float def) {
    if (!have) return def;
    float v = def;
    const int t = lua_getfield(L, 1, key);
    if (t == LUA_TNUMBER) v = (float)lua_tonumberx(L, -1, nullptr);
    else if (t != LUA_TNIL) luaL_error(L, "%s: a number expected", key);
    lua_settop(L, -2);
    return v;
}

// Option `key` as a boolean, def when absent.
static inline bool sp_opt_bool(lua_State* L, bool have, const char* key, bool def) {
    if (!have) return def;
    bool v = def;
    const int t = lua_getfield(L, 1, key);
    if (t == LUA_TBOOLEAN) v = lua_toboolean(L, -1) != 0;
    else if (t != LUA_TNIL) luaL_error(L, "%s: true or false expected", key);
    lua_settop(L, -2);
    return v;
}
