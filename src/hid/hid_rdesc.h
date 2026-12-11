// src/hid/hid_rdesc.h — HID report descriptor parser into a field table, and
// field values out of a report. One HidRdesc per device.
//
// Short items only. Tracks the globals/locals state machine and allocates
// input-report bits in declaration order; Constant and Array items advance
// the bit cursor without creating fields, Output/Feature items don't touch
// it. The bit cursor math here is the load-bearing part: one miscounted
// padding field shifts everything after it — the drivers log the whole
// table so a misparse is visible on first plug.
//
// Fields kept (Input items with the Variable bit):
//   HID_FK_BTN    Button page, 1 bit, usages 1-255 (id = the usage)
//   HID_FK_HAT    Generic Desktop Hat Switch, 2-8 bits (id = hat index)
//   HID_FK_AXIS   Generic Desktop X..Dial (0x30-0x37), 2-16 bits (id = usage)
//   HID_FK_WHEEL  Generic Desktop Wheel (0x38), 2-16 bits (id = 0x38)
// Each field carries its report ID, the application collection it sits in
// (HID_APP_*) and whether the Input item says Relative (HID_FLD_REL).
//
// Header-only, plain C++, no platform headers. No firmware file includes it:
// only the driver modules that parse descriptors do.

#pragma once

#include <stdint.h>
#include <string.h>

#define HID_RDESC_BYTES_MAX  512   // the longest report descriptor a driver reads
#define HID_RDESC_MAX_FIELDS 40
#define HID_RDESC_MAX_USAGES 32
#define HID_RDESC_MAX_REPIDS 4
#define HID_RDESC_GSTACK     4     // Push / Pop depth
#define HID_RDESC_CSTACK     8     // collection depth whose application is restored

enum { HID_FK_BTN = 0, HID_FK_HAT = 1, HID_FK_AXIS = 2, HID_FK_WHEEL = 3 };

// The application collection a field sits in: the Generic Desktop usage of
// that collection; 0 outside one, or for a collection of another page.
#define HID_APP_POINTER  0x01
#define HID_APP_MOUSE    0x02
#define HID_APP_JOYSTICK 0x04
#define HID_APP_GAMEPAD  0x05
#define HID_APP_KEYBOARD 0x06
#define HID_APP_KEYPAD   0x07

#define HID_FLD_INV 0x01   // axis: flip the normalized value (set by a fabricated table)
#define HID_FLD_EXT 0x02   // state written by a transport's mode handler, not extraction
#define HID_FLD_REL 0x04   // the Input item says Relative

#define HID_FIELD_ABSENT ((int32_t)0x80000000)

struct HidField {
    uint8_t  kind;      // HID_FK_*
    uint8_t  rep_id;    // 0 when the device uses no report IDs
    uint8_t  bit_size;
    uint8_t  id;        // BTN: button number; AXIS, WHEEL: usage; HAT: index
    uint8_t  flags;     // HID_FLD_*
    uint8_t  app;       // HID_APP_*, or 0
    uint16_t bit_off;   // within the payload (after the ID byte, if any)
    int32_t  lmin, lmax;
};

struct HidRdesc {
    HidField fields[HID_RDESC_MAX_FIELDS];
    int      nfields;
    bool     has_repid;   // the device's reports start with an ID byte
};

// Parses `len` bytes at `d` into `rd`. False, with *err naming the reason,
// when the descriptor holds a long item or a truncated item, uses more than
// HID_RDESC_MAX_REPIDS report IDs, describes a report over 2048 bits, or
// yields no field.
static inline bool hid_rdesc_parse(HidRdesc* rd, const uint8_t* d, uint16_t len,
                                   const char** err) {
    struct Globals {
        uint16_t page;
        int32_t  lmin, lmax;
        uint32_t lmax_raw;
        uint8_t  rsize, rep_id;
        uint16_t rcount;
    };
    Globals g; memset(&g, 0, sizeof(g));
    Globals stk[HID_RDESC_GSTACK]; int sp = 0;
    uint32_t usages[HID_RDESC_MAX_USAGES]; int nus = 0;
    uint32_t umin = 0; bool have_umin = false;
    struct { uint8_t id; uint16_t bits; } cur[HID_RDESC_MAX_REPIDS];
    int ncur = 0, nhats = 0;
    // Each open collection keeps the application it was opened in, so End
    // Collection restores it.
    uint8_t cstk[HID_RDESC_CSTACK]; int csp = 0;
    uint8_t app = 0;

    rd->nfields   = 0;
    rd->has_repid = false;

    const uint8_t* p   = d;
    const uint8_t* end = d + len;
    while (p < end) {
        uint8_t pre = *p++;
        if (pre == 0xFE) { *err = "long item"; return false; }
        uint8_t tag  = pre >> 4;
        uint8_t type = (pre >> 2) & 3;
        uint8_t sz   = pre & 3;
        if (sz == 3) sz = 4;
        if (p + sz > end) { *err = "truncated item"; return false; }
        uint32_t v = 0;
        for (uint8_t i = 0; i < sz; i++) v |= (uint32_t)p[i] << (8 * i);
        int32_t sv = 0;
        if      (sz == 1) sv = (int8_t)v;
        else if (sz == 2) sv = (int16_t)v;
        else              sv = (int32_t)v;
        p += sz;

        if (type == 1) {                                   // Global
            switch (tag) {
                case 0x0: g.page  = (uint16_t)v; break;
                case 0x1: g.lmin  = sv; break;
                case 0x2: g.lmax  = sv; g.lmax_raw = v; break;
                case 0x7: g.rsize = (uint8_t)v; break;
                case 0x8: g.rep_id = (uint8_t)v; rd->has_repid = true; break;
                case 0x9: g.rcount = (uint16_t)v; break;
                case 0xA: if (sp < HID_RDESC_GSTACK) stk[sp++] = g; break;
                case 0xB: if (sp > 0) g = stk[--sp]; break;
                default:  break;
            }
        } else if (type == 2) {                            // Local
            // 4-byte usages carry their page in the high 16 bits.
            uint32_t qu = (sz == 4) ? v : (((uint32_t)g.page << 16) | v);
            switch (tag) {
                case 0x0:
                    if (nus < HID_RDESC_MAX_USAGES) usages[nus++] = qu;
                    break;
                case 0x1: umin = qu; have_umin = true; break;
                case 0x2:
                    if (have_umin) {
                        for (uint32_t u = umin; u <= qu && nus < HID_RDESC_MAX_USAGES; u++)
                            usages[nus++] = u;
                        have_umin = false;
                    }
                    break;
                default: break;
            }
        } else if (type == 0) {                            // Main
            if (tag == 0xA) {                              // Collection
                if (csp < HID_RDESC_CSTACK) cstk[csp] = app;
                csp++;
                if (v == 0x01) {                           // Application
                    uint32_t u = (nus > 0) ? usages[0] : 0;
                    app = ((u >> 16) == 0x01 && (u & 0xFFFF) <= 0xFF)
                              ? (uint8_t)(u & 0xFF) : 0;
                }
            } else if (tag == 0xC) {                       // End Collection
                if (csp > 0) {
                    csp--;
                    if (csp < HID_RDESC_CSTACK) app = cstk[csp];
                }
            } else if (tag == 0x8) {                       // Input
                int ci = -1;
                for (int i = 0; i < ncur; i++)
                    if (cur[i].id == g.rep_id) { ci = i; break; }
                if (ci < 0) {
                    if (ncur >= HID_RDESC_MAX_REPIDS) { *err = "too many report ids"; return false; }
                    cur[ncur].id = g.rep_id; cur[ncur].bits = 0; ci = ncur++;
                }
                bool constant = (v & 1) != 0;
                bool variable = (v & 2) != 0;
                bool relative = (v & 4) != 0;
                // 0xFF-style unsigned logical max sign-extends negative;
                // when lmin >= 0 the field is unsigned — use the raw value.
                int32_t lmax = g.lmax;
                if (g.lmin >= 0 && lmax < g.lmin) lmax = (int32_t)g.lmax_raw;

                if (constant || !variable) {
                    // Padding, or array-style fields not mapped: the bits
                    // are consumed either way.
                    cur[ci].bits = (uint16_t)(cur[ci].bits + g.rsize * g.rcount);
                } else {
                    for (uint16_t k = 0; k < g.rcount; k++) {
                        uint32_t u = 0;
                        if (nus > 0)
                            u = usages[(k < (uint16_t)nus) ? k : (uint16_t)(nus - 1)];
                        uint16_t up = (uint16_t)(u >> 16);
                        uint16_t us = (uint16_t)(u & 0xFFFF);
                        int kind = -1; uint8_t id = 0;
                        if (up == 0x09 && g.rsize == 1 && us >= 1 && us <= 0xFF) {
                            kind = HID_FK_BTN;   id = (uint8_t)us;
                        } else if (up == 0x01 && us == 0x39 &&
                                   g.rsize >= 2 && g.rsize <= 8) {
                            kind = HID_FK_HAT;   id = (uint8_t)nhats++;
                        } else if (up == 0x01 && us >= 0x30 && us <= 0x37 &&
                                   g.rsize >= 2 && g.rsize <= 16 && lmax > g.lmin) {
                            kind = HID_FK_AXIS;  id = (uint8_t)us;
                        } else if (up == 0x01 && us == 0x38 &&
                                   g.rsize >= 2 && g.rsize <= 16 && lmax > g.lmin) {
                            kind = HID_FK_WHEEL; id = (uint8_t)us;
                        }
                        if (kind >= 0 && rd->nfields < HID_RDESC_MAX_FIELDS) {
                            HidField* f = &rd->fields[rd->nfields++];
                            f->kind     = (uint8_t)kind;
                            f->rep_id   = g.rep_id;
                            f->bit_off  = cur[ci].bits;
                            f->bit_size = g.rsize;
                            f->id       = id;
                            f->flags    = relative ? HID_FLD_REL : 0;
                            f->app      = app;
                            f->lmin     = g.lmin;
                            f->lmax     = lmax;
                        }
                        cur[ci].bits = (uint16_t)(cur[ci].bits + g.rsize);
                    }
                }
                if (cur[ci].bits > 2048) { *err = "bit cursor overflow"; return false; }
            }
            // Every Main item (Input/Output/Feature/Collection/End) resets
            // the locals; Output/Feature never touch the input cursors.
            nus = 0; have_umin = false;
        }
    }
    if (rd->nfields == 0) { *err = "no usable fields"; return false; }
    return true;
}

// A report's ID and payload: with report IDs the first byte is the ID and
// the payload follows it; without them the ID is 0 and the payload is the
// whole report. False for an empty report from a device with report IDs.
static inline bool hid_report_split(const HidRdesc* rd, const uint8_t* r, uint32_t len,
                                    uint8_t* rep_id, const uint8_t** payload,
                                    uint32_t* plen) {
    if (rd->has_repid) {
        if (len < 1) return false;
        *rep_id = r[0]; *payload = r + 1; *plen = len - 1;
    } else {
        *rep_id = 0; *payload = r; *plen = len;
    }
    return true;
}

static inline uint32_t hid_get_bits(const uint8_t* r, uint32_t len, uint16_t off, uint8_t n) {
    uint32_t v = 0;
    for (uint8_t i = 0; i < n; i++) {
        uint16_t b  = (uint16_t)(off + i);
        uint32_t by = b >> 3;
        if (by >= len) break;
        v |= (uint32_t)((r[by] >> (b & 7)) & 1) << i;
    }
    return v;
}

// A field's raw value (sign-extended when its logical minimum is negative)
// from the payload of the report with ID `rep_id`, or HID_FIELD_ABSENT when
// that report does not carry the field (another ID, or too short).
static inline int32_t hid_field_value(const HidField* f, uint8_t rep_id,
                                      const uint8_t* payload, uint32_t len) {
    if (f->rep_id != rep_id) return HID_FIELD_ABSENT;
    if ((uint32_t)((f->bit_off + f->bit_size + 7) >> 3) > len) return HID_FIELD_ABSENT;
    uint32_t raw = hid_get_bits(payload, len, f->bit_off, f->bit_size);
    int32_t v = (int32_t)raw;
    if (f->lmin < 0 && f->bit_size < 32) {
        uint32_t sb = 1u << (f->bit_size - 1);
        if (raw & sb) v = (int32_t)(raw - (sb << 1));
    }
    return v;
}
