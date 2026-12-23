// input_ui.h — device-agnostic input policy layer (see input_ui.cpp).
//
// Sits between the per-device backend (input_dev.h) and LVGL/Lua: the LVGL
// indev callbacks, sym/alt layer + tap-toggle latches, the alt emoji layer,
// WASD nav, the home/topbar/emoji-popup shortcuts, the Gamepad input-capture
// wizard, and the pure-input Lua bindings (registered by
// input_ui_register_lua, same house pattern as sound_register_lua /
// elf_host_register_lua — binding NAMES are unchanged).

#pragma once

#include <stdint.h>
#include <lvgl.h>

typedef struct lua_State lua_State;

// ── Lifecycle ──────────────────────────────────────────────────────────────
// init stores the prefs-save callback used by bindings/mode switches (same
// pattern as sound_init). Call before any binding can fire; the pref
// setters below work before init (plain assignments) so the boot prefs
// loader may run first.
void input_ui_init(void (*prefs_save)(void));

// Create + register the LVGL indevs: the pointer device (touch and the
// cursor) and the keypad device, both on every board, and the cursor's image.
// Call from setupLvgl() after the display exists.
void input_ui_setup_indevs(lv_display_t* disp);

// Register the input Lua bindings: _kb_*, _input_capture_*, _trackball_*,
// _cursor_speed_*, _kb_emoji_*, _emoji_popup_insert/release, _kb_legacy_*,
// _input_caps.
void input_ui_register_lua(lua_State* L);

// ── Legacy ASCII keyboard mode (T-Deck facet) ──────────────────────────────
// Orchestrates a live mode switch: backend mode command + reset of every
// policy-layer state derived under the old mode; save=true persists prefs.
void input_ui_set_legacy(bool on, bool save);

// ── Deferred-shortcut flags (set by the indev callback, consumed by loop())
// Each returns true exactly once per pending event.
bool input_ui_take_topbar_shortcut(void);
bool input_ui_take_emoji_popup(void);
bool input_ui_take_home_shortcut(void);
// Back: Esc from any keyboard, or Shift+Backspace on the board's own keyboard
// (it has no Esc key); main.cpp's dispatch_back() gives it to the active
// window. The key is not reported to LVGL.
bool input_ui_take_back(void);

// ── On-screen keyboard trigger ─────────────────────────────────────────────
// take: pending-open flag (textarea focused/re-tapped; suppressed while the
// touch-input mode is OFF). target: the captured textarea — consumers MUST
// re-validate (lv_obj_is_valid + class check) before every use. set_active
// guards re-triggering while the OSK is up; release drops the pointer;
// active: the OSK is up.
bool      input_ui_take_osk(void);
lv_obj_t* input_ui_osk_target(void);
void      input_ui_osk_set_active(bool on);
void      input_ui_osk_release(void);
bool      input_ui_osk_active(void);

// ── Touch input mode ───────────────────────────────────────────────────────
// One runtime state shared by the Lua and ELF worlds: what the touchscreen
// is doing besides pointing. Advanced by ONE trigger — the board's aux
// button where it exists, or the Shift+Alt chord on boards with a keyboard.
// Not persisted: init() re-derives the default every boot, so a keyboardless
// board comes up with touch controls live and a keyboard board comes up
// clean until the user asks for them.
// The two MOUSE modes exist only while an ELF module runs (elf_host.cpp,
// host_touch_read): the Lua cycle never enters them, and a module that exits
// in one leaves the mode at the board default (init()).
enum {
    TOUCH_MODE_OFF = 0,       // touch is a plain pointer; no OSK on focus
    TOUCH_MODE_PAD,           // controller zones armed, indicators shown
    TOUCH_MODE_PAD_HIDDEN,    // zones armed, indicators hidden
    TOUCH_MODE_KB,            // on-screen keyboard
    TOUCH_MODE_MOUSE,         // touch is the module's mouse, whole screen
    TOUCH_MODE_MOUSE_PAD,     // mouse pad zones armed; touch between them is the mouse
    TOUCH_MODE_COUNT,
};

void    input_ui_touch_mode_init(void);   // call after input_dev_init()
uint8_t input_ui_touch_mode(void);
void    input_ui_touch_mode_set(uint8_t mode);

// Advance to the next applicable mode and return it. has_pad=false skips the
// two PAD states (nothing to arm — an app or module with no layout).
// has_mouse=false skips both MOUSE states, has_mouse_pad=false skips
// MOUSE_PAD; only the ELF host passes true for them, for a module that reads
// touch as a mouse.
uint8_t input_ui_touch_mode_cycle(bool has_pad, bool has_mouse,
                                  bool has_mouse_pad);

// Shift+Alt chord edge seen by the interactive keyboard reader; true once
// per chord. The ELF host runs its own detector — this reader is dormant
// while a module owns the device.
bool input_ui_take_touch_chord(void);

// Alt + trackball click flipped the trackball's mode (TRACKBALL_FOCUS <->
// TRACKBALL_CURSOR); true once per flip. loop() saves the setting and shows
// the new mode.
bool input_ui_take_trackball_toggle(void);

// ── Pref accessors (prefs writer/loader + Settings bindings state) ─────────
uint16_t input_ui_trackball_sens_get(void);
void     input_ui_trackball_sens_set(uint16_t v);
uint16_t input_ui_trackball_roll_get(void);
void     input_ui_trackball_roll_set(uint16_t v);
bool     input_ui_sym_toggle_get(void);
void     input_ui_sym_toggle_set(bool on);
bool     input_ui_alt_toggle_get(void);
void     input_ui_alt_toggle_set(bool on);

// ── Trackball mode and cursor speed ────────────────────────────────────────
// TRACKBALL_FOCUS: rolling the trackball steps the focus and its click is
// Enter (the keypad device). TRACKBALL_CURSOR: rolling moves the on-screen
// cursor and its click is the pointer's left button (the pointer device).
// Only a board with a trackball takes TRACKBALL_CURSOR; set() turns any other
// value, and any value on a board without one, into TRACKBALL_FOCUS. The
// cursor speed (CURSOR_SPEED_MIN..MAX) sets how far the cursor moves for the
// trackball and for a mouse. Both persisted. The setters touch no LVGL
// object, so they work before the LVGL devices exist; a mode change drops
// the trackball's pulses and click edges counted so far.
enum {
    TRACKBALL_FOCUS  = 0,
    TRACKBALL_CURSOR = 1,
};
#define CURSOR_SPEED_MIN     1
#define CURSOR_SPEED_MAX     10
#define CURSOR_SPEED_DEFAULT 3
uint8_t  input_ui_trackball_mode_get(void);
void     input_ui_trackball_mode_set(uint8_t mode);
uint8_t  input_ui_cursor_speed_get(void);
void     input_ui_cursor_speed_set(uint8_t speed);

// The cursor's image object (on the display's system layer), NULL before
// input_ui_setup_indevs. A screen capture hides it for its refresh.
lv_obj_t* input_ui_cursor_obj(void);

// Load /emoji_keymap over the compiled defaults (boot, after FS mount).
void input_ui_emoji_map_load(void);

// ── Standby wake press ─────────────────────────────────────────────────────
// The nav click line (GPIO0) is also the standby wake button. Called at
// standby exit: click edges are dropped until the line has read released
// for 250 ms without a break, so the press that woke the device never
// clicks the focused object.
void input_ui_ignore_click_until_release(void);

// ── Hooks PROVIDED BY the firmware (main.cpp) to this layer ────────────────
// Activity/timeout policy and the nav-scope stack stay in main.cpp; the
// callbacks reach them only through these seams.
void firmware_note_activity(void);      // bump the inactivity timer
void firmware_wake_restore(void);       // un-dim screen/kbd if timed out
void nav_input_tick_begin(void);        // flush pending gridnav, drop dead scopes, settle a box just opened
void nav_rearm_on_trackball(void);      // re-arm gridnav on the top scope
void nav_disarm_on_touch(void);         // disarm gridnav so the finger scrolls
