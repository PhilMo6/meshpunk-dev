// mic_lua.cpp — see mic_lua.h.

#include "mic_lua.h"
#include "mic_dev.h"

#include <Arduino.h>
extern "C" {
#include <lauxlib.h>
}
#include <string.h>

#include "../meshpunk_sync.h"        // SLog
#include "../input/input_dev.h"      // input_dev_kbd_mic_held

static char s_owner[32] = "";
static bool s_ptt_armed = false;   // _mic_ptt_arm(true): the key is PTT without a session

// _mic_hold holders (app names); the hardware is held while any slot is used.
#define MIC_HOLD_SLOTS 4
static char s_holders[MIC_HOLD_SLOTS][32];

static bool holders_any(void) {
  for (int i = 0; i < MIC_HOLD_SLOTS; i++) if (s_holders[i][0]) return true;
  return false;
}

bool mic_lua_owner_active(void) { return s_owner[0] != 0; }

bool mic_lua_ptt_active(void) { return s_ptt_armed || s_owner[0] != 0; }

static void session_close(const char* reason) {
  if (!s_owner[0]) return;
  SLog.printf("[MIC] session '%s' closed: %s\n", s_owner, reason);
  mic_capture_stop();
  s_owner[0] = 0;
}

void mic_lua_close_session(const char* reason) {
  session_close(reason);
}

// Why the firmware ended the last session itself (its USB microphone went or
// its stream failed): _mic_owner's second value until a session opens or the
// app closes one.
static char s_lost_why[72] = "";

// A session whose USB microphone gives no more audio ends here, on the Lua
// side, at the next call that reads the session: the owner is cleared as for
// any close. A session an app reads (_mic_read, or a plugin's reads) ends
// once the ring is empty, so the reader gets every sample captured before.
static void close_if_lost(void) {
  if (!s_owner[0]) return;
  const char* why = mic_capture_lost();
  if (!why) return;
  if (mic_capture_was_read() && mic_capture_pending() > 0) return;
  strncpy(s_lost_why, why, sizeof(s_lost_why) - 1);
  s_lost_why[sizeof(s_lost_why) - 1] = 0;
  session_close(why);
}

void mic_lua_close_all(const char* reason) {
  session_close(reason);
  if (s_ptt_armed) {
    SLog.printf("[MIC] push-to-talk disarmed: %s\n", reason);
    s_ptt_armed = false;
    mic_capture_reserve(false);
  }
}

void mic_lua_release_holds(const char* reason) {
  if (!holders_any()) return;
  for (int i = 0; i < MIC_HOLD_SLOTS; i++) s_holders[i][0] = 0;
  SLog.printf("[MIC] holds released: %s\n", reason);
  mic_capture_hold(false);
}

static int l_mic_open(lua_State* L) {
  const char* name = luaL_optstring(L, 1, "app");
  if (s_owner[0]) {
    lua_pushboolean(L, 0);
    lua_pushfstring(L, "in use by %s", s_owner);
    return 2;
  }
  if (!mic_capture_available()) {
    lua_pushboolean(L, 0);
    lua_pushstring(L, "no microphone");
    return 2;
  }
  if (!mic_capture_start()) {
    lua_pushboolean(L, 0);
    lua_pushstring(L, "capture start failed (see the log)");
    return 2;
  }
  s_lost_why[0] = 0;
  strncpy(s_owner, name, sizeof(s_owner) - 1);
  s_owner[sizeof(s_owner) - 1] = 0;
  lua_pushboolean(L, 1);
  return 1;
}

// The samples go through a stack chunk: a Lua buffer's bytes carry no
// alignment promise and the samples are 16-bit.
static int l_mic_read(lua_State* L) {
  size_t max_bytes = (size_t)luaL_optinteger(L, 1, 4096);
  close_if_lost();
  if (!mic_capture_running()) { lua_pushnil(L); return 1; }
  size_t max_samples = max_bytes / 2;
  if (max_samples == 0) max_samples = 1;
  if (max_samples > 8192) max_samples = 8192;
  luaL_Buffer b;
  luaL_buffinit(L, &b);
  int16_t chunk[512];
  size_t total = 0;
  while (total < max_samples) {
    size_t want = max_samples - total;
    if (want > 512) want = 512;
    size_t n = mic_capture_read(chunk, want);
    if (n == 0) break;
    luaL_addlstring(&b, (const char*)chunk, n * sizeof(int16_t));
    total += n;
  }
  if (total == 0) {
    luaL_pushresult(&b);
    lua_pop(L, 1);
    lua_pushnil(L);
    return 1;
  }
  luaL_pushresult(&b);
  return 1;
}

static int l_mic_level(lua_State* L) {
  close_if_lost();
  lua_pushinteger(L, mic_capture_running() ? mic_capture_peak() : 0);
  lua_pushinteger(L, (lua_Integer)mic_capture_dropped());
  return 2;
}

static int l_mic_set_gain(lua_State* L) {
  lua_Integer step = luaL_checkinteger(L, 1);
  if (step < 0) step = 0;
  if (step > 7) step = 7;
  int r = mic_capture_set_gain((uint8_t)step);
  if (r < 0) lua_pushnil(L); else lua_pushinteger(L, r);
  return 1;
}

static int l_mic_input(lua_State* L) {
  uint8_t count = mic_capture_inputs();
  uint8_t usb   = mic_capture_usb_input();
  lua_pushinteger(L, count ? mic_capture_input() : 0);
  lua_pushinteger(L, count);
  if (usb) lua_pushinteger(L, usb); else lua_pushnil(L);
  return 3;
}

static int l_mic_set_input(lua_State* L) {
  lua_Integer n = luaL_checkinteger(L, 1);
  if (n < 1 || n > (lua_Integer)mic_capture_inputs() || !mic_capture_set_input((uint8_t)n)) {
    lua_pushnil(L);
    return 1;
  }
  lua_pushinteger(L, n);
  return 1;
}

// _mic_hold(owner, on): one slot per owner name; the hardware follows "any
// slot used". A hold whose hardware does not start is not kept.
static int l_mic_hold(lua_State* L) {
  const char* name = luaL_checkstring(L, 1);
  bool on = lua_toboolean(L, 2);
  if (on && !mic_capture_available()) {
    lua_pushboolean(L, 0);
    lua_pushstring(L, "no microphone");
    return 2;
  }
  int slot = -1, free_slot = -1;
  for (int i = 0; i < MIC_HOLD_SLOTS; i++) {
    if (s_holders[i][0] && strncmp(s_holders[i], name, sizeof(s_holders[i]) - 1) == 0) slot = i;
    else if (!s_holders[i][0] && free_slot < 0) free_slot = i;
  }
  if (on && slot < 0) {
    if (free_slot < 0) {
      lua_pushboolean(L, 0);
      lua_pushfstring(L, "%d apps hold the microphone already", MIC_HOLD_SLOTS);
      return 2;
    }
    strncpy(s_holders[free_slot], name, sizeof(s_holders[free_slot]) - 1);
    s_holders[free_slot][sizeof(s_holders[free_slot]) - 1] = 0;
    slot = free_slot;
  } else if (!on && slot >= 0) {
    s_holders[slot][0] = 0;
  }
  if (!mic_capture_hold(holders_any())) {
    if (on) s_holders[slot][0] = 0;
    lua_pushboolean(L, 0);
    lua_pushstring(L, "the microphone hardware did not start (see the log)");
    return 2;
  }
  lua_pushboolean(L, 1);
  return 1;
}

static int l_mic_close(lua_State* L) {
  (void)L;
  session_close("closed by the app");
  s_lost_why[0] = 0;
  return 0;
}

// The owner; without one, nil and, when the firmware ended the last session
// itself (a USB microphone went or its stream failed), why.
static int l_mic_owner(lua_State* L) {
  close_if_lost();
  if (s_owner[0]) {
    lua_pushstring(L, s_owner);
    return 1;
  }
  lua_pushnil(L);
  if (!s_lost_why[0]) return 1;
  lua_pushstring(L, s_lost_why);
  return 2;
}

static int l_mic_ptt(lua_State* L) {
  lua_pushboolean(L, mic_lua_ptt_active() && input_dev_kbd_mic_held());
  return 1;
}

static int l_mic_ptt_arm(lua_State* L) {
  bool on = lua_toboolean(L, 1);
  if (on == s_ptt_armed) { lua_pushboolean(L, 1); return 1; }
  if (!mic_capture_available()) {
    lua_pushboolean(L, 0);
    lua_pushstring(L, "no microphone");
    return 2;
  }
  if (!mic_capture_reserve(on)) {
    lua_pushboolean(L, 0);
    lua_pushstring(L, "no internal RAM for the microphone task (see the log)");
    return 2;
  }
  s_ptt_armed = on;
  lua_pushboolean(L, 1);
  return 1;
}

void mic_register_lua(lua_State* L) {
  lua_register(L, "_mic_open",     l_mic_open);
  lua_register(L, "_mic_read",     l_mic_read);
  lua_register(L, "_mic_level",    l_mic_level);
  lua_register(L, "_mic_set_gain", l_mic_set_gain);
  lua_register(L, "_mic_input",    l_mic_input);
  lua_register(L, "_mic_set_input", l_mic_set_input);
  lua_register(L, "_mic_hold",     l_mic_hold);
  lua_register(L, "_mic_close",    l_mic_close);
  lua_register(L, "_mic_owner",    l_mic_owner);
  lua_register(L, "_mic_ptt",      l_mic_ptt);
  lua_register(L, "_mic_ptt_arm",  l_mic_ptt_arm);
}
