// src/hid/hid_pad.h — a gamepad interpreter over a field table (hid_rdesc.h).
// One HidPad per device.
//
// Roles: every control of a pad is given a role named by its place on the
// pad, the same for every pad, mode and transport, so one mapping fits every
// pad: the button roles (hid_role_word: SOUTH = the bottom face button, EAST,
// WEST, NORTH, the shoulders, the d-pad, ...) and the stick axes (LX, LY, RX,
// RY). Which raw control holds which role is the pad's LAYOUT, found by the
// pad's identity in the Gamepad app's files (hid_pad_setup), or given by the
// transport (the Xbox protocols). Without one, a pad's first hat is its d-pad
// and its X and Y axes its left stick; its buttons have no role.
//
// Per input report the pad extracts every button, hat and axis field,
// normalizes it (axes -> 0..255, hats -> dir 0-7 or 0xFF null), sends a
// 5-byte event on every field state change ('E', kind, id, val, role: the
// Gamepad app's feed) and evaluates the mapping rules against the roles.
//
// The Gamepad app's files (text, one item a line, '#' starts a comment):
//   pads (shipped with the app), mypads (the pads the user identified):
//     PAD <USB|BLE> <vid> <pid> <layout> [name]       vid, pid in hex
//     LAYOUT <layout> <control>=<role> ...
//       control  B<n>: button n (decimal, the descriptor's numbering);
//                A<usage>: an axis (hex: 30 X, 31 Y, 32 Z, 33 Rx, 34 Ry,
//                35 Rz, 36 Slider, 37 Dial; hid_rdesc gives Brake as 33 and
//                Accelerator as 34)
//       role     a button: a button role word; an axis: LX LY RX RY (a
//                stick), LT RT (a trigger: L2 / R2 while past its midpoint),
//                DPADX DPADY (a d-pad: low = LEFT / UP); NONE takes the role
//                away
//     The first PAD line of the pad's identity wins, mypads before pads; its
//     layout is every LAYOUT line of that name in the first file holding one.
//   mapping (written by the app; when there is none, defaults, shipped):
//   the rules
//     BTN <role> <code>               held while the button role is pressed
//     AX <LX|LY|RX|RY> <L|H> <code>   held while the stick axis is past the
//                                     midpoint between its rest value (the
//                                     first report) and that rail
//     Codes in hex. A rule line in any other form (the raw-numbered rules of
//     the drivers' old conf files among them) is counted and dropped.
//
// Emitted codes are the firmware pseudo-code space: in a module, key edges
// (sink key, pre-keymap, so launcher bindings apply); in the UI, keyboard
// codes < 0x80 ride the held image (sink set_held) and the trackball codes
// 0x81-0x85 become focus steps and a click (sink nav), the steps repeating
// while held (hid_pad_tick).
//
// Header-only, plain C++, no platform headers. No firmware file includes it:
// only the driver modules that use it do.

#pragma once

#include <stdint.h>
#include <string.h>
#include "hid_rdesc.h"
#include "hid_sink.h"

#define HID_PAD_MAX_RULES    48
#define HID_PAD_MAX_HELD     16
#define HID_PAD_REPEAT_DELAY 400   // ms a focus step is held before it repeats
#define HID_PAD_REPEAT_MS    150   // ms between repeats
#define HID_PAD_EVENT_LEN    5     // 'E', kind, id, val, role

// ── Roles ────────────────────────────────────────────────────────────────────
// Button roles 1-15 are the numbers the Xbox protocols' tables give their
// buttons (the gamepad driver's fab_xusb / fab_gip).

enum {
    HID_ROLE_NONE = 0,
    HID_ROLE_SOUTH, HID_ROLE_EAST, HID_ROLE_WEST, HID_ROLE_NORTH,   // 1-4  the face buttons
    HID_ROLE_L1, HID_ROLE_R1,                                        // 5-6  the shoulders
    HID_ROLE_SELECT, HID_ROLE_START,                                 // 7-8
    HID_ROLE_L3, HID_ROLE_R3,                                        // 9-10 the stick clicks
    HID_ROLE_HOME,                                                   // 11
    HID_ROLE_UP, HID_ROLE_DOWN, HID_ROLE_LEFT, HID_ROLE_RIGHT,       // 12-15 the d-pad
    HID_ROLE_L2, HID_ROLE_R2,                                        // 16-17 the triggers
    HID_ROLE_CAPTURE, HID_ROLE_TOUCH,                                // 18-19 capture, touchpad click
    HID_ROLE_P1, HID_ROLE_P2, HID_ROLE_P3, HID_ROLE_P4,              // 20-23 the rear paddles
    HID_ROLE_COUNT
};

static const char* const hid_role_word[HID_ROLE_COUNT] = {
    "NONE", "SOUTH", "EAST", "WEST", "NORTH", "L1", "R1", "SELECT", "START", "L3", "R3", "HOME",
    "UP", "DOWN", "LEFT", "RIGHT", "L2", "R2", "CAPTURE", "TOUCH", "P1", "P2", "P3", "P4",
};

enum {
    HID_AXR_NONE = 0,
    HID_AXR_LX, HID_AXR_LY, HID_AXR_RX, HID_AXR_RY,   // the sticks
    HID_AXR_LT, HID_AXR_RT,                           // the analog triggers
    HID_AXR_DPADX, HID_AXR_DPADY,                     // a d-pad that reports as axes
    HID_AXR_COUNT
};

static const char* const hid_axr_word[HID_AXR_COUNT] = {
    "NONE", "LX", "LY", "RX", "RY", "LT", "RT", "DPADX", "DPADY",
};

#define HID_HAT_DPAD 1   // a hat field's role: it is the d-pad

// Where a pad's layout came from (HidPad.layout_from).
enum { HID_LAYOUT_NONE = 0, HID_LAYOUT_MYPADS, HID_LAYOUT_PADS, HID_LAYOUT_BUILTIN };

struct HidPadRule {
    uint8_t kind;    // HID_FK_BTN: a button role; HID_FK_AXIS: a stick axis role
    uint8_t role;    // HID_ROLE_* or HID_AXR_LX..HID_AXR_RY
    uint8_t p;       // AXIS: 0 = low, 1 = high
    uint8_t code;
};

struct HidPad {
    HidRdesc   tab;    // parsed by hid_rdesc_parse, or filled by the transport
    uint8_t    frole[HID_RDESC_MAX_FIELDS];      // BTN: HID_ROLE_*; AXIS: HID_AXR_*; HAT: HID_HAT_DPAD
    uint8_t    layout_from;                      // HID_LAYOUT_*
    char       layout[24];                       // its name ("" = none)
    HidPadRule rules[HID_PAD_MAX_RULES];
    int        nrules;
    int        dropped;    // rule lines not understood in the file read last
    bool       defaults;   // the rules came from the defaults file
    // Per-field state: BTN 0/1; HAT dir or 0xFF; AXIS zone 0=center 1=low 2=high.
    uint8_t    fstate[HID_RDESC_MAX_FIELDS];
    uint8_t    frest[HID_RDESC_MAX_FIELDS];      // axis rest (normalized, 1st report)
    bool       frest_ok[HID_RDESC_MAX_FIELDS];
    uint8_t    held[HID_PAD_MAX_HELD];           // codes currently held (deduped)
    int        nheld;
    uint8_t    arrows;                           // bit0..3 up/down/left/right (UI repeat)
    uint32_t   arr_t0, arr_last;
};

// ── Setup ────────────────────────────────────────────────────────────────────

// Empties the field table and drops what the pad held: before a new device's
// table is built.
static inline void hid_pad_begin(HidPad* pd) {
    pd->tab.nfields   = 0;
    pd->tab.has_repid = false;
    pd->nheld  = 0;
    pd->arrows = 0;
}

// Runtime field state once the table is built: buttons up, hats centered,
// axes await their rest value.
static inline void hid_pad_fields_ready(HidPad* pd) {
    for (int i = 0; i < pd->tab.nfields; i++) {
        pd->fstate[i]   = (pd->tab.fields[i].kind == HID_FK_HAT) ? 0xFF : 0;
        pd->frest_ok[i] = false;
    }
}

static inline void hid_pad_log_fields(const HidPad* pd, const HidSink* s, const char* tag) {
    s->log("%s: %d field(s)%s", tag, pd->tab.nfields, pd->tab.has_repid ? " [report IDs]" : "");
    for (int i = 0; i < pd->tab.nfields; i++) {
        const HidField* f = &pd->tab.fields[i];
        const char* kn = (f->kind == HID_FK_BTN)   ? "btn "
                       : (f->kind == HID_FK_HAT)   ? "hat "
                       : (f->kind == HID_FK_WHEEL) ? "whl " : "axis";
        s->log("  %s %02X: rep %u bits %u+%u range %d..%d%s%s",
               kn, f->id, f->rep_id, f->bit_off, f->bit_size,
               (int)f->lmin, (int)f->lmax,
               (f->flags & HID_FLD_INV) ? " inv" : (f->flags & HID_FLD_EXT) ? " ext" : "",
               (f->flags & HID_FLD_REL) ? " rel" : "");
    }
}

// ── Field normalization ──────────────────────────────────────────────────────

static inline uint8_t hid_pad_axis_norm(const HidField* f, int32_t v) {
    if (v < f->lmin) v = f->lmin;
    if (v > f->lmax) v = f->lmax;
    return (uint8_t)(((v - f->lmin) * 255) / (f->lmax - f->lmin));
}

// Zone thresholds sit at the midpoint between rest and each rail, so they're
// far from both rest jitter and the rail; no hysteresis needed in practice.
// A rail-resting axis (trigger) only has the opposite zone.
static inline uint8_t hid_pad_axis_zone(uint8_t norm, uint8_t rest) {
    if (rest >= 0x20 && norm <= (uint8_t)(rest / 2)) return 1;
    uint8_t hi = (uint8_t)(rest + (uint8_t)((255 - rest) / 2));
    if (rest <= 0xE0 && norm >= hi) return 2;
    return 0;
}

// ── Text: tokens and words ───────────────────────────────────────────────────

static inline bool hid_pad_tok_end(char c) {
    return c == 0 || c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '#';
}

static inline const char* hid_pad_skip_ws(const char* p) {
    while (*p == ' ' || *p == '\t') p++;
    return p;
}

static inline const char* hid_pad_skip_tok(const char* p) {
    while (!hid_pad_tok_end(*p)) p++;
    return p;
}

// True when the token at p (up to white space, a comment or the end) is w,
// case ignored.
static inline bool hid_pad_tok_is(const char* p, const char* w) {
    while (*w) {
        char c = *p++, d = *w++;
        if (c >= 'a' && c <= 'z') c = (char)(c - 32);
        if (d >= 'a' && d <= 'z') d = (char)(d - 32);
        if (c != d) return false;
    }
    return hid_pad_tok_end(*p);
}

// The index of the token at p in words[0..n), or -1.
static inline int hid_pad_word_index(const char* p, const char* const* words, int n) {
    for (int i = 0; i < n; i++)
        if (hid_pad_tok_is(p, words[i])) return i;
    return -1;
}

static inline int hid_pad_hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// The hex number at *p (white space before it skipped), *p moved past it;
// -1 when there is none.
static inline int hid_pad_hextok(const char** p) {
    const char* s = hid_pad_skip_ws(*p);
    int v = -1, d;
    while ((d = hid_pad_hexval(*s)) >= 0 && v < 0x100000) { v = (v < 0 ? 0 : v * 16) + d; s++; }
    *p = s;
    return v;
}

// The token at p into out (cap bytes with the NUL); the position after it.
static inline const char* hid_pad_tok_copy(const char* p, char* out, int cap) {
    int n = 0;
    while (!hid_pad_tok_end(*p)) {
        if (n < cap - 1) out[n++] = *p;
        p++;
    }
    out[n] = 0;
    return p;
}

// ── Layouts ──────────────────────────────────────────────────────────────────

// The roles every pad has without a layout: its first hat is the d-pad, its
// X and Y axes are the left stick.
static inline void hid_pad_roles_base(HidPad* pd) {
    bool hat = false;
    for (int i = 0; i < pd->tab.nfields; i++) {
        const HidField* f = &pd->tab.fields[i];
        uint8_t r = HID_ROLE_NONE;
        if (f->kind == HID_FK_HAT && !hat)                    { r = HID_HAT_DPAD; hat = true; }
        else if (f->kind == HID_FK_AXIS && f->id == 0x30)     r = HID_AXR_LX;
        else if (f->kind == HID_FK_AXIS && f->id == 0x31)     r = HID_AXR_LY;
        pd->frole[i] = r;
    }
    pd->layout_from = HID_LAYOUT_NONE;
    pd->layout[0] = 0;
}

// A layout's items (the text after "LAYOUT <name>"): each B<n>=<role> and
// A<usage>=<role> gives the fields it names their role. Returns the items
// applied; *bad counts the items not understood.
static inline int hid_pad_layout_apply(HidPad* pd, const char* p, int* bad) {
    int n = 0;
    for (;;) {
        p = hid_pad_skip_ws(p);
        if (hid_pad_tok_end(*p)) break;
        const char* tok = p;
        p = hid_pad_skip_tok(p);
        bool ok = false;
        if (tok[0] == 'B' || tok[0] == 'b') {
            const char* q = tok + 1;
            int num = 0, digits = 0;
            while (*q >= '0' && *q <= '9' && digits < 3) { num = num * 10 + (*q - '0'); q++; digits++; }
            const int r = (digits && *q == '=') ? hid_pad_word_index(q + 1, hid_role_word, HID_ROLE_COUNT) : -1;
            if (r >= 0 && num >= 1 && num <= 255) {
                ok = true;
                for (int i = 0; i < pd->tab.nfields; i++)
                    if (pd->tab.fields[i].kind == HID_FK_BTN && pd->tab.fields[i].id == num)
                        pd->frole[i] = (uint8_t)r;
            }
        } else if (tok[0] == 'A' || tok[0] == 'a') {
            const char* q = tok + 1;
            const int u = hid_pad_hextok(&q);
            const int r = (*q == '=') ? hid_pad_word_index(q + 1, hid_axr_word, HID_AXR_COUNT) : -1;
            if (r >= 0 && u >= 0x30 && u <= 0x37) {
                ok = true;
                for (int i = 0; i < pd->tab.nfields; i++)
                    if (pd->tab.fields[i].kind == HID_FK_AXIS && pd->tab.fields[i].id == u)
                        pd->frole[i] = (uint8_t)r;
            }
        }
        if (ok) n++;
        else (*bad)++;
    }
    return n;
}

// The search for a pad's layout. Pass 1 reads mypads, then pads, for the
// first PAD line of the pad's identity; pass 2 reads them again for the
// LAYOUT lines of the name it gave, and ends with the first file that holds
// one.
struct HidPadFind {
    uint8_t  pass;          // 1, 2; 3 = done
    uint8_t  cur;           // the file being read in this pass: 0 mypads, 1 pads
    char     transport[4];  // "USB", "BLE"
    uint16_t vid, pid;
    char     layout[24];    // the PAD line's layout name; "" = the pad is not listed
    char     name[40];      // the PAD line's name
    bool     in_file;       // pass 2: the file being read held the layout
    int      applied;       // layout items applied
    int      bad;           // layout items not understood
};

static inline void hid_pad_find_begin(HidPadFind* f, const char* transport, uint16_t vid, uint16_t pid) {
    memset(f, 0, sizeof(*f));
    f->pass = 1;
    for (int i = 0; i < 3 && transport[i]; i++) f->transport[i] = transport[i];
    f->vid = vid;
    f->pid = pid;
}

static inline void hid_pad_find_line(HidPadFind* f, HidPad* pd, const char* line) {
    const char* p = hid_pad_skip_ws(line);
    if (f->pass == 1) {
        if (f->layout[0] || !hid_pad_tok_is(p, "PAD")) return;
        p = hid_pad_skip_ws(hid_pad_skip_tok(p));
        if (!hid_pad_tok_is(p, f->transport)) return;
        p = hid_pad_skip_tok(p);
        const int vid = hid_pad_hextok(&p);
        if (!hid_pad_tok_end(*p)) return;
        const int pid = hid_pad_hextok(&p);
        if (!hid_pad_tok_end(*p) || vid != f->vid || pid != f->pid) return;
        p = hid_pad_skip_ws(p);
        if (hid_pad_tok_end(*p)) return;   // no layout name
        p = hid_pad_skip_ws(hid_pad_tok_copy(p, f->layout, sizeof(f->layout)));
        // The name: the rest of the line, without a comment or trailing space.
        int n = 0;
        while (*p && *p != '#' && *p != '\r' && *p != '\n' && n < (int)sizeof(f->name) - 1) f->name[n++] = *p++;
        while (n > 0 && (f->name[n - 1] == ' ' || f->name[n - 1] == '\t')) n--;
        f->name[n] = 0;
    } else if (f->pass == 2) {
        if (!hid_pad_tok_is(p, "LAYOUT")) return;
        p = hid_pad_skip_ws(hid_pad_skip_tok(p));
        if (!hid_pad_tok_is(p, f->layout)) return;
        f->applied += hid_pad_layout_apply(pd, hid_pad_skip_tok(p), &f->bad);
        f->in_file = true;
    }
}

// After each file of a pass.
static inline void hid_pad_find_file_done(HidPadFind* f, HidPad* pd) {
    if (f->pass == 2 && f->in_file) {
        pd->layout_from = f->cur == 0 ? HID_LAYOUT_MYPADS : HID_LAYOUT_PADS;
        memcpy(pd->layout, f->layout, sizeof(pd->layout));
        f->pass = 3;
    }
    f->cur++;
}

// After both files of a pass.
static inline void hid_pad_find_pass_done(HidPadFind* f) {
    if (f->pass == 1) f->pass = f->layout[0] ? 2 : 3;
    else              f->pass = 3;
    f->cur = 0;
}

// ── Rules ────────────────────────────────────────────────────────────────────

static inline void hid_pad_rules_begin(HidPad* pd) {
    pd->nrules   = 0;
    pd->dropped  = 0;
    pd->defaults = false;
}

static inline void hid_pad_rule_add(HidPad* pd, uint8_t kind, uint8_t role, uint8_t pp, uint8_t code) {
    if (pd->nrules >= HID_PAD_MAX_RULES) { pd->dropped++; return; }
    HidPadRule* ru = &pd->rules[pd->nrules++];
    ru->kind = kind;
    ru->role = role;
    ru->p    = pp;
    ru->code = code;
}

// One line of a mapping or defaults file: a rule is added; a comment or a
// blank line is passed over; any other line is counted in pd->dropped.
static inline void hid_pad_rule_line(HidPad* pd, const char* line) {
    const char* p = hid_pad_skip_ws(line);
    if (hid_pad_tok_end(*p)) return;   // blank, or a comment
    if (hid_pad_tok_is(p, "BTN")) {
        p = hid_pad_skip_ws(hid_pad_skip_tok(p));
        const int r = hid_pad_word_index(p, hid_role_word, HID_ROLE_COUNT);
        p = hid_pad_skip_tok(p);
        const int code = hid_pad_hextok(&p);
        if (r > HID_ROLE_NONE && code > 0 && code < 256 && hid_pad_tok_end(*p)) {
            hid_pad_rule_add(pd, HID_FK_BTN, (uint8_t)r, 0, (uint8_t)code);
            return;
        }
    } else if (hid_pad_tok_is(p, "AX")) {
        p = hid_pad_skip_ws(hid_pad_skip_tok(p));
        const int r = hid_pad_word_index(p, hid_axr_word, HID_AXR_COUNT);
        p = hid_pad_skip_ws(hid_pad_skip_tok(p));
        const int half = hid_pad_tok_is(p, "L") ? 0 : hid_pad_tok_is(p, "H") ? 1 : -1;
        p = hid_pad_skip_tok(p);
        const int code = hid_pad_hextok(&p);
        if (r >= HID_AXR_LX && r <= HID_AXR_RY && half >= 0 && code > 0 && code < 256 &&
            hid_pad_tok_end(*p)) {
            hid_pad_rule_add(pd, HID_FK_AXIS, (uint8_t)r, (uint8_t)half, (uint8_t)code);
            return;
        }
    }
    pd->dropped++;
}

// ── Setup from the Gamepad app's files ───────────────────────────────────────

// A transport's reader of the Gamepad app's files: every line of the file
// `name` (pads, mypads, mapping, defaults) to fn(fctx, line), in order. False
// when the file is not there.
typedef bool (*HidPadReadFn)(void* rctx, const char* name, void (*fn)(void* fctx, const char* line),
                             void* fctx);

struct HidPadLoad {
    HidPad*     pd;
    HidPadFind* f;
};

static inline void hid_pad_find_cb(void* c, const char* line) {
    HidPadLoad* l = (HidPadLoad*)c;
    hid_pad_find_line(l->f, l->pd, line);
}

static inline void hid_pad_rule_cb(void* c, const char* line) {
    hid_pad_rule_line(((HidPadLoad*)c)->pd, line);
}

// The pad's roles and rules, its field table built. rd = the transport's
// reader of the Gamepad app's files, or null when they are not there (the
// transport has logged why). builtin = the layout the transport gives (the
// items after "LAYOUT <name>"), named builtin_name, or null: the pad's own is
// looked up by its identity (transport "USB" / "BLE", vid, pid). The rules
// come from the mapping file (an empty one too: no rules), or from the
// defaults file when there is no mapping file. Logged with tag.
static inline void hid_pad_setup(HidPad* pd, HidPadReadFn rd, void* rctx, const char* transport,
                                 uint16_t vid, uint16_t pid, const char* builtin,
                                 const char* builtin_name, const HidSink* s, const char* tag) {
    hid_pad_roles_base(pd);
    HidPadFind f;
    hid_pad_find_begin(&f, transport, vid, pid);
    HidPadLoad l = { pd, &f };
    if (builtin) {
        f.applied = hid_pad_layout_apply(pd, builtin, &f.bad);
        pd->layout_from = HID_LAYOUT_BUILTIN;
        int n = 0;
        while (builtin_name[n] && n < (int)sizeof(pd->layout) - 1) { pd->layout[n] = builtin_name[n]; n++; }
        pd->layout[n] = 0;
        s->log("%s: layout %s, given by the protocol (%d items)", tag, pd->layout, f.applied);
    } else if (rd) {
        while (f.pass < 3) {
            const uint8_t pass = f.pass;
            for (int k = 0; k < 2 && f.pass == pass; k++) {
                rd(rctx, k == 0 ? "mypads" : "pads", hid_pad_find_cb, &l);
                hid_pad_find_file_done(&f, pd);
            }
            if (f.pass == pass) hid_pad_find_pass_done(&f);
        }
        if (pd->layout_from != HID_LAYOUT_NONE)
            s->log("%s: %s %04X:%04X is %s: layout %s from %s (%d items)", tag, f.transport,
                   (unsigned)vid, (unsigned)pid, f.name[0] ? f.name : "listed", pd->layout,
                   pd->layout_from == HID_LAYOUT_MYPADS ? "mypads" : "pads", f.applied);
        else if (f.layout[0])
            s->log("%s: %s %04X:%04X: no LAYOUT line names %s: its buttons have no role", tag,
                   f.transport, (unsigned)vid, (unsigned)pid, f.layout);
        else
            s->log("%s: %s %04X:%04X is not in the pad list: its buttons have no role until it is "
                   "identified in the Gamepad app", tag, f.transport, (unsigned)vid, (unsigned)pid);
    }
    if (f.bad) s->log("%s: %d layout item(s) not understood", tag, f.bad);

    hid_pad_rules_begin(pd);
    if (!rd) {
        s->log("%s: no rules (no files): the pad sends nothing", tag);
        return;
    }
    if (!rd(rctx, "mapping", hid_pad_rule_cb, &l)) {
        pd->defaults = true;
        if (!rd(rctx, "defaults", hid_pad_rule_cb, &l)) s->log("%s: no defaults file", tag);
    }
    const char* from = pd->defaults ? "defaults" : "mapping";
    if (pd->dropped) s->log("%s: %d line(s) of the %s file not understood, dropped", tag, pd->dropped, from);
    if (pd->nrules) s->log("%s: %d rule(s) from the %s file", tag, pd->nrules, from);
    else            s->log("%s: no rules in the %s file: the pad sends nothing", tag, from);
}

// ── Held-set evaluation + edge routing ───────────────────────────────────────

static inline bool hid_pad_in_set(const uint8_t* set, int n, uint8_t c) {
    for (int i = 0; i < n; i++) if (set[i] == c) return true;
    return false;
}

static inline void hid_pad_route_edge(HidPad* pd, uint8_t code, bool pressed, bool game,
                                      const HidSink* s) {
    if (game) {
        s->key(s->ctx, code, pressed);
        return;
    }
    // UI: arrows step focus (with held-repeat via hid_pad_tick); click = Enter.
    if (code >= 0x81 && code <= 0x84) {
        uint8_t bit = (uint8_t)(1 << (code - 0x81));   // up/down/left/right
        if (pressed) {
            pd->arrows |= bit;
            s->nav(s->ctx, code == 0x81 ? 1 : 0, code == 0x82 ? 1 : 0,
                   code == 0x83 ? 1 : 0, code == 0x84 ? 1 : 0, 0);
            pd->arr_t0 = s->ticks_ms(s->ctx);
            pd->arr_last = pd->arr_t0;
        } else {
            pd->arrows &= (uint8_t)~bit;
        }
    } else if (code == 0x85 && pressed) {
        s->nav(s->ctx, 0, 0, 0, 0, 1);
    }
    // other codes >= 0x80 are module-only; < 0x80 ride the held image
}

static inline void hid_pad_event(const HidSink* s, uint8_t kind, uint8_t id, uint8_t val, uint8_t role) {
    uint8_t e[HID_PAD_EVENT_LEN] = { 'E', kind, id, val, role };
    s->event(s->ctx, e, HID_PAD_EVENT_LEN);
}

// A field's state set by the transport (a HID_FLD_EXT field, such as a guide
// button that arrives in its own message); an event when it changes.
static inline void hid_pad_set_state(HidPad* pd, int fidx, uint8_t ns, const HidSink* s) {
    if (fidx < 0 || fidx >= pd->tab.nfields) return;
    if (ns != pd->fstate[fidx]) {
        pd->fstate[fidx] = ns;
        hid_pad_event(s, pd->tab.fields[fidx].kind, pd->tab.fields[fidx].id, ns, pd->frole[fidx]);
    }
}

// Every button, hat and axis field of the report with ID `rep_id` (payload
// after the ID byte, if any) into its state; an event per state change.
// HID_FLD_EXT fields and wheel fields are left alone.
static inline void hid_pad_extract(HidPad* pd, uint8_t rep_id, const uint8_t* p,
                                   uint32_t plen, const HidSink* s) {
    for (int i = 0; i < pd->tab.nfields; i++) {
        const HidField* f = &pd->tab.fields[i];
        if (f->flags & HID_FLD_EXT) continue;     // fed by a mode handler
        if (f->kind > HID_FK_AXIS) continue;      // not a pad control
        int32_t v = hid_field_value(f, rep_id, p, plen);
        if (v == HID_FIELD_ABSENT) continue;
        uint8_t ns;
        if (f->kind == HID_FK_BTN) {
            ns = (uint8_t)(v & 1);
        } else if (f->kind == HID_FK_HAT) {
            int32_t dir  = v - f->lmin;
            int32_t span = f->lmax - f->lmin + 1;
            if (v < f->lmin || dir >= span || dir > 7) ns = 0xFF;
            else ns = (uint8_t)((span == 4) ? dir * 2 : dir);
        } else {
            uint8_t nv = hid_pad_axis_norm(f, v);
            if (f->flags & HID_FLD_INV) nv = (uint8_t)(255 - nv);
            if (!pd->frest_ok[i]) { pd->frest[i] = nv; pd->frest_ok[i] = true; }
            ns = hid_pad_axis_zone(nv, pd->frest[i]);
        }
        if (ns != pd->fstate[i]) {
            pd->fstate[i] = ns;
            hid_pad_event(s, f->kind, f->id, ns, pd->frole[i]);
        }
    }
}

// The roles' states now: btn[role] pressed; ax[stick axis role] its zone
// (0 centre, 1 low, 2 high). A hat's direction presses its d-pad roles (a
// diagonal presses both); a trigger or d-pad axis away from its rest presses
// its button role.
static inline void hid_pad_role_states(const HidPad* pd, bool btn[HID_ROLE_COUNT],
                                       uint8_t ax[HID_AXR_COUNT]) {
    memset(btn, 0, sizeof(bool) * HID_ROLE_COUNT);
    memset(ax, 0, HID_AXR_COUNT);
    for (int i = 0; i < pd->tab.nfields; i++) {
        const uint8_t r = pd->frole[i];
        if (r == HID_ROLE_NONE) continue;
        const uint8_t st = pd->fstate[i];
        switch (pd->tab.fields[i].kind) {
        case HID_FK_BTN:
            if (st && r < HID_ROLE_COUNT) btn[r] = true;
            break;
        case HID_FK_HAT:
            if (st > 7) break;
            if (st == 7 || st <= 1)  btn[HID_ROLE_UP]    = true;
            if (st >= 1 && st <= 3)  btn[HID_ROLE_RIGHT] = true;
            if (st >= 3 && st <= 5)  btn[HID_ROLE_DOWN]  = true;
            if (st >= 5)             btn[HID_ROLE_LEFT]  = true;
            break;
        case HID_FK_AXIS:
            if (!st) break;
            if (r <= HID_AXR_RY)          ax[r] = st;
            else if (r == HID_AXR_LT)     btn[HID_ROLE_L2] = true;
            else if (r == HID_AXR_RT)     btn[HID_ROLE_R2] = true;
            else if (r == HID_AXR_DPADX)  btn[st == 1 ? HID_ROLE_LEFT : HID_ROLE_RIGHT] = true;
            else if (r == HID_AXR_DPADY)  btn[st == 1 ? HID_ROLE_UP : HID_ROLE_DOWN] = true;
            break;
        default:
            break;
        }
    }
}

// The rules against the roles' states: the held image to the UI, and edges
// for the codes that went down or up since the previous evaluation.
static inline void hid_pad_eval(HidPad* pd, const HidSink* s) {
    bool    btn[HID_ROLE_COUNT];
    uint8_t ax[HID_AXR_COUNT];
    hid_pad_role_states(pd, btn, ax);

    // Evaluate rules -> desired held-code set (deduped).
    uint8_t want[HID_PAD_MAX_HELD];
    int nwant = 0;
    for (int i = 0; i < pd->nrules && nwant < HID_PAD_MAX_HELD; i++) {
        const HidPadRule* ru = &pd->rules[i];
        const bool hit = (ru->kind == HID_FK_BTN) ? btn[ru->role]
                                                  : ax[ru->role] == (uint8_t)(ru->p ? 2 : 1);
        if (hit && !hid_pad_in_set(want, nwant, ru->code)) want[nwant++] = ru->code;
    }

    // UI image: keyboard codes ride the same held-image channel the USB
    // keyboard uses (merged into kb_key_state by keyboard_read_cb), so a
    // pad-mapped key behaves exactly like that key on the T-Deck in the UI
    // (WASD nav, typing, Enter). Codes >= 0x80 (trackball) stay on the
    // nav path in hid_pad_route_edge.
    bool held[128] = {};
    int  nheld = 0;
    for (int i = 0; i < nwant; i++)
        if (want[i] < 128) { held[want[i]] = true; nheld++; }
    s->set_held(s->ctx, held, nheld);

    // Diff vs previous held set -> edges.
    bool game = s->module_active(s->ctx);
    for (int i = 0; i < pd->nheld; i++)
        if (!hid_pad_in_set(want, nwant, pd->held[i]))
            hid_pad_route_edge(pd, pd->held[i], false, game, s);
    for (int i = 0; i < nwant; i++)
        if (!hid_pad_in_set(pd->held, pd->nheld, want[i]))
            hid_pad_route_edge(pd, want[i], true, game, s);
    memcpy(pd->held, want, nwant);
    pd->nheld = nwant;
}

// Releases everything the pad holds (stop, unplug, a lost wireless pad).
static inline void hid_pad_all_up(HidPad* pd, const HidSink* s) {
    static const bool none[128] = {};
    s->set_held(s->ctx, none, 0);
    bool game = s->module_active(s->ctx);
    for (int i = 0; i < pd->nheld; i++) hid_pad_route_edge(pd, pd->held[i], false, game, s);
    pd->nheld = 0;
    pd->arrows = 0;
}

// The held focus steps repeat in the UI: HID_PAD_REPEAT_DELAY after the
// press, then every HID_PAD_REPEAT_MS. Called from the transport's tick.
static inline void hid_pad_tick(HidPad* pd, const HidSink* s) {
    if (!pd->arrows || s->module_active(s->ctx)) return;
    uint32_t now = s->ticks_ms(s->ctx);
    if (now - pd->arr_t0 < HID_PAD_REPEAT_DELAY) return;
    if (now - pd->arr_last < HID_PAD_REPEAT_MS) return;
    pd->arr_last = now;
    s->nav(s->ctx, (pd->arrows & 1) ? 1 : 0, (pd->arrows & 2) ? 1 : 0,
           (pd->arrows & 4) ? 1 : 0, (pd->arrows & 8) ? 1 : 0, 0);
}
