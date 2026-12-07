#pragma once

// ── slottest: what the six test protocols share ─────────────────────────────
// Each slottest protocol (one source per slot, README.md) binds one Lua
// global, _slottest_<slot>(cmd, ...), through its host API's lua_bind. The
// binding runs one command and returns what the host calls gave. The engine
// calls it on the Lua task with the mesh lock held, inside a protected call
// (proto_abi.h), so a Lua error raised here reaches the caller.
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

// The id of every slottest protocol: the name of its install folder.
#define SLOTTEST_ID   "slottest"
#define SLOTTEST_NAME "Slot test"

// host.delay_us waits at most 2000 us a call (proto_abi.h); a longer wait
// is made of several calls.
static inline void st_wait_us(const ProtoHost* h, uint32_t us) {
    while (us > 0) {
        const uint32_t piece = us > 2000 ? 2000 : us;
        h->delay_us(piece);
        us -= piece;
    }
}

// n bytes as upper-case hex, two digits a byte, into out (2n + 1 bytes).
static inline void st_hex(const uint8_t* p, int n, char* out) {
    static const char kDigits[] = "0123456789ABCDEF";
    for (int i = 0; i < n; i++) {
        out[2 * i]     = kDigits[p[i] >> 4];
        out[2 * i + 1] = kDigits[p[i] & 0x0F];
    }
    out[2 * n] = '\0';
}

// Argument arg as an integer from lo to hi. A missing or nil argument is def
// when required is false. A value outside lo to hi raises a Lua error naming
// what; a value with no integer representation, or a missing one when
// required is true, gets luaL_checkinteger's own argument error.
static inline lua_Integer st_int_arg(lua_State* L, int arg, bool required, lua_Integer def,
                                     lua_Integer lo, lua_Integer hi, const char* what) {
    const lua_Integer v = required ? luaL_checkinteger(L, arg) : luaL_optinteger(L, arg, def);
    if (v < lo || v > hi) luaL_error(L, "%s: %d is outside %d to %d", what, (int)v, (int)lo, (int)hi);
    return v;
}

// Argument arg as a boolean; anything but true or false raises a Lua error.
static inline bool st_bool_arg(lua_State* L, int arg, const char* what) {
    if (lua_type(L, arg) != LUA_TBOOLEAN) luaL_error(L, "%s: true or false expected", what);
    return lua_toboolean(L, arg) != 0;
}

// Fields of the table on top of the stack.
static inline void st_set_int(lua_State* L, const char* key, lua_Integer v) {
    lua_pushinteger(L, v);
    lua_setfield(L, -2, key);
}

static inline void st_set_str(lua_State* L, const char* key, const char* v) {
    lua_pushstring(L, v);
    lua_setfield(L, -2, key);
}

static inline void st_set_bool(lua_State* L, const char* key, bool v) {
    lua_pushboolean(L, v ? 1 : 0);
    lua_setfield(L, -2, key);
}

// A command that could not do its job: nil and the reason. Returns 2.
static inline int st_fail(lua_State* L, const char* reason) {
    lua_pushnil(L);
    lua_pushstring(L, reason);
    return 2;
}

// The three commands every slottest protocol has.
//  "info":  a table { id = "slottest", slot = <slot>, abi = the slot ABI
//           version the protocol was built for, started = its start()
//           returned true, loops = loop() calls since its init() }.
//  "error": raises the Lua error "slottest <slot>: the error command".
//  "crash": does not return: a store to address 0 in the module's code, so
//           the device panics and restarts. For the firmware's panic record
//           (src/panic_record.h).
// Returns the number of results, or -1 when cmd is none of them.
static inline int st_common_cmd(lua_State* L, const char* cmd, const char* slot,
                                uint32_t abi, bool started, uint32_t loops) {
    if (strcmp(cmd, "info") == 0) {
        lua_createtable(L, 0, 5);
        st_set_str(L, "id", SLOTTEST_ID);
        st_set_str(L, "slot", slot);
        st_set_int(L, "abi", (lua_Integer)abi);
        st_set_bool(L, "started", started);
        st_set_int(L, "loops", (lua_Integer)loops);
        return 1;
    }
    if (strcmp(cmd, "error") == 0) return luaL_error(L, "slottest %s: the error command", slot);
    if (strcmp(cmd, "crash") == 0) {
        volatile uint32_t* const nowhere = (volatile uint32_t*)0;
        *nowhere = 0x51077E57u;
        return 0;
    }
    return -1;
}

// An unknown command raises a Lua error.
static inline int st_unknown_cmd(lua_State* L, const char* cmd, const char* slot) {
    return luaL_error(L, "slottest %s: unknown command '%s'", slot, cmd);
}
