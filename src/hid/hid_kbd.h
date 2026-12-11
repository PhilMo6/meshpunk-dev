// src/hid/hid_kbd.h — a keyboard's reports translated for the firmware's
// input (hid_sink.h): the UI's held-key image, the modifier levels, key
// edges for a running module, the arrow steps with repeat, and the lock keys
// with their LED byte. A state struct per keyboard; the transport hands it
// each report as a modifier byte and the usages held (a boot report's six
// slots, or the keys a report-protocol parser found).
//
// Header-only, plain C++, no platform headers. Used by the USB keyboard
// driver (src/usb/usb_drv_hid.cpp, built in and as modules/usbdrv_kbd) and
// by the Bluetooth keyboard path.
//
// Translation (load-bearing, unchanged from the USB driver):
//  - Module edges carry RAW host pseudo-codes, unshifted, pre-keymap,
//    including the modifier edges 0x80 shift / 0x8B ctrl / 0x8C alt /
//    0x8D gui. 0x8C is consumed by elf_host's Alt+Backspace exit chord, so
//    release-all sweeps release edges for held keys AND modifiers.
//  - The UI image is shifted at parse time (Shift, Caps for letters,
//    NumLock for the keypad); arrows go through kbd_nav, never the image.
//  - The lock state is the host's: Caps and Num toggle on a press edge, and
//    the LED byte is taken by the transport outside its report callback.

#pragma once

#include <stdint.h>
#include <string.h>

#include "hid_sink.h"

#define HID_KBD_KEYS 16              // usages one report can hold
#define HID_KBD_ARROW_DELAY_MS  400  // first arrow repeat after the press
#define HID_KBD_ARROW_REPEAT_MS 150  // then one every

struct HidKbd {
    uint8_t  mods;                   // modifier byte of the previous report
    uint8_t  keys[HID_KBD_KEYS];     // usages held in the previous report
    uint8_t  nkeys;
    bool     caps;                   // Caps Lock on (host state)
    bool     num;                    // Num Lock on (host state)
    bool     led_pending;            // the LED byte changed: the transport sends it
    uint8_t  arrows;                 // bit 0..3 = up / down / left / right held
    uint32_t arrow_t0, arrow_last;   // ms: the press, the last repeat
};

// HID usage -> ASCII, US QWERTY (usages 0x04-0x38). Enter / Backspace use
// the matrix pipeline's 0x0D / 0x08 codes; Esc 0x1B, Tab 0x09 (LV_KEY_NEXT),
// Shift+Tab 0x0B (LV_KEY_PREV; the shifted table only reaches the UI).
// Usage 0x32 (non-US #~) unmapped. F-keys and arrows are handled outside the
// tables.
static const uint8_t kHidKbdChar[0x39] = {
    0, 0, 0, 0,
    'a','b','c','d','e','f','g','h','i','j','k','l','m',        // 0x04-0x10
    'n','o','p','q','r','s','t','u','v','w','x','y','z',        // 0x11-0x1D
    '1','2','3','4','5','6','7','8','9','0',                    // 0x1E-0x27
    0x0D, 0x1B, 0x08, 0x09, ' ',                                // 0x28-0x2C
    '-','=','[',']','\\', 0, ';','\'','`',',','.','/',          // 0x2D-0x38
};
static const uint8_t kHidKbdCharShift[0x39] = {
    0, 0, 0, 0,
    'A','B','C','D','E','F','G','H','I','J','K','L','M',
    'N','O','P','Q','R','S','T','U','V','W','X','Y','Z',
    '!','@','#','$','%','^','&','*','(',')',
    0x0D, 0x1B, 0x08, 0x0B, ' ',
    '_','+','{','}','|', 0, ':','"','~','<','>','?',
};

// A usage -> the module's code: unshifted base chars (modules get separate
// modifier edges, the matrix convention). A pure function of the usage: it
// ignores NumLock and Caps, so a release always sends the code of its press
// (no stuck key if a lock toggles mid-hold); the keypad is always digits for
// modules. 0 = not mapped.
//
// Pseudo-code allocation (kq / keymap space; 0x80-0x85 + 0xB0-0xB9 pre-date USB):
//   0x80 shift  0x81-0x84 up/down/left/right  0x85 click (trackball)
//   0x86 Home   0x87 End   0x88 PgUp   0x89 PgDn   0x8A Insert
//   0x8B Ctrl   0x8C Alt   0x8D GUI    0x8E CapsLock   0x8F NumLock
//   0x90-0x9F RESERVED (PC-XT launcher binding outputs live at 0x91-0x99)
//   0xA0 PrtSc  0xA1 ScrLk 0xA2 Pause  0xA3 Menu
//   0xB0-0xB9 F1-F10   0xBA F11   0xBB F12   0x7F Delete (ASCII DEL)
static inline uint8_t hid_kbd_usage_game(uint8_t u) {
    if (u < 0x39) return kHidKbdChar[u];
    if (u >= 0x3A && u <= 0x43) return (uint8_t)(0xB0 + (u - 0x3A));  // F1-F10
    if (u >= 0x59 && u <= 0x61) return (uint8_t)('1' + (u - 0x59));   // KP1-KP9
    switch (u) {
        case 0x39: return 0x8E;   // CapsLock (state / LED handled host-side too)
        case 0x44: return 0xBA;   // F11
        case 0x45: return 0xBB;   // F12
        case 0x46: return 0xA0;   // PrintScreen
        case 0x47: return 0xA1;   // ScrollLock
        case 0x48: return 0xA2;   // Pause
        case 0x49: return 0x8A;   // Insert
        case 0x4A: return 0x86;   // Home
        case 0x4B: return 0x88;   // PgUp
        case 0x4C: return 0x7F;   // Delete
        case 0x4D: return 0x87;   // End
        case 0x4E: return 0x89;   // PgDn
        case 0x4F: return 0x84;   // right
        case 0x50: return 0x83;   // left
        case 0x51: return 0x82;   // down
        case 0x52: return 0x81;   // up
        case 0x53: return 0x8F;   // NumLock
        case 0x54: return '/';    // keypad: always the digit / operator layer
        case 0x55: return '*';
        case 0x56: return '-';
        case 0x57: return '+';
        case 0x58: return 0x0D;   // KP Enter
        case 0x62: return '0';
        case 0x63: return '.';
        case 0x65: return 0xA3;   // Menu
    }
    return 0;
}

// A usage -> the char for the UI's 128-slot held image. Shift picks the
// shifted table; Caps flips letter case only (shift XOR caps); NumLock picks
// the keypad layer. Home / End / Delete land on LV_KEY_HOME / END / DEL
// (2 / 3 / 0x7F). Arrows are not chars: they go through kbd_nav.
static inline uint8_t hid_kbd_usage_ui(const HidKbd* k, uint8_t u, bool shift) {
    if (u >= 0x04 && u <= 0x1D)                           // letters
        return (shift ^ k->caps) ? kHidKbdCharShift[u] : kHidKbdChar[u];
    if (u < 0x39) return shift ? kHidKbdCharShift[u] : kHidKbdChar[u];
    switch (u) {
        case 0x4A: return 2;      // Home   -> LV_KEY_HOME
        case 0x4C: return 0x7F;   // Delete -> LV_KEY_DEL (textarea forward delete)
        case 0x4D: return 3;      // End    -> LV_KEY_END
        case 0x58: return 0x0D;   // KP Enter
    }
    if (k->num) {                                         // keypad: digits
        if (u >= 0x59 && u <= 0x61) return (uint8_t)('1' + (u - 0x59));
        switch (u) {
            case 0x54: return '/';
            case 0x55: return '*';
            case 0x56: return '-';
            case 0x57: return '+';
            case 0x62: return '0';
            case 0x63: return '.';
        }
    } else {                                              // keypad: nav layer
        switch (u) {
            case 0x5F: return 2;      // KP7 Home
            case 0x59: return 3;      // KP1 End
            case 0x63: return 0x7F;   // KP. Delete
        }
    }
    return 0;
}

// The modifier byte (bit 0 LCtrl, 1 LShift, 2 LAlt, 3 LGui, 4-7 the right
// ones) -> module edges, left and right combined like the matrix's single
// shift.
static const struct { uint8_t mask; uint8_t code; } kHidKbdModGame[] = {
    { 0x22, 0x80 },   // shift
    { 0x11, 0x8B },   // ctrl
    { 0x44, 0x8C },   // alt: the module exit chord consumes this edge
    { 0x88, 0x8D },   // gui
};
#define HID_KBD_MODGAME_N (sizeof(kHidKbdModGame) / sizeof(kHidKbdModGame[0]))

static inline bool hid_kbd_has(const uint8_t* set, int n, uint8_t u) {
    for (int i = 0; i < n; i++) if (set[i] == u) return true;
    return false;
}

// A keyboard that has just been found (the driver's probe): nothing held,
// Caps off, Num on, no LED byte waiting.
static inline void hid_kbd_init(HidKbd* k) {
    memset(k, 0, sizeof(*k));
    k->num = true;
}

// The keyboard starts reporting: fresh lock state (Caps off, Num on), whose
// LEDs the transport sends at its next hid_kbd_led_take.
static inline void hid_kbd_start(HidKbd* k) {
    k->mods = 0;
    k->nkeys = 0;
    k->arrows = 0;
    k->caps = false;
    k->num = true;
    k->led_pending = true;
}

// One report: the modifier byte and the usage slots (0 = empty slot), at
// most HID_KBD_KEYS used. Reports are absolute (every held key), so the
// image is rebuilt and the edges diffed each time. A report whose slots are
// all 0x01 (ErrorRollOver: too many keys) keeps the previous state.
static inline void hid_kbd_report(HidKbd* k, uint8_t mods, const uint8_t* usages, int n,
                                  const HidSink* s) {
    if (n > HID_KBD_KEYS) n = HID_KBD_KEYS;
    if (n < 0) n = 0;
    bool phantom = n > 0;
    for (int i = 0; i < n; i++) if (usages[i] != 0x01) { phantom = false; break; }
    if (phantom) return;

    uint8_t cur[HID_KBD_KEYS];
    int ncur = 0;
    for (int i = 0; i < n; i++)
        if (usages[i] && !hid_kbd_has(cur, ncur, usages[i])) cur[ncur++] = usages[i];

    const bool game  = s->module_active(s->ctx);
    const bool shift = (mods & 0x22) != 0;

    // Lock keys toggle on the press edge; the LED byte waits for the
    // transport (hid_kbd_led_take).
    for (int i = 0; i < ncur; i++) {
        const uint8_t u = cur[i];
        if (u != 0x39 && u != 0x53) continue;
        if (!hid_kbd_has(k->keys, k->nkeys, u)) {
            if (u == 0x39) k->caps = !k->caps;
            else           k->num  = !k->num;
            k->led_pending = true;
        }
    }

    // The UI image: Shift, Caps and NumLock applied here.
    bool held[128] = {};
    int  nheld = 0;
    for (int i = 0; i < ncur; i++) {
        const uint8_t ch = hid_kbd_usage_ui(k, cur[i], shift);
        if (ch && ch < 128 && !held[ch]) { held[ch] = true; nheld++; }
    }
    s->set_held(s->ctx, held, nheld);

    // The modifier levels for the UI's chords (Shift L/R 0x22, Ctrl L/R
    // 0x11, Alt L/R 0x44; a keyboard has no Sym).
    s->mods(s->ctx, ((mods & 0x22) ? 1u : 0u) | ((mods & 0x11) ? 2u : 0u) |
                    ((mods & 0x44) ? 4u : 0u));

    // Module edges: the usage set diffed with the previous report.
    if (game) {
        for (int i = 0; i < k->nkeys; i++) {          // releases: gone now
            if (!hid_kbd_has(cur, ncur, k->keys[i])) {
                const uint8_t c = hid_kbd_usage_game(k->keys[i]);
                if (c) s->key(s->ctx, c, false);
            }
        }
        for (int i = 0; i < ncur; i++) {              // presses: new now
            if (!hid_kbd_has(k->keys, k->nkeys, cur[i])) {
                const uint8_t c = hid_kbd_usage_game(cur[i]);
                if (c) s->key(s->ctx, c, true);
            }
        }
        for (size_t m = 0; m < HID_KBD_MODGAME_N; m++) {   // modifier edges
            const bool now = (mods & kHidKbdModGame[m].mask) != 0;
            const bool was = (k->mods & kHidKbdModGame[m].mask) != 0;
            if (now != was) s->key(s->ctx, kHidKbdModGame[m].code, now);
        }
    }

    // UI arrows through kbd_nav (rising edges; hid_kbd_tick repeats).
    // Keypad 8 / 2 / 4 / 6 join in when NumLock is off. Not in a game:
    // there arrows are the 0x81-0x84 edges above, and steps would fight the
    // module's own trackball reading.
    uint8_t arrows = 0;
    for (int i = 0; i < ncur; i++) {
        switch (cur[i]) {
            case 0x52: arrows |= 1; break;      // up
            case 0x51: arrows |= 2; break;      // down
            case 0x50: arrows |= 4; break;      // left
            case 0x4F: arrows |= 8; break;      // right
            case 0x60: if (!k->num) arrows |= 1; break;   // KP8
            case 0x5A: if (!k->num) arrows |= 2; break;   // KP2
            case 0x5C: if (!k->num) arrows |= 4; break;   // KP4
            case 0x5E: if (!k->num) arrows |= 8; break;   // KP6
        }
    }
    if (!game) {
        const uint8_t newly = arrows & (uint8_t)~k->arrows;
        s->kbd_nav(s->ctx, (newly & 1) ? 1 : 0, (newly & 2) ? 1 : 0,
                           (newly & 4) ? 1 : 0, (newly & 8) ? 1 : 0);
        if (newly) { k->arrow_t0 = s->ticks_ms(s->ctx); k->arrow_last = k->arrow_t0; }
        k->arrows = arrows;
    } else {
        k->arrows = 0;
    }

    k->mods = mods;
    memcpy(k->keys, cur, (size_t)ncur);
    k->nkeys = (uint8_t)ncur;
}

// Held arrows repeat (outside a game): call often (the transport's tick).
static inline void hid_kbd_tick(HidKbd* k, const HidSink* s) {
    if (!k->arrows || s->module_active(s->ctx)) return;
    const uint32_t now = s->ticks_ms(s->ctx);
    if (now - k->arrow_t0 >= HID_KBD_ARROW_DELAY_MS &&
        now - k->arrow_last >= HID_KBD_ARROW_REPEAT_MS) {
        k->arrow_last = now;
        s->kbd_nav(s->ctx, (k->arrows & 1) ? 1 : 0, (k->arrows & 2) ? 1 : 0,
                           (k->arrows & 4) ? 1 : 0, (k->arrows & 8) ? 1 : 0);
    }
}

// The LED byte to send (boot output report: bit 0 Num, bit 1 Caps) when it
// changed since the last take; false when nothing waits. The transport calls
// it where it may send (outside its report callback).
static inline bool hid_kbd_led_take(HidKbd* k, uint8_t* led) {
    if (!k->led_pending) return false;
    k->led_pending = false;
    *led = (uint8_t)((k->num ? 1 : 0) | (k->caps ? 2 : 0));
    return true;
}

// Release everything (unplug, stop): an empty UI image, no modifier levels,
// and in a game release edges for every key and modifier the last report
// held, so no key and no exit-chord flag stays stuck.
static inline void hid_kbd_release_all(HidKbd* k, const HidSink* s) {
    static const bool none[128] = {};
    s->set_held(s->ctx, none, 0);
    s->mods(s->ctx, 0);
    if (s->module_active(s->ctx)) {
        for (int i = 0; i < k->nkeys; i++) {
            const uint8_t c = hid_kbd_usage_game(k->keys[i]);
            if (c) s->key(s->ctx, c, false);
        }
        for (size_t m = 0; m < HID_KBD_MODGAME_N; m++)
            if (k->mods & kHidKbdModGame[m].mask)
                s->key(s->ctx, kHidKbdModGame[m].code, false);
    }
    k->arrows = 0;
    k->mods = 0;
    k->nkeys = 0;
}
