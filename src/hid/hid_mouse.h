// src/hid/hid_mouse.h — a mouse interpreter: a report in, one pointer(dx, dy,
// wheel, buttons) call out (hid_sink.h), and (0, 0, 0, 0) at stop. One
// HidMouse per device.
//
// Two layouts:
//   boot    [0] buttons (bit 0 left, bit 1 right, bit 2 middle), [1] dx,
//           [2] dy (both int8), [3] wheel (int8) when the report has a
//           fourth byte
//   report  the fields of the device's report descriptor (hid_rdesc.h):
//           relative X, Y and wheel and buttons 1-3 of one report, in a
//           mouse or pointer application collection
// hid_mouse_use_rdesc picks the report layout only when the descriptor
// gives that report a wheel; the boot layout is the protocol every boot
// mouse declares, and the one it runs in otherwise.
//
// Header-only, plain C++, no platform headers. No firmware file includes it:
// only the driver modules that use it do.

#pragma once

#include <stdint.h>
#include <string.h>
#include "hid_rdesc.h"
#include "hid_sink.h"

struct HidMouse {
    bool     report;      // the report layout (fields below); false = boot layout
    bool     has_repid;   // report layout: the device's reports start with an ID byte
    uint8_t  rep_id;      // report layout: the ID of the report with the fields
    HidField x, y, wheel;
    HidField btn[3];      // buttons 1-3; bit_size 0 = the report has none
};

static inline void hid_mouse_boot(HidMouse* m) {
    memset(m, 0, sizeof(*m));
}

static inline bool hid_mouse_app(const HidField* f) {
    return f->app == HID_APP_MOUSE || f->app == HID_APP_POINTER;
}

// The report layout from a parsed descriptor: relative X and Y in a mouse
// or pointer application collection, a relative wheel in the same report,
// and buttons 1-3 there when it has them. True when all three axes were
// found; false, with *why naming what was missing, leaves `m` unchanged.
static inline bool hid_mouse_use_rdesc(HidMouse* m, const HidRdesc* rd, const char** why) {
    int fx = -1, fy = -1, fw = -1;
    for (int i = 0; i < rd->nfields; i++) {
        const HidField* f = &rd->fields[i];
        if (f->kind == HID_FK_AXIS && f->id == 0x30 && (f->flags & HID_FLD_REL) &&
            hid_mouse_app(f)) { fx = i; break; }
    }
    if (fx < 0) { *why = "no relative X in a mouse collection"; return false; }
    uint8_t id = rd->fields[fx].rep_id;
    for (int i = 0; i < rd->nfields; i++) {
        const HidField* f = &rd->fields[i];
        if (f->rep_id != id || !(f->flags & HID_FLD_REL)) continue;
        if (fy < 0 && f->kind == HID_FK_AXIS  && f->id == 0x31 && hid_mouse_app(f)) fy = i;
        if (fw < 0 && f->kind == HID_FK_WHEEL && hid_mouse_app(f)) fw = i;
    }
    if (fy < 0) { *why = "no relative Y beside X"; return false; }
    if (fw < 0) { *why = "no wheel in the mouse report"; return false; }

    memset(m, 0, sizeof(*m));
    m->report    = true;
    m->has_repid = rd->has_repid;
    m->rep_id    = id;
    m->x     = rd->fields[fx];
    m->y     = rd->fields[fy];
    m->wheel = rd->fields[fw];
    for (int i = 0; i < rd->nfields; i++) {
        const HidField* f = &rd->fields[i];
        if (f->kind == HID_FK_BTN && f->rep_id == id && f->id >= 1 && f->id <= 3 &&
            hid_mouse_app(f) && m->btn[f->id - 1].bit_size == 0)
            m->btn[f->id - 1] = *f;
    }
    return true;
}

// The bytes a report must hold for the report layout to read every field it
// uses, the ID byte included.
static inline uint32_t hid_mouse_report_bytes(const HidMouse* m) {
    const HidField* fs[6] = { &m->x, &m->y, &m->wheel, &m->btn[0], &m->btn[1], &m->btn[2] };
    uint32_t end = 0;
    for (int i = 0; i < 6; i++) {
        if (fs[i]->bit_size == 0) continue;
        uint32_t e = (uint32_t)(fs[i]->bit_off + fs[i]->bit_size + 7) >> 3;
        if (e > end) end = e;
    }
    return end + (m->has_repid ? 1 : 0);
}

// One input report to the sink. Boot layout: reports shorter than 3 bytes
// are dropped. Report layout: a report with another ID is dropped (the
// device's other functions), and so is one too short for the axes.
static inline void hid_mouse_report(const HidMouse* m, const uint8_t* r, uint32_t len,
                                    const HidSink* s) {
    if (!m->report) {
        if (len < 3) return;
        int8_t wheel = (len >= 4) ? (int8_t)r[3] : 0;
        s->pointer(s->ctx, (int8_t)r[1], (int8_t)r[2], wheel, r[0] & 0x07);
        return;
    }
    uint8_t id = 0;
    const uint8_t* p = r;
    uint32_t plen = len;
    if (m->has_repid) {
        if (len < 1) return;
        id = r[0]; p = r + 1; plen = len - 1;
    }
    if (id != m->rep_id) return;
    int32_t dx = hid_field_value(&m->x, id, p, plen);
    int32_t dy = hid_field_value(&m->y, id, p, plen);
    int32_t dw = hid_field_value(&m->wheel, id, p, plen);
    if (dx == HID_FIELD_ABSENT || dy == HID_FIELD_ABSENT || dw == HID_FIELD_ABSENT) return;
    uint32_t buttons = 0;
    for (int i = 0; i < 3; i++) {
        if (m->btn[i].bit_size == 0) continue;
        int32_t b = hid_field_value(&m->btn[i], id, p, plen);
        if (b != HID_FIELD_ABSENT && (b & 1)) buttons |= 1u << i;
    }
    s->pointer(s->ctx, dx, dy, dw, buttons);
}

// No button stays held after the device goes.
static inline void hid_mouse_stop(const HidSink* s) {
    s->pointer(s->ctx, 0, 0, 0, 0);
}
