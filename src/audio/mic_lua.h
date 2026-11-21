// mic_lua.h — the microphone's Lua bindings (mic_lua.cpp), generic for every
// mic app: voice notes, dictation, the test app. FW_API 16.
//
//   _mic_open(owner_name) -> ok, err   one owner at a time; err names the holder
//   _mic_read(max_bytes) -> string|nil little-endian s16 mono at 16 kHz; nil = ring empty
//   _mic_level() -> peak, dropped       |sample| peak since the previous call, ring overflow count
//   _mic_set_gain(step) -> step|nil     0..7, 6 dB per step
//   _mic_input() -> n, count            the input sessions take (1..count) and how many
//                                       there are to choose from: 2 on the T-Deck, 1 on the
//                                       other boards with a microphone, 0 (n 0) without one
//   _mic_set_input(n) -> n|nil          from the next session on, until reboot, for every
//                                       app; nil out of range
//   _mic_hold(owner, on) -> ok, err     an app that records holds the microphone while it
//                                       is open: the hardware keeps running between
//                                       sessions while any owner holds it, so a session
//                                       starts on settled hardware (T-Deck: no start-up
//                                       click, and the session begins with the audio
//                                       queued just before it); off releases that
//                                       owner's hold. Standby
//                                       takes the hardware down and the wake brings it
//                                       back; Lua teardown releases every hold
//   _mic_close()
//   _mic_owner() -> name|nil
//   _mic_ptt() -> held                  the mic key (T-Deck) / Record key (P4 keyboard) is down
//                                       while push-to-talk is armed or a session is open
//   _mic_ptt_arm(on) -> ok, err         arm push-to-talk without a session: the capture
//                                       task is made now and parked between sessions (a
//                                       press then needs no new internal RAM), and the key
//                                       stops being the notifications shortcut and
//                                       _mic_ptt reads it; the microphone stays off
//                                       (sounds keep playing) until the app opens a session
//
// Playback is suspended for the whole session (mic_dev.h). Lua teardown
// closes the session and disarms push-to-talk; standby and _mic_close()
// close only the session, so push-to-talk stays armed through standby.

#pragma once

extern "C" {
#include <lua.h>
}
#include "mic_dev.h"   // mic_hw_kind / MicDevKind for _device_caps().mic

void mic_register_lua(lua_State* L);

// End the session and disarm push-to-talk from the C side (Lua teardown);
// no-op without either.
void mic_lua_close_all(const char* reason);

// End the session from the C side and leave push-to-talk armed (standby);
// no-op without a session.
void mic_lua_close_session(const char* reason);

// Drop every _mic_hold (Lua teardown: no app is left to release its own).
void mic_lua_release_holds(const char* reason);

// A session is open (audio/audio_plugin.cpp: a plugin's mic reads).
bool mic_lua_owner_active(void);

// Push-to-talk is armed or a session is open: the mic key is push-to-talk,
// not the notifications shortcut (input/input_ui.cpp).
bool mic_lua_ptt_active(void);
