// src/hid/hid_pad.h — a gamepad interpreter over a field table (hid_rdesc.h).
// One HidPad per device.
//
// Per input report it extracts every button, hat and axis field, normalizes
// it (axes -> 0..255, hats -> dir 0-7 or 0xFF null), sends a 4-byte event on
// every field state change ('E', kind, id, val) — the Gamepad app's mapping
// feed — and evaluates the mapping rules:
//
// conf format (text, one rule per line, numbers hex, '#' comments):
//   BTN <n> <code>            button n (descriptor numbering, 1-based)
//   HAT <dir> <code>          dir 0-7 clockwise from up; cardinal (even)
//                             dirs match +-45° so dpad diagonals fire both
//                             components; diagonal (odd) dirs match exactly
//   AX <usage> <half> <code>  axis by usage (30=X 31=Y 32=Z 33=Rx 34=Ry
//                             35=Rz 36=Slider 37=Dial); half L or H; held
//                             when deflected past the midpoint between the
//                             axis's rest value (first report) and that rail
// Old byte-oriented rules (B/H/T lines) are ignored and counted in the log.
//
// With no conf, a DEFAULT mapping is generated from the fields the pad
// actually has (hid_pad_gen_defaults).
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

#define HID_PAD_MAX_RULES    32
#define HID_PAD_MAX_HELD     16
#define HID_PAD_REPEAT_DELAY 400   // ms a focus step is held before it repeats
#define HID_PAD_REPEAT_MS    150   // ms between repeats

struct HidPadRule {
    uint8_t kind;    // HID_FK_BTN, _HAT or _AXIS
    uint8_t id;      // BTN: button number; AXIS: usage; HAT: unused
    uint8_t p;       // HAT: dir 0-7; AXIS: 0=low 1=high
    uint8_t code;
    int8_t  fidx;    // bound field index, -1 = unbound (rule inert)
};

struct HidPad {
    HidRdesc   tab;    // parsed by hid_rdesc_parse, or filled by the transport
    HidPadRule rules[HID_PAD_MAX_RULES];
    int        nrules;
    bool       defaults;   // the rules are hid_pad_gen_defaults'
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

// ── Conf parsing / defaults / binding ────────────────────────────────────────

static inline int hid_pad_hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static inline int hid_pad_hextok(const char** p) {
    const char* s = *p;
    while (*s == ' ' || *s == '\t') s++;
    int v = -1, d;
    while ((d = hid_pad_hexval(*s)) >= 0) { v = (v < 0 ? 0 : v * 16) + d; s++; }
    *p = s;
    return v;
}

// Case-insensitive keyword at p, with a word boundary after it.
static inline bool hid_pad_word_at(const char* p, const char* w) {
    while (*w) {
        char c = *p++;
        if (c >= 'a' && c <= 'z') c = (char)(c - 32);
        if (c != *w++) return false;
    }
    char c = *p;
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
        (c >= '0' && c <= '9')) return false;
    return true;
}

static inline void hid_pad_rule_add(HidPad* pd, uint8_t kind, uint8_t id, uint8_t pp,
                                    uint8_t code) {
    if (pd->nrules >= HID_PAD_MAX_RULES) return;
    HidPadRule* ru = &pd->rules[pd->nrules++];
    ru->kind = kind;
    ru->id   = id;
    ru->p    = pp;
    ru->code = code;
    ru->fidx = -1;
}

static inline void hid_pad_parse_conf(HidPad* pd, const char* conf, int* old_lines) {
    const char* p = conf;
    while (*p && pd->nrules < HID_PAD_MAX_RULES) {
        while (*p == ' ' || *p == '\t') p++;
        if (hid_pad_word_at(p, "BTN")) {
            const char* q = p + 3;
            int n = hid_pad_hextok(&q), code = hid_pad_hextok(&q);
            if (n >= 1 && n < 256 && code > 0 && code < 256)
                hid_pad_rule_add(pd, HID_FK_BTN, (uint8_t)n, 0, (uint8_t)code);
        } else if (hid_pad_word_at(p, "HAT")) {
            const char* q = p + 3;
            int dir = hid_pad_hextok(&q), code = hid_pad_hextok(&q);
            if (dir >= 0 && dir <= 7 && code > 0 && code < 256)
                hid_pad_rule_add(pd, HID_FK_HAT, 0, (uint8_t)dir, (uint8_t)code);
        } else if (hid_pad_word_at(p, "AX")) {
            const char* q = p + 2;
            int usage = hid_pad_hextok(&q);
            while (*q == ' ' || *q == '\t') q++;
            int half = (*q == 'H' || *q == 'h') ? 1
                     : (*q == 'L' || *q == 'l') ? 0 : -1;
            if (half >= 0) q++;
            int code = hid_pad_hextok(&q);
            if (usage >= 0x30 && usage <= 0x37 && half >= 0 &&
                code > 0 && code < 256)
                hid_pad_rule_add(pd, HID_FK_AXIS, (uint8_t)usage, (uint8_t)half, (uint8_t)code);
        } else if (*p == 'B' || *p == 'b' || *p == 'H' || *p == 'h' ||
                   *p == 'T' || *p == 't') {
            (*old_lines)++;                  // pre-descriptor rule format
        }
        while (*p && *p != '\n') p++;        // '#' and blank lines skip here
        if (*p == '\n') p++;
    }
}

// Default mapping (no conf): Phil's baseline profile — dpad -> WASD,
// sticks -> trackball nav, buttons -> Enter/'m'/'n'/'e'/Space/Click/
// Backspace/Enter. Only rules whose control exists on the pad are
// generated. Mirrored by DEFAULT_RULES in the Gamepad app
// (meshpunk-apps-dev/apps/Gamepad/main.lua) — KEEP THE TWO IN SYNC.
static inline void hid_pad_gen_defaults(HidPad* pd) {
    bool hat_done = false, x_done = false, y_done = false;
    static const uint8_t btn_map[][2] = {
        { 0x01, 0x0D },   // Enter
        { 0x02, 0x6D },   // 'm'
        { 0x03, 0x6E },   // 'n'
        { 0x04, 0x65 },   // 'e'
        { 0x06, 0x20 },   // Space
        { 0x08, 0x85 },   // Click
        { 0x09, 0x08 },   // Backspace
        { 0x0A, 0x0D },   // Enter
        { 0x0C, 0x77 },   // 'w'  (Xbox dpad up — buttons 12-15)
        { 0x0D, 0x73 },   // 's'  (dpad down)
        { 0x0E, 0x61 },   // 'a'  (dpad left)
        { 0x0F, 0x64 },   // 'd'  (dpad right)
    };
    for (int i = 0; i < pd->tab.nfields; i++) {
        const HidField* f = &pd->tab.fields[i];
        if (f->kind == HID_FK_HAT && !hat_done) {
            hat_done = true;
            hid_pad_rule_add(pd, HID_FK_HAT, 0, 0, 0x77);    // up    -> 'w'
            hid_pad_rule_add(pd, HID_FK_HAT, 0, 2, 0x64);    // right -> 'd'
            hid_pad_rule_add(pd, HID_FK_HAT, 0, 4, 0x73);    // down  -> 's'
            hid_pad_rule_add(pd, HID_FK_HAT, 0, 6, 0x61);    // left  -> 'a'
        } else if (f->kind == HID_FK_AXIS && f->id == 0x30 && !x_done) {
            x_done = true;
            hid_pad_rule_add(pd, HID_FK_AXIS, 0x30, 0, 0x83);    // X low  -> trackball left
            hid_pad_rule_add(pd, HID_FK_AXIS, 0x30, 1, 0x84);    // X high -> trackball right
        } else if (f->kind == HID_FK_AXIS && f->id == 0x31 && !y_done) {
            y_done = true;
            hid_pad_rule_add(pd, HID_FK_AXIS, 0x31, 0, 0x81);    // Y low  -> trackball up
            hid_pad_rule_add(pd, HID_FK_AXIS, 0x31, 1, 0x82);    // Y high -> trackball down
        } else if (f->kind == HID_FK_BTN) {
            for (unsigned m = 0; m < sizeof(btn_map) / sizeof(btn_map[0]); m++) {
                if (btn_map[m][0] == f->id) {
                    hid_pad_rule_add(pd, HID_FK_BTN, f->id, 0, btn_map[m][1]);
                    break;
                }
            }
        }
    }
}

static inline void hid_pad_bind_rules(HidPad* pd, const HidSink* s, const char* tag) {
    for (int i = 0; i < pd->nrules; i++) {
        HidPadRule* ru = &pd->rules[i];
        ru->fidx = -1;
        for (int j = 0; j < pd->tab.nfields; j++) {
            const HidField* f = &pd->tab.fields[j];
            if (f->kind != ru->kind) continue;
            if (ru->kind == HID_FK_HAT || f->id == ru->id) {   // first hat wins
                ru->fidx = (int8_t)j;
                break;
            }
        }
        if (ru->fidx < 0)
            s->log("%s: rule for missing control ignored (kind %u id %02X)",
                   tag, ru->kind, ru->id);
    }
}

// The rules: the conf's when it holds any (conf may be null), else the
// defaults; bound to the fields and logged.
static inline void hid_pad_load_rules(HidPad* pd, const char* conf, const HidSink* s,
                                      const char* tag) {
    pd->nrules = 0;
    pd->defaults = false;
    int old_lines = 0;
    if (conf) hid_pad_parse_conf(pd, conf, &old_lines);
    if (old_lines)
        s->log("%s: %d old-format rule line(s) ignored - remap in the app",
               tag, old_lines);
    if (pd->nrules == 0) {
        hid_pad_gen_defaults(pd);
        pd->defaults = true;
    }
    hid_pad_bind_rules(pd, s, tag);
    s->log("%s: %d rule(s)%s", tag, pd->nrules,
           pd->defaults ? " (default mapping - Gamepad app customizes)" : "");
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

static inline bool hid_pad_hat_match(uint8_t dir, uint8_t st) {
    if (st > 7) return false;                   // null / centered
    if (dir & 1) return st == dir;              // diagonal: exact
    return st == dir || st == ((uint8_t)(dir + 1) & 7)
                     || st == ((uint8_t)(dir + 7) & 7);
}

static inline void hid_pad_event(const HidSink* s, uint8_t kind, uint8_t id, uint8_t val) {
    uint8_t e[4] = { 'E', kind, id, val };
    s->event(s->ctx, e, 4);
}

// A field's state set by the transport (a HID_FLD_EXT field, such as a guide
// button that arrives in its own message); an event when it changes.
static inline void hid_pad_set_state(HidPad* pd, int fidx, uint8_t ns, const HidSink* s) {
    if (fidx < 0 || fidx >= pd->tab.nfields) return;
    if (ns != pd->fstate[fidx]) {
        pd->fstate[fidx] = ns;
        hid_pad_event(s, pd->tab.fields[fidx].kind, pd->tab.fields[fidx].id, ns);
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
            hid_pad_event(s, f->kind, f->id, ns);
        }
    }
}

// The rules against the field states: the held image to the UI, and edges
// for the codes that went down or up since the previous evaluation.
static inline void hid_pad_eval(HidPad* pd, const HidSink* s) {
    // Evaluate rules -> desired held-code set (deduped).
    uint8_t want[HID_PAD_MAX_HELD];
    int nwant = 0;
    for (int i = 0; i < pd->nrules && nwant < HID_PAD_MAX_HELD; i++) {
        const HidPadRule* ru = &pd->rules[i];
        if (ru->fidx < 0) continue;
        uint8_t st = pd->fstate[ru->fidx];
        bool hit;
        if      (ru->kind == HID_FK_BTN) hit = (st == 1);
        else if (ru->kind == HID_FK_HAT) hit = hid_pad_hat_match(ru->p, st);
        else                             hit = (st == (uint8_t)(ru->p ? 2 : 1));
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
