// input_ext.h — input from outside the board's own devices: USB input
// drivers, a protocol slot's devices (Bluetooth keyboards, mice and pads),
// and later sources. One table of sources, one set of sockets.
//
// A source (one USB driver slot, one protocol slot, one plugin) opens an
// entry and keeps it. Per source the table holds the keys it holds for the UI (the held
// image), its pointer (input_pointer.h, keyed by the same source number),
// its modifier levels and its touch points. close frees the entry; clear
// empties it and keeps it open. The UI's keyboard reader merges every source's held image
// (input_ext_snapshot) with the board's own keys. The stateless sockets
// (key edges for a module, the step counters, module_active) belong to no
// source.
//
// Every function may be called from any task; the table changes inside a
// critical section.

#pragma once

#include <stdint.h>
#include <stdbool.h>

#define INPUT_EXT_SOURCES 12

// Modifier levels (input_ext_mods): held as of now.
#define INPUT_EXT_MOD_SHIFT (1u << 0)
#define INPUT_EXT_MOD_CTRL  (1u << 1)
#define INPUT_EXT_MOD_ALT   (1u << 2)
#define INPUT_EXT_MOD_SYM   (1u << 3)

// A free source, -1 when all INPUT_EXT_SOURCES are open (logged by the
// caller).
int  input_ext_open(void);
// The source is free again: its held keys, pointer and modifiers no longer
// count.
void input_ext_close(int src);
// The source stays open with nothing held: no keys, no pointer (the cursor
// counts it as a mouse again only at its next pointer report), no
// modifiers.
void input_ext_clear(int src);

// The source's held image: held[c] for the character codes 1-127 it holds
// now; n = how many. Replaces the source's previous image.
void input_ext_set_held(int src, const bool held[128], int n);
// Every open source's held image merged into out[128]. false (out
// untouched) when no source holds a key.
bool input_ext_snapshot(bool out[128]);

// The source's pointer: one state report (input_pointer.h feed). A report
// of no motion and no button from a source that has not reported one yet
// counts nothing (the source is not a mouse until it moves or clicks).
void input_ext_pointer(int src, int dx, int dy, int wheel, uint32_t buttons);
// The source's spot for the cursor (input_pointer.h place): x, y in screen
// coordinates, as the touch points below. The UI's cursor goes there before
// the motion and wheel that come after it; a module's mouse drops it.
void input_ext_place(int src, int x, int y);

// The source's touch points, 0 to INPUT_EXT_TOUCH_MAX, in screen
// coordinates (the effective orientation: what LVGL and the panel reader
// use); n = 0 lifts them. Replaces the source's previous points. The two
// touch readers (the UI's, a module's touch pads and mouse modes) add every
// source's points after the panel's own (input_ext_touch_merge), so they get
// everything a finger gets.
#define INPUT_EXT_TOUCH_MAX 2
void input_ext_touch(int src, int n, const int16_t* xs, const int16_t* ys);
// The readers' merge: every open source's points appended to the n panel
// points already in xs / ys, up to max in all. Returns the new count.
int  input_ext_touch_merge(int16_t* xs, int16_t* ys, int n, int max);

// The source's modifier levels (INPUT_EXT_MOD_*), held as of now.
void input_ext_mods(int src, uint32_t levels);
// Every open source's levels OR-ed.
uint32_t input_ext_mods_all(void);

// Stateless sockets.
// A key edge for the module that runs (elf_input_inject).
void input_ext_key(uint8_t code, bool pressed);
// Discrete focus steps (a pad's d-pad, a keyboard without arrows-as-text):
// the nav step counters (input_dev.h). Negative counts are dropped.
void input_ext_nav(int up, int down, int left, int right, int click);
// A keyboard's arrow steps: the keyboard step counters (input_dev.h).
void input_ext_kbd_nav(int up, int down, int left, int right);
// A module runs and owns the input (elf_input_active).
bool input_ext_module_active(void);
