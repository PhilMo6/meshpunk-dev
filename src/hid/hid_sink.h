// src/hid/hid_sink.h — where the shared HID interpreters (hid_pad.h,
// hid_mouse.h, hid_kbd.h) send what they decode. The transport fills one
// HidSink per device; the USB drivers fill it with their UsbHostApi calls
// and pass ctx 0.
//
// Header-only, plain C++, no platform headers. Members are only ever
// appended: the drivers fill the struct positionally, and a member a driver
// leaves out is NULL (an interpreter it does not use may need it).
// hid_kbd.h needs kbd_nav and mods; hid_pad.h and hid_mouse.h do not.

#pragma once

#include <stdint.h>

struct HidSink {
    void* ctx;   // handed back to every call but log

    // A key edge for the running module (the firmware's key code space).
    void (*key)(void* ctx, uint8_t code, bool pressed);

    // The keys this device holds now, for the UI (its held-key image).
    void (*set_held)(void* ctx, const bool held[128], int n);

    // Focus steps and a click for the UI.
    void (*nav)(void* ctx, int up, int down, int left, int right, int click);

    // A mouse's state: motion and wheel notches since the previous call, the
    // buttons held (bit 0 left, bit 1 right, bit 2 middle).
    void (*pointer)(void* ctx, int dx, int dy, int wheel, uint32_t buttons);

    // True while a module runs: key edges go to it, not to the UI.
    bool (*module_active)(void* ctx);

    // Milliseconds since boot.
    uint32_t (*ticks_ms)(void* ctx);

    // A gamepad event for the Gamepad app's mapping feed: 'E', kind, id, value.
    void (*event)(void* ctx, const uint8_t* e, uint32_t n);

    // A line for the transport's log, printf-style.
    void (*log)(const char* fmt, ...);

    // A keyboard's arrow steps for the UI (in a text field they move its
    // text cursor, elsewhere the focus).
    void (*kbd_nav)(void* ctx, int up, int down, int left, int right);

    // A keyboard's modifier levels held now: bit 0 Shift, 1 Ctrl, 2 Alt,
    // 3 Sym.
    void (*mods)(void* ctx, uint32_t levels);
};
