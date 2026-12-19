// blehid.cpp — Bluetooth Input: Bluetooth LE keyboards, mice and gamepads
// on the BLE slot (BLE protocol ABI 3), blehid.bleproto[.rv32].elf.
//
// The protocol owns the central (ble_proto_abi.h) and runs its loop() on
// the slot's own task. Each device is a link: paired once (the app's
// pairing page: _blehid_scan, _blehid_pair), then reconnected whenever it
// comes back (a passive scan while a paired device is away). Its HID
// services' report maps are parsed by the shared src/hid/ code, and its
// reports go through the shared interpreters (hid_kbd.h, hid_mouse.h,
// hid_pad.h) to the slot's input sockets (ProtoInput), the input path the
// USB drivers feed. The module's paired devices are the bonds bond_list
// reports with owner "blehid"; it writes no file. A gamepad's layout (found
// by its PnP ID) and the mapping are the Gamepad app's files (hid_pad.h),
// read from the app's folder, L: first, then S:, into RAM when the protocol
// starts and when the app asks (_blehid_reload).
//
// Plan: plan_2026-12-09_ble_input_protocol_v2.md, section 6.5.

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>

#include "ble_proto_abi.h"
#include "../../src/hid/hid_kbd.h"
#include "../../src/hid/hid_mouse.h"
#include "../../src/hid/hid_pad.h"

extern "C" {
#include <lua.h>
#include <lauxlib.h>
}

#define BH_ID   "blehid"
#define BH_NAME "Bluetooth Input"

#define BH_DEV_MAX   BLE_LINKS_MAX   // devices held at once
#define BH_UNITS     2               // HID services of one device
#define BH_REPORTS   12              // Report characteristics of one device
#define BH_OPS       24              // queued GATT reads / writes of one device
#define BH_FOUND     16              // advertisers the pairing scan lists
#define BH_FEED      64              // gamepad events kept for the app
#define BH_LINE_MAX  320             // the longest line of the Gamepad app's files, + NUL and newline
#define BH_FILES_MAX 16384           // the most of the Gamepad app's four files held in RAM
#define BH_EV_BATCH  16

// Kinds a device offers.
#define BH_KBD   1
#define BH_MOUSE 2
#define BH_PAD   4

// Device states (_blehid_devices state names: kStateName).
enum {
    BH_FREE = 0,     // the slot holds no device
    BH_AWAY,         // paired, not connected
    BH_CONNECTING,   // link_connect runs
    BH_SECURING,     // link_secure: pairing or encryption with the stored key
    BH_DISCOVERING,  // gatt_discover
    BH_READING,      // the read queue
    BH_CONFIG,       // the write queue
    BH_READY,        // reports flow
    BH_FAILED,       // the last attempt failed (reason); the link is gone
};
static const char* const kStateName[] = {
    "free", "away", "connecting", "securing", "discovering",
    "reading", "config", "ready", "failed",
};

// One queued GATT operation.
enum { OP_READ_NAME = 1, OP_READ_PNP, OP_READ_MAP, OP_READ_REF, OP_WRITE_CCCD };
struct BhOp {
    uint8_t  kind;
    uint8_t  idx;        // OP_READ_MAP: unit; OP_READ_REF, OP_WRITE_CCCD: report
    uint16_t handle;
};

struct BhReport {
    uint16_t handle;     // the Report characteristic's value handle
    uint16_t ref;        // its Report Reference descriptor (0 = none)
    uint16_t cccd;       // its Client Characteristic Configuration (0 = none)
    uint8_t  props;
    uint8_t  unit;
    uint8_t  id;         // from the Report Reference
    uint8_t  type;       // 1 input, 2 output, 3 feature (Report Reference)
};

// A HID service. Its report map is parsed as it is read (from the read
// buffer); only the field table is kept.
struct BhUnit {
    uint16_t svc_start, svc_end;
    uint16_t map_handle;
    uint16_t proto_mode;      // Protocol Mode value handle (0 = none)
    uint16_t map_len;         // bytes the map had (0 = not read)
    HidRdesc rd;
    bool     parsed;
};

struct BhDev {
    uint8_t  state;
    uint8_t  addr[6];         // identity address (as bonded)
    uint8_t  addr_type;
    int8_t   link;            // -1 when none
    bool     pairing;         // a new pairing (not a reconnect)
    char     name[33];
    char     reason[48];
    uint32_t passkey;         // 0 = none shown
    uint16_t vid, pid;
    uint8_t  kinds;
    uint32_t t_seen;          // ms: the advertisement that started this connection
    uint32_t t_ready;         // ms: READY (t_ready - t_seen = reconnect time)
    uint32_t t_conn;          // ms: BLE_EV_CONNECT (SECURING began)
    bool     asked;           // SECURING: link_secure was called (the device did not ask first)
    // What a device that does not come back is doing, for the device list
    // (counted since this entry was made: the protocol's start or the pairing).
    uint32_t t_adv;           // ms: its last advertisement heard; 0 = none
    uint16_t tries;           // connection attempts started
    uint16_t refused;         // attempts the central did not start
    uint16_t fails;           // attempts that ended before READY, in a row
    int32_t  last_st;         // how the last of those ended (the event's status)
    uint8_t  ended;           // the link an attempt was given up on, + 1, until that link's
                              // DISCONNECT is read (its reason says why the link ended); 0 = none
    BhUnit   units[BH_UNITS];
    int      nunits;
    BhReport reports[BH_REPORTS];
    int      nrep;
    BhOp     ops[BH_OPS];
    int      nops, op;        // queued, done
    // Interpreters (one of each kind at most).
    int8_t   kbd_unit, mouse_unit, pad_unit;
    HidKbd   kbd;
    HidMouse mouse;
    HidPad   pad;
    HidSink  sink;
    // What this device holds now (merged into the slot's one source).
    bool     held[128];
    uint8_t  mods;
    uint32_t buttons;
};

static const BleHostApi* H = nullptr;
// The device table and the GATT scratch table come from the protocol pool
// in start() (mem_alloc) and go back in stop(): the engine loads a module
// while the protocol it replaces is still loaded, so what the module's
// image holds must fit beside that one; at start() the old one is gone.
static BhDev*   s_dev = nullptr;          // BH_DEV_MAX entries while started
static bool     s_started = false;
static bool     s_central = false;
static bool     s_pair_scan = false;       // the app wants the pairing scan
static bool     s_pair_running = false;    // the pairing scan runs (a connect attempt stops it;
                                           // scans_update starts it again after)
static uint32_t s_pair_seen = 0;           // ms: the app last asked for its results
#define BH_PAIR_IDLE_MS 15000              // unread that long: the app is gone, the scan stops
#define BH_FOUND_AGE_MS 10000              // a listed advertiser not heard that long leaves the list
#define BH_SECURE_WAIT_MS 250              // after a connection: how long the device may ask for security first
static bool     s_bg_scan = false;         // the reconnect scan
static bool     s_connecting = false;      // a link_connect runs (one at a time)
static int      s_max_devices = BH_DEV_MAX;
static char     s_dir[96];

// The Gamepad app's files (pads, mypads, mapping, defaults), read into RAM
// by files_read on the task that runs start() and on the Lua task
// (_blehid_reload): a pad is set up on the slot task, whose 4 KB stack has
// no room for file reads. The app's folder is the first of kAppDirs that
// holds its pads file; s_app_dir is null when neither does.
static const char* const kAppDirs[2] = {
    "/littlefs/lua/apps/Games/Gamepad", "/sd/meshpunk/apps/Games/Gamepad",
};
static const char* const kAppFiles[4] = { "pads", "mypads", "mapping", "defaults" };
static const char* s_app_dir = nullptr;
static char*       s_files = nullptr;   // the files' text, from the protocol pool (files_read)
static int         s_files_cap = 0;     // its bytes
static int         s_file_off[4], s_file_len[4];
static bool        s_file_have[4];
static char        s_rline[BH_LINE_MAX];   // files_read's line
static char        s_line[BH_LINE_MAX];    // app_file_lines' line

// Advertisers the pairing scan heard.
struct BhFound {
    uint8_t  addr[6];
    uint8_t  type;
    int8_t   rssi;
    uint32_t ms;
    char     name[33];
};
static BhFound s_found[BH_FOUND];
static int     s_nfound = 0;

// The gamepad event feed (_blehid_pad_read): hid_pad's events.
static uint8_t  s_feed[BH_FEED][HID_PAD_EVENT_LEN];
static int      s_feed_head = 0, s_feed_count = 0;
static uint32_t s_feed_seq = 0;

static BleEvent     s_ev[BH_EV_BATCH];
static BleAdvReport s_adv[16];
static BleGattEntry* s_tab = nullptr;     // BLE_GATT_ENTRIES while started
static uint8_t      s_val[BLE_GATT_VALUE_MAX];
static BleBond      s_bonds[16];

// ── Small helpers ───────────────────────────────────────────────────────────

static void addr_text(const uint8_t* a, char* out) {
    static const char kDigits[] = "0123456789ABCDEF";
    for (int i = 0; i < 6; i++) {
        const uint8_t b = a[5 - i];
        out[3 * i]     = kDigits[b >> 4];
        out[3 * i + 1] = kDigits[b & 0x0F];
        out[3 * i + 2] = (i < 5) ? ':' : '\0';
    }
}

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool addr_parse(const char* t, uint8_t* out) {
    if (!t || strlen(t) != 17) return false;
    for (int i = 0; i < 6; i++) {
        const int hi = hexval(t[3 * i]), lo = hexval(t[3 * i + 1]);
        if (hi < 0 || lo < 0 || (i < 5 && t[3 * i + 2] != ':')) return false;
        out[5 - i] = (uint8_t)(hi * 16 + lo);
    }
    return true;
}

static uint16_t uuid16(const BleGattEntry* e) {
    return e->uuid_len == 2 ? (uint16_t)(e->uuid[0] | (e->uuid[1] << 8)) : 0;
}

static BhDev* dev_by_link(int link) {
    if (link < 0) return nullptr;
    for (int i = 0; i < BH_DEV_MAX; i++)
        if (s_dev[i].state >= BH_CONNECTING && s_dev[i].state <= BH_READY && s_dev[i].link == link)
            return &s_dev[i];
    return nullptr;
}

static BhDev* dev_by_addr(const uint8_t* a) {
    for (int i = 0; i < BH_DEV_MAX; i++)
        if (s_dev[i].state != BH_FREE && memcmp(s_dev[i].addr, a, 6) == 0) return &s_dev[i];
    return nullptr;
}

// A slot for a device: a free one, else the slot of a failed attempt (its
// failure has been shown; a failed device that keeps its bond comes back
// from the bond list at the next start).
static BhDev* dev_free(void) {
    int used = 0;
    for (int i = 0; i < BH_DEV_MAX; i++)
        if (s_dev[i].state != BH_FREE && s_dev[i].state != BH_FAILED) used++;
    if (used >= s_max_devices) return nullptr;
    for (int i = 0; i < BH_DEV_MAX; i++) if (s_dev[i].state == BH_FREE) return &s_dev[i];
    for (int i = 0; i < BH_DEV_MAX; i++) if (s_dev[i].state == BH_FAILED) return &s_dev[i];
    return nullptr;
}

static const char* kinds_text(uint8_t k) {
    switch (k) {
    case BH_KBD:              return "keyboard";
    case BH_MOUSE:            return "mouse";
    case BH_PAD:              return "gamepad";
    case BH_KBD | BH_MOUSE:   return "keyboard, mouse";
    case BH_KBD | BH_PAD:     return "keyboard, gamepad";
    case BH_MOUSE | BH_PAD:   return "mouse, gamepad";
    case BH_KBD | BH_MOUSE | BH_PAD: return "keyboard, mouse, gamepad";
    }
    return "";
}

// ── The slot's one source: every device's input merged ──────────────────────

static void merge_held(void) {
    static bool all[128];
    memset(all, 0, sizeof(all));
    int n = 0;
    for (int i = 0; i < BH_DEV_MAX; i++) {
        if (s_dev[i].state != BH_READY) continue;
        for (int c = 1; c < 128; c++)
            if (s_dev[i].held[c] && !all[c]) { all[c] = true; n++; }
    }
    H->input->set_held(all, n);
}

static void merge_mods(void) {
    uint32_t m = 0;
    for (int i = 0; i < BH_DEV_MAX; i++)
        if (s_dev[i].state == BH_READY) m |= s_dev[i].mods;
    H->input->mods(m);
}

static uint32_t merged_buttons(void) {
    uint32_t b = 0;
    for (int i = 0; i < BH_DEV_MAX; i++)
        if (s_dev[i].state == BH_READY) b |= s_dev[i].buttons;
    return b;
}

// ── A device's sink (hid_sink.h): ctx = the device ──────────────────────────

static void sk_key(void*, uint8_t code, bool pressed) { H->input->key(code, pressed); }
// The device's held image is the one its interpreter set last. A device that
// is both a keyboard and a gamepad holds the image of whichever reported
// last (its two report kinds rarely overlap in time).
static void sk_set_held(void* ctx, const bool held[128], int n) {
    BhDev* d = (BhDev*)ctx;
    (void)n;
    memcpy(d->held, held, sizeof(d->held));
    merge_held();
}
static void sk_nav(void*, int up, int down, int left, int right, int click) {
    H->input->nav(up, down, left, right, click);
}
static void sk_kbd_nav(void*, int up, int down, int left, int right) {
    H->input->kbd_nav(up, down, left, right);
}
static void sk_pointer(void* ctx, int dx, int dy, int wheel, uint32_t buttons) {
    BhDev* d = (BhDev*)ctx;
    d->buttons = buttons;
    H->input->pointer(dx, dy, wheel, merged_buttons());
}
static void sk_mods(void* ctx, uint32_t levels) {
    ((BhDev*)ctx)->mods = (uint8_t)levels;
    merge_mods();
}
static bool sk_module_active(void*) { return H->input->module_active(); }
static uint32_t sk_ticks(void*) { return H->host.millis32(); }
static void sk_event(void*, const uint8_t* e, uint32_t n) {
    if (n != HID_PAD_EVENT_LEN) return;
    if (s_feed_count == BH_FEED) s_feed_count--;
    memcpy(s_feed[s_feed_head], e, HID_PAD_EVENT_LEN);
    s_feed_head = (s_feed_head + 1) % BH_FEED;
    s_feed_count++;
    s_feed_seq++;
}

static void dev_sink_init(BhDev* d) {
    memset(&d->sink, 0, sizeof(d->sink));
    d->sink.ctx           = d;
    d->sink.key           = sk_key;
    d->sink.set_held      = sk_set_held;
    d->sink.nav           = sk_nav;
    d->sink.pointer       = sk_pointer;
    d->sink.module_active = sk_module_active;
    d->sink.ticks_ms      = sk_ticks;
    d->sink.event         = sk_event;
    d->sink.log           = H->host.log;
    d->sink.kbd_nav       = sk_kbd_nav;
    d->sink.mods          = sk_mods;
}

// Everything the device holds is released (a disconnect, a stop).
static void dev_release(BhDev* d) {
    if (d->state != BH_READY) return;
    if (d->kbd_unit >= 0)   hid_kbd_release_all(&d->kbd, &d->sink);
    if (d->pad_unit >= 0)   hid_pad_all_up(&d->pad, &d->sink);
    if (d->mouse_unit >= 0) hid_mouse_stop(&d->sink);
    memset(d->held, 0, sizeof(d->held));
    d->mods = 0;
    d->buttons = 0;
}

// The slot becomes AWAY (paired) or FREE, its link gone.
static void dev_drop(BhDev* d, uint8_t to) {
    const uint8_t was = d->state;
    dev_release(d);
    d->state = to;   // released first: merge_* skip it from here
    if (was == BH_READY) { merge_held(); merge_mods(); }
    if (d->link >= 0) d->ended = (uint8_t)(d->link + 1);
    d->link = -1;
    d->nops = d->op = 0;
    d->passkey = 0;   // the digits belong to the attempt that ended
    if (to == BH_FREE) {
        memset(d, 0, sizeof(*d));
        d->link = -1;
    }
}

static void dev_fail(BhDev* d, const char* why, int32_t status) {
    snprintf(d->reason, sizeof(d->reason), "%s (%ld)", why, (long)status);
    H->host.log("blehid: %s: %s", d->name[0] ? d->name : "device", d->reason);
    const int link = d->link;
    const bool paired = !d->pairing;
    if (paired) {
        d->last_st = status;
        if (d->fails < 0xFFFF) d->fails++;
    }
    dev_drop(d, paired ? BH_AWAY : BH_FAILED);
    if (link >= 0) H->link_disconnect(link);
}

// Why a connection attempt (connect true) or a pairing ended with status st,
// in the user's words, into d->reason (the app shows it after "failed: ").
// Read before dev_drop: whether the digits were shown tells two timeouts
// apart.
static void fail_reason(BhDev* d, bool connect, int32_t st) {
    const int32_t base = st & ~0xFF;
    const int32_t why = st & 0xFF;
    const char* t = nullptr;
    if (connect) {
        if (st == BLE_ST_TIMEOUT) t = "no answer: is it still in pairing mode?";
    } else if (st == BLE_ST_TIMEOUT) {
        t = d->passkey ? "timed out: type the digits, then press Enter"
                       : "timed out: put it in pairing mode";
    } else if ((base == BLE_ST_SM_PEER || base == BLE_ST_SM_US) &&
               (why == BLE_SM_REASON_PASSKEY || why == BLE_SM_REASON_CONFIRM)) {
        t = "the digits did not match: try again";
    } else if (base == BLE_ST_SM_PEER) {
        t = "the device refused: put it in pairing mode";
    } else if (st == BLE_ST_NOTCONN) {
        t = "disconnected during the pairing";
    }
    if (t) snprintf(d->reason, sizeof(d->reason), "%s", t);
    else   snprintf(d->reason, sizeof(d->reason), "%s (%ld)", connect ? "did not connect" : "pairing failed",
                    (long)st);
}

// ── The Gamepad app's files (the pads' layouts and the mapping) ──────────────

// The app's files into s_files, sized to them. Logged: no folder holds them;
// no room in the pool; a line as long as the line buffer or longer
// (skipped); more than BH_FILES_MAX bytes (the rest is not read).
static void files_read(void) {
    char path[112];
    for (int k = 0; k < 4; k++) {
        s_file_have[k] = false;
        s_file_off[k] = s_file_len[k] = 0;
    }
    s_app_dir = nullptr;
    if (s_files) H->host.mem_free(s_files);
    s_files = nullptr;
    s_files_cap = 0;
    for (int k = 0; k < 2 && !s_app_dir; k++) {
        snprintf(path, sizeof(path), "%s/pads", kAppDirs[k]);
        FILE* f = fopen(path, "r");
        if (f) {
            fclose(f);
            s_app_dir = kAppDirs[k];
        }
    }
    if (!s_app_dir) {
        H->host.log("blehid: the Gamepad app's files are on neither drive (Games/Gamepad/pads)");
        return;
    }
    // Room for each file as the drive holds it, and a newline after each.
    long total = 0;
    for (int k = 0; k < 4; k++) {
        snprintf(path, sizeof(path), "%s/%s", s_app_dir, kAppFiles[k]);
        FILE* f = fopen(path, "r");
        if (!f) continue;
        if (fseek(f, 0, SEEK_END) == 0) {
            const long n = ftell(f);
            if (n > 0) total += n + 1;
        }
        fclose(f);
    }
    if (total > BH_FILES_MAX) {
        H->host.log("blehid: the Gamepad app's files hold %ld bytes: the first %d are read", total, BH_FILES_MAX);
        total = BH_FILES_MAX;
    }
    if (total < 1) total = 1;
    s_files = (char*)H->host.mem_alloc((size_t)total);
    if (!s_files) {
        H->host.log("blehid: no room in the protocol pool for the Gamepad app's files (%ld bytes)", total);
        s_app_dir = nullptr;
        return;
    }
    s_files_cap = (int)total;
    int used = 0;
    for (int k = 0; k < 4; k++) {
        snprintf(path, sizeof(path), "%s/%s", s_app_dir, kAppFiles[k]);
        FILE* f = fopen(path, "r");
        if (!f) continue;
        s_file_have[k] = true;
        s_file_off[k] = used;
        bool over = false;   // reading the rest of a skipped line
        while (fgets(s_rline, sizeof(s_rline), f)) {
            const int l = (int)strlen(s_rline);
            const bool ends = l > 0 && s_rline[l - 1] == '\n';
            if (over) {
                if (ends) over = false;
                continue;
            }
            if (!ends && l == (int)sizeof(s_rline) - 1) {
                H->host.log("blehid: %s: a line over %d characters skipped", kAppFiles[k], (int)sizeof(s_rline) - 2);
                over = true;
                continue;
            }
            if (used + l + 1 > s_files_cap) {
                H->host.log("blehid: the Gamepad app's files are over %d bytes: the rest of %s is not read",
                            s_files_cap, kAppFiles[k]);
                break;
            }
            memcpy(s_files + used, s_rline, (size_t)l);
            used += l;
            if (!ends) s_files[used++] = '\n';
        }
        s_file_len[k] = used - s_file_off[k];
        fclose(f);
    }
}

// hid_pad's reader (HidPadReadFn): every line of the app's file `name`, from
// s_files, to fn.
static bool app_file_lines(void*, const char* name, void (*fn)(void*, const char*), void* fctx) {
    int k = 0;
    while (k < 4 && strcmp(kAppFiles[k], name) != 0) k++;
    if (k == 4 || !s_file_have[k]) return false;
    const char* p = s_files + s_file_off[k];
    const char* const end = p + s_file_len[k];
    while (p < end) {
        const char* e = p;
        while (e < end && *e != '\n') e++;
        const int n = (int)(e - p);   // < BH_LINE_MAX: files_read skipped longer lines
        memcpy(s_line, p, (size_t)n);
        s_line[n] = '\0';
        fn(fctx, s_line);
        p = e + 1;
    }
    return true;
}

// A gamepad's roles and rules (hid_pad_setup): its layout by its PnP ID.
static void pad_setup(BhDev* d) {
    hid_pad_setup(&d->pad, s_app_dir ? app_file_lines : nullptr, nullptr, "BLE", d->vid, d->pid, nullptr, nullptr,
                  &d->sink, "blehid pad");
}

// ── Connecting ──────────────────────────────────────────────────────────────

static bool dev_connect(BhDev* d) {
    if (s_connecting) return false;
    const int link = H->link_connect(d->addr, d->addr_type, 10000);
    // link_connect stops a running discovery (ble_proto_abi.h).
    s_bg_scan = false;
    s_pair_running = false;
    if (link < 0) {
        if (d->refused < 0xFFFF) d->refused++;
        return false;
    }
    s_connecting = true;
    d->link = (int8_t)link;
    d->state = BH_CONNECTING;
    d->reason[0] = '\0';
    d->passkey = 0;
    d->t_seen = H->host.millis32();
    if (d->tries < 0xFFFF) d->tries++;
    return true;
}

// A paired device's attempt to come back ended before READY with status st:
// counted and logged; the device is away again and is tried at its next
// advertisement.
static void reconnect_failed(BhDev* d, const char* where, int32_t st) {
    d->last_st = st;
    if (d->fails < 0xFFFF) d->fails++;
    H->host.log("blehid: %s: reconnect ended at %s (%ld), %u in a row", d->name[0] ? d->name : "device",
                where, (long)st, (unsigned)d->fails);
}

// The status of a failed encryption, or the reason a link ended, says the
// bond's keys are of no use: the device has none for it, the two sides hold
// different keys (the first encrypted packet fails its check and the link
// ends), or one side ended a pairing.
static bool keys_gone(int32_t st) {
    const int32_t base = st & ~0xFF;
    return st == (BLE_ST_HCI | BLE_HCI_KEY_MISSING) || st == (BLE_ST_HCI | BLE_HCI_MIC_FAILURE) ||
           base == BLE_ST_SM_PEER || base == BLE_ST_SM_US;
}

// A paired device whose keys are of no use: it is not reconnected again by
// itself (that would repeat for ever, each attempt waking the device).
static void pairing_lost(BhDev* d, int32_t st) {
    d->state = BH_FAILED;
    snprintf(d->reason, sizeof(d->reason), "lost its pairing: remove it and add it again");
    H->host.log("blehid: %s: its keys do not work (%ld): %s", d->name[0] ? d->name : "device", (long)st,
                d->reason);
}

// The GATT table into units, reports and the read queue.
static bool dev_layout(BhDev* d) {
    const int n = H->gatt_table(d->link, s_tab, BLE_GATT_ENTRIES);
    d->nunits = 0;
    d->nrep = 0;
    d->nops = d->op = 0;
    uint16_t name_h = 0, pnp_h = 0;
    for (int i = 0; i < n; i++) {
        const BleGattEntry* e = &s_tab[i];
        if (e->kind == BLE_GATT_SVC) {
            if (uuid16(e) == 0x1812 && d->nunits < BH_UNITS) {
                BhUnit* u = &d->units[d->nunits++];
                memset(u, 0, sizeof(*u));
                u->svc_start = e->handle;
                u->svc_end = e->end_handle;
            }
            continue;
        }
        const BleGattEntry* ps = (e->kind == BLE_GATT_CHR) ? &s_tab[e->parent]
                                                            : &s_tab[s_tab[e->parent].parent];
        const uint16_t su = uuid16(ps);
        int unit = -1;
        for (int k = 0; k < d->nunits; k++)
            if (d->units[k].svc_start == ps->handle) unit = k;
        if (e->kind == BLE_GATT_CHR) {
            const uint16_t cu = uuid16(e);
            if (su == 0x1800 && cu == 0x2A00) name_h = e->handle;
            else if (su == 0x180A && cu == 0x2A50) pnp_h = e->handle;
            else if (unit >= 0 && cu == 0x2A4B) d->units[unit].map_handle = e->handle;
            else if (unit >= 0 && cu == 0x2A4E) d->units[unit].proto_mode = e->handle;
            else if (unit >= 0 && cu == 0x2A4D && d->nrep < BH_REPORTS) {
                BhReport* r = &d->reports[d->nrep++];
                memset(r, 0, sizeof(*r));
                r->handle = e->handle;
                r->props = e->props;
                r->unit = (uint8_t)unit;
            }
        } else {   // descriptor of the characteristic at e->parent
            const BleGattEntry* c = &s_tab[e->parent];
            if (uuid16(c) != 0x2A4D) continue;
            for (int k = 0; k < d->nrep; k++) {
                if (d->reports[k].handle != c->handle) continue;
                if (uuid16(e) == 0x2908) d->reports[k].ref = e->handle;
                if (uuid16(e) == 0x2902) d->reports[k].cccd = e->handle;
            }
        }
    }
    if (d->nunits == 0) return false;
    // The read queue: name, PnP ID, each unit's map, each report's reference.
    if (name_h) d->ops[d->nops++] = { OP_READ_NAME, 0, name_h };
    if (pnp_h)  d->ops[d->nops++] = { OP_READ_PNP, 0, pnp_h };
    for (int k = 0; k < d->nunits && d->nops < BH_OPS; k++)
        if (d->units[k].map_handle) d->ops[d->nops++] = { OP_READ_MAP, (uint8_t)k, d->units[k].map_handle };
    for (int k = 0; k < d->nrep && d->nops < BH_OPS; k++)
        if (d->reports[k].ref) d->ops[d->nops++] = { OP_READ_REF, (uint8_t)k, d->reports[k].ref };
    return true;
}

// Report maps parsed, interpreters chosen, the write queue built. False:
// not an input device (the reason is set).
static bool dev_setup(BhDev* d) {
    d->kinds = 0;
    d->kbd_unit = d->mouse_unit = d->pad_unit = -1;
    for (int k = 0; k < d->nunits; k++) {
        BhUnit* u = &d->units[k];
        if (!u->parsed) continue;   // logged when it was read
        bool kbd = false, pad = false;
        for (int i = 0; i < u->rd.nfields; i++) {
            const HidField* f = &u->rd.fields[i];
            if (f->kind == HID_FK_KMOD || f->kind == HID_FK_KARRAY || f->kind == HID_FK_KBITS) kbd = true;
            if ((f->app == HID_APP_GAMEPAD || f->app == HID_APP_JOYSTICK) && f->kind <= HID_FK_AXIS) pad = true;
        }
        HidMouse m;
        const char* why = nullptr;
        const bool mouse = hid_mouse_use_rdesc(&m, &u->rd, &why);
        if (kbd && d->kbd_unit < 0) { d->kbd_unit = (int8_t)k; d->kinds |= BH_KBD; }
        if (mouse && d->mouse_unit < 0) { d->mouse_unit = (int8_t)k; d->kinds |= BH_MOUSE; d->mouse = m; }
        if (pad && d->pad_unit < 0) {
            d->pad_unit = (int8_t)k;
            d->kinds |= BH_PAD;
            hid_pad_begin(&d->pad);
            d->pad.tab = u->rd;
            hid_pad_fields_ready(&d->pad);
            pad_setup(d);
        }
    }
    if (!d->kinds) {
        snprintf(d->reason, sizeof(d->reason), "not an input device");
        return false;
    }
    if (d->kbd_unit >= 0) { hid_kbd_init(&d->kbd); hid_kbd_start(&d->kbd); }
    // Writes: Protocol Mode = report (without response), then notifications
    // on for every input report (with response, one at a time).
    for (int k = 0; k < d->nunits; k++)
        if (d->units[k].proto_mode) {
            const uint8_t one = 1;
            H->gatt_write(d->link, d->units[k].proto_mode, &one, 1, false);
        }
    d->nops = d->op = 0;
    for (int k = 0; k < d->nrep && d->nops < BH_OPS; k++) {
        const BhReport* r = &d->reports[k];
        // Characteristic properties: 0x10 Notify, 0x20 Indicate.
        if (r->type == 1 && r->cccd && (r->props & 0x30))
            d->ops[d->nops++] = { OP_WRITE_CCCD, (uint8_t)k, r->cccd };
    }
    return true;
}

// The next queued operation, or the next state when the queue is done.
static void dev_next(BhDev* d) {
    while (d->op < d->nops) {
        const BhOp* o = &d->ops[d->op];
        if (o->kind == OP_WRITE_CCCD) {
            static const uint8_t on[2] = { 0x01, 0x00 };
            if (H->gatt_write(d->link, o->handle, on, 2, true)) return;
            d->op++;   // refused: logged by the firmware; the next one
            continue;
        }
        if (H->gatt_read(d->link, o->handle)) return;
        d->op++;
    }
    if (d->state == BH_READING) {
        if (!dev_setup(d)) {
            const int link = d->link;
            H->host.log("blehid: %s: %s", d->name, d->reason);
            if (d->pairing) H->bond_delete(d->addr, d->addr_type);
            dev_drop(d, d->pairing ? BH_FAILED : BH_AWAY);
            if (link >= 0) H->link_disconnect(link);
            return;
        }
        d->state = BH_CONFIG;
        dev_next(d);
        return;
    }
    if (d->state == BH_CONFIG) {
        d->state = BH_READY;
        d->pairing = false;
        d->fails = 0;
        d->last_st = 0;
        d->t_ready = H->host.millis32();
        char label[33];
        snprintf(label, sizeof(label), "%.20s (%s)", d->name[0] ? d->name : "Device",
                 kinds_text(d->kinds));
        H->bond_label(d->addr, d->addr_type, label);
        H->host.log("blehid: %s ready: %s, %lu ms from first contact", d->name,
                    kinds_text(d->kinds), (unsigned long)(d->t_ready - d->t_seen));
    }
}

// A read finished: its value into the device.
static void dev_read_done(BhDev* d, int32_t status) {
    if (d->op >= d->nops) return;
    const BhOp* o = &d->ops[d->op];
    const int n = H->gatt_value(d->link, s_val, BLE_GATT_VALUE_MAX);
    if (status == 0) {
        switch (o->kind) {
        case OP_READ_NAME: {
            const int k = n < 32 ? n : 32;
            memcpy(d->name, s_val, (size_t)k);
            d->name[k] = '\0';
            break;
        }
        case OP_READ_PNP:
            if (n >= 7) {
                d->vid = (uint16_t)(s_val[1] | (s_val[2] << 8));
                d->pid = (uint16_t)(s_val[3] | (s_val[4] << 8));
            }
            break;
        case OP_READ_MAP: {
            BhUnit* u = &d->units[o->idx];
            u->map_len = (uint16_t)(n < HID_RDESC_BYTES_MAX ? n : HID_RDESC_BYTES_MAX);
            const char* err = nullptr;
            u->parsed = u->map_len > 0 && hid_rdesc_parse(&u->rd, s_val, u->map_len, &err);
            if (!u->parsed)
                H->host.log("blehid: %s: report map %d (%u bytes): %s", d->name[0] ? d->name : "device",
                            (int)o->idx, (unsigned)u->map_len, err ? err : "empty");
            break;
        }
        case OP_READ_REF:
            if (n >= 2) {
                d->reports[o->idx].id = s_val[0];
                d->reports[o->idx].type = s_val[1];
            }
            break;
        }
    } else {
        H->host.log("blehid: %s: read of handle %u failed (%ld)", d->name[0] ? d->name : "device",
                    (unsigned)o->handle, (long)status);
    }
    d->op++;
    dev_next(d);
}

// ── Reports ─────────────────────────────────────────────────────────────────

static void dev_report(BhDev* d, uint16_t handle, const uint8_t* p, uint32_t n, uint32_t full) {
    if (d->state != BH_READY) return;
    const BhReport* r = nullptr;
    for (int k = 0; k < d->nrep; k++) if (d->reports[k].handle == handle) r = &d->reports[k];
    if (!r || r->type != 1) return;
    if (full > n) H->host.log("blehid: %s: report of %lu bytes cut to %lu", d->name,
                              (unsigned long)full, (unsigned long)n);
    if (r->unit == d->kbd_unit) {
        uint8_t mods = 0, keys[HID_KBD_KEYS];
        const int k = hid_rdesc_kbd_keys(&d->units[r->unit].rd, r->id, p, n, &mods, keys, HID_KBD_KEYS);
        if (k >= 0) hid_kbd_report(&d->kbd, mods, keys, k, &d->sink);
    }
    if (r->unit == d->mouse_unit && r->id == d->mouse.rep_id) {
        // hid_mouse_report takes the USB form: the ID byte first when the
        // device uses IDs.
        uint8_t buf[BLE_EVENT_DATA + 1];
        uint32_t len = n;
        if (d->mouse.has_repid) {
            buf[0] = r->id;
            memcpy(buf + 1, p, n);
            len = n + 1;
        } else {
            memcpy(buf, p, n);
        }
        hid_mouse_report(&d->mouse, buf, len, &d->sink);
    }
    if (r->unit == d->pad_unit) {
        hid_pad_extract(&d->pad, r->id, p, n, &d->sink);
        hid_pad_eval(&d->pad, &d->sink);
    }
}

// Per pass for every ready device: repeats, and a keyboard's LED byte.
static void dev_ticks(void) {
    const uint32_t now = H->host.millis32();
    for (int i = 0; i < BH_DEV_MAX; i++) {
        BhDev* d = &s_dev[i];
        // The device had BH_SECURE_WAIT_MS to ask for security itself (the
        // stack answers that by pairing or encrypting, and its BLE_EV_ENC
        // moves the device on): it did not, so the central starts it.
        if (d->state == BH_SECURING && !d->asked && now - d->t_conn >= BH_SECURE_WAIT_MS) {
            d->asked = true;
            if (!H->link_secure(d->link)) dev_fail(d, "security refused", 0);
            continue;
        }
        if (d->state != BH_READY) continue;
        if (d->pad_unit >= 0) hid_pad_tick(&d->pad, &d->sink);
        if (d->kbd_unit >= 0) {
            hid_kbd_tick(&d->kbd, &d->sink);
            uint8_t leds;
            if (hid_kbd_led_take(&d->kbd, &leds)) {
                uint8_t id = 0, out[8];
                const int n = hid_rdesc_led_report(&d->units[d->kbd_unit].rd, leds, &id, out, 8);
                for (int k = 0; n > 0 && k < d->nrep; k++) {
                    const BhReport* r = &d->reports[k];
                    if (r->unit == d->kbd_unit && r->type == 2 && r->id == id) {
                        H->gatt_write(d->link, r->handle, out, n, false);
                        break;
                    }
                }
            }
        }
    }
}

// ── Events ──────────────────────────────────────────────────────────────────

static void reload_bonds(void);

// After lost events: every device's state is set again from its link as
// the central reports it now. A connection whose CONNECT or DISCONNECT went
// missing is found by its link state; one in the middle of its setup (a
// lost READ, WRITE or DISCOVERED would leave it waiting for ever) is ended,
// and reconnects by itself like any paired device.
static void resync(void) {
    s_connecting = false;
    for (int i = 0; i < BH_DEV_MAX; i++) {
        BhDev* d = &s_dev[i];
        if (d->state < BH_CONNECTING || d->state > BH_READY) continue;
        BleLinkInfo li;
        if (!H->link_info(d->link, &li) || li.state == BLE_LINK_FREE) {
            dev_drop(d, d->pairing ? BH_FAILED : BH_AWAY);
            continue;
        }
        if (li.state == BLE_LINK_CONNECTING) {
            s_connecting = true;
            continue;
        }
        if (d->state != BH_READY) dev_fail(d, "events were lost during the setup", 0);
    }
}

static void on_event(const BleEvent* e) {
    BhDev* d = dev_by_link(e->link);
    switch (e->kind) {
    case BLE_EV_CONNECT:
        s_connecting = false;
        if (!d) return;
        if (e->status != 0) {
            fail_reason(d, true, e->status);
            if (d->pairing)
                H->host.log("blehid: %s: no connection (%ld): %s", d->name[0] ? d->name : "device",
                            (long)e->status, d->reason);
            else
                reconnect_failed(d, "the connection", e->status);
            dev_drop(d, d->pairing ? BH_FAILED : BH_AWAY);
            return;
        }
        // The device has the first word on security (dev_ticks starts it
        // when the device stays silent; ble_proto_abi.h link_secure says
        // why).
        d->state = BH_SECURING;
        d->t_conn = H->host.millis32();
        d->asked = false;
        return;
    case BLE_EV_PASSKEY:
        if (d) d->passkey = e->value;
        return;
    case BLE_EV_ENC: {
        if (!d) return;
        // Only the encryption this sequence waits for moves it on; a later
        // one (a key refresh, a second encryption of the same link) changes
        // nothing.
        if (d->state != BH_SECURING) return;
        if (e->status != 0) {
            if (d->pairing) {
                fail_reason(d, false, e->status);
                H->host.log("blehid: %s: pairing failed (%ld): %s", d->name[0] ? d->name : "device",
                            (long)e->status, d->reason);
                const int link = d->link;
                dev_drop(d, BH_FAILED);
                if (link >= 0) H->link_disconnect(link);
            } else if (keys_gone(e->status)) {
                const int link = d->link;
                dev_drop(d, BH_FAILED);
                pairing_lost(d, e->status);
                if (link >= 0) H->link_disconnect(link);
            } else {
                // The link ended or went silent before it was encrypted (out
                // of range, switched off, a busy radio): the keys are as they
                // were, and the device is tried again when it advertises.
                reconnect_failed(d, "the encryption", e->status);
                const int link = d->link;
                dev_drop(d, BH_AWAY);
                if (link >= 0) H->link_disconnect(link);
            }
            return;
        }
        d->passkey = 0;
        // From here the device is known by its identity address (a device
        // that advertises with a private address is bonded under it).
        BleLinkInfo li;
        const bool up = H->link_info(d->link, &li) && li.state == BLE_LINK_UP;
        if (up) {
            memcpy(d->addr, li.id_addr, 6);
            d->addr_type = li.id_addr_type;
        }
        H->host.log("blehid: %s: security done %lu ms after the connection, started by %s "
                    "(link %s, encrypted %d, bonded %d, authenticated %d)",
                    d->name[0] ? d->name : "device", (unsigned long)(H->host.millis32() - d->t_conn),
                    d->asked ? "the board" : "the device", up ? "up" : "gone", up ? (int)li.encrypted : 0,
                    up ? (int)li.bonded : 0, up ? (int)li.authenticated : 0);
        static const uint16_t kSvcs[3] = { 0x1812, 0x180A, 0x1800 };
        d->state = BH_DISCOVERING;
        if (!H->gatt_discover(d->link, kSvcs, 3)) dev_fail(d, "discovery refused", 0);
        return;
    }
    case BLE_EV_DISCOVERED:
        if (!d) return;
        if (e->status != 0) { dev_fail(d, "discovery failed", e->status); return; }
        if (!dev_layout(d)) {
            snprintf(d->reason, sizeof(d->reason), "no HID service");
            const int link = d->link;
            H->host.log("blehid: %s", d->reason);
            if (d->pairing) H->bond_delete(d->addr, d->addr_type);
            dev_drop(d, d->pairing ? BH_FAILED : BH_AWAY);
            if (link >= 0) H->link_disconnect(link);
            return;
        }
        d->state = BH_READING;
        dev_next(d);
        return;
    case BLE_EV_READ:
        if (d && d->state == BH_READING) dev_read_done(d, e->status);
        return;
    case BLE_EV_WRITE:
        if (d && d->state == BH_CONFIG) {
            if (e->status != 0)
                H->host.log("blehid: %s: notifications on handle %u refused (%ld)", d->name,
                            (unsigned)e->handle, (long)e->status);
            d->op++;
            dev_next(d);
        }
        return;
    case BLE_EV_NOTIFY:
        if (d) dev_report(d, e->handle, e->data, e->len, e->value);
        return;
    case BLE_EV_DISCONNECT:
        // No device holds the link: its attempt was given up before the link
        // ended (dev_fail); the reason the link gives is logged all the same.
        // A reason that says the keys are of no use ends a paired device's
        // reconnecting, here and below.
        if (!d) {
            H->host.log("blehid: link %d ended (%ld)", (int)e->link, (long)e->status);
            for (int i = 0; i < BH_DEV_MAX; i++) {
                BhDev* x = &s_dev[i];
                if (x->state == BH_FREE || x->ended != e->link + 1) continue;
                x->ended = 0;
                x->last_st = e->status;
                if (x->state == BH_AWAY && keys_gone(e->status)) pairing_lost(x, e->status);
            }
            return;
        }
        H->host.log("blehid: %s disconnected (%ld)", d->name[0] ? d->name : "device", (long)e->status);
        // A paired device's link that ends during its setup is a failed
        // attempt to come back.
        if (!d->pairing && d->state != BH_READY) {
            if (keys_gone(e->status)) {
                dev_drop(d, BH_FAILED);
                d->ended = 0;
                pairing_lost(d, e->status);
                return;
            }
            reconnect_failed(d, "a disconnect", e->status);
        }
        dev_drop(d, d->pairing ? BH_FAILED : BH_AWAY);
        d->ended = 0;   // this event is its link's end
        return;
    case BLE_EV_BONDS:
        reload_bonds();
        return;
    case BLE_EV_OVERFLOW:
        H->host.log("blehid: %lu Bluetooth events lost: devices resynchronised",
                    (unsigned long)e->value);
        resync();
        return;
    }
}

// The module's paired devices from the bond store: a new bond of ours
// becomes AWAY; a device whose bond is gone is dropped.
static void reload_bonds(void) {
    const int n = H->bond_list(s_bonds, 16);
    if (n < 0) return;
    for (int i = 0; i < BH_DEV_MAX; i++) {
        BhDev* d = &s_dev[i];
        // A connection being set up is left alone: a device that pairs again
        // after losing its keys has its old bond deleted on the way (the
        // stack retries the pairing), and the new bond comes at its end.
        if (d->state == BH_FREE || d->pairing) continue;
        if (d->state >= BH_CONNECTING && d->state <= BH_CONFIG) continue;
        bool kept = false;
        for (int k = 0; k < n && !kept; k++)
            kept = memcmp(s_bonds[k].addr, d->addr, 6) == 0;
        if (!kept) {
            const int link = d->link;
            dev_drop(d, BH_FREE);
            if (link >= 0) H->link_disconnect(link);
        }
    }
    for (int k = 0; k < n; k++) {
        if (strcmp(s_bonds[k].owner, BH_ID) != 0 || dev_by_addr(s_bonds[k].addr)) continue;
        BhDev* d = dev_free();
        if (!d) break;
        memset(d, 0, sizeof(*d));
        d->link = -1;
        memcpy(d->addr, s_bonds[k].addr, 6);
        d->addr_type = s_bonds[k].addr_type;
        // The label is "<name> (<kinds>)": the name is what precedes " (".
        const char* lb = s_bonds[k].label;
        const char* cut = strstr(lb, " (");
        const size_t ln = cut ? (size_t)(cut - lb) : strlen(lb);
        const size_t k2 = ln < 32 ? ln : 32;
        memcpy(d->name, lb, k2);
        d->name[k2] = '\0';
        dev_sink_init(d);
        d->state = BH_AWAY;
    }
}

// ── Scans ───────────────────────────────────────────────────────────────────

static bool any_away(void) {
    for (int i = 0; i < BH_DEV_MAX; i++) if (s_dev[i].state == BH_AWAY) return true;
    return false;
}

// A device is between its connection attempt and READY.
static bool setup_runs(void) {
    for (int i = 0; i < BH_DEV_MAX; i++)
        if (s_dev[i].state >= BH_CONNECTING && s_dev[i].state < BH_READY) return true;
    return false;
}

// The pairing scan's list holds what is on the air: an entry not heard for
// BH_FOUND_AGE_MS leaves it (a device that changed its address, left pairing
// mode or was switched off). Only while the scan runs: its pause for a
// connection attempt ages nothing (found_touch when it runs again).
static void found_prune(uint32_t now) {
    if (!s_pair_running) return;
    int n = 0;
    for (int i = 0; i < s_nfound; i++) {
        if ((int32_t)(now - s_found[i].ms) > (int32_t)BH_FOUND_AGE_MS) continue;
        if (n != i) s_found[n] = s_found[i];
        n++;
    }
    s_nfound = n;
}

static void found_touch(uint32_t now) {
    for (int i = 0; i < s_nfound; i++) s_found[i].ms = now;
}

// The scan the module wants now: the pairing scan (active, 60 / 30 ms) while
// the app asks for it, else the reconnect scan (passive, 300 / 30 ms) while a
// paired device is away and no connection attempt runs, else none.
static void scans_update(void) {
    if (s_pair_scan && H->host.millis32() - s_pair_seen > BH_PAIR_IDLE_MS) {
        // Nobody reads the results (the app was left without stopping it).
        if (s_pair_running) H->scan_stop();
        s_pair_scan = s_pair_running = false;
        H->host.log("blehid: pairing scan stopped: its results went unread");
    }
    if (s_pair_scan) {
        // The app's scan (it also finds the away devices). A connection
        // attempt stops it, and it stays off while a device is set up (the
        // pairing has the radio); then it runs again, so a failed attempt
        // can be repeated from a list that is current.
        if (!s_pair_running && !s_connecting && !setup_runs()) {
            s_pair_running = H->scan_start(true, 60, 30);
            if (s_pair_running) found_touch(H->host.millis32());
        }
        return;
    }
    const bool want_bg = !s_connecting && any_away();
    if (want_bg && !s_bg_scan) {
        s_bg_scan = H->scan_start(false, 300, 30);
    } else if (!want_bg && s_bg_scan) {
        H->scan_stop();
        s_bg_scan = false;
    }
}

// An AD structure of type t in data (n bytes): its value and length.
static const uint8_t* ad_find(const uint8_t* data, int n, uint8_t t, int* len) {
    int i = 0;
    while (i + 1 < n) {
        const int l = data[i];
        if (l == 0 || i + 1 + l > n) break;
        if (data[i + 1] == t) { *len = l - 1; return data + i + 2; }
        i += 1 + l;
    }
    return nullptr;
}

static void scans_take(void) {
    const int n = H->scan_read(s_adv, (int)(sizeof(s_adv) / sizeof(s_adv[0])));
    for (int i = 0; i < n; i++) {
        const BleAdvReport* r = &s_adv[i];
        // A paired device that is away: connect to it.
        BhDev* d = dev_by_addr(r->addr);
        if (d) d->t_adv = r->ms ? r->ms : 1;
        if (d && d->state == BH_AWAY && !s_connecting) {
            if (s_bg_scan) { H->scan_stop(); s_bg_scan = false; }
            if (dev_connect(d))
                H->host.log("blehid: %s advertises: connecting (attempt %u)", d->name[0] ? d->name : "device",
                            (unsigned)d->tries);
            continue;
        }
        if (!s_pair_scan) continue;
        // The pairing scan lists what offers the HID service or a HID
        // appearance (0x03C0-0x03C7: HID category).
        bool hid = false;
        int l = 0;
        const uint8_t* u;
        if ((u = ad_find(r->data, r->data_len, 0x03, &l)) || (u = ad_find(r->data, r->data_len, 0x02, &l)))
            for (int k = 0; k + 1 < l; k += 2) if (u[k] == 0x12 && u[k + 1] == 0x18) hid = true;
        if ((u = ad_find(r->data, r->data_len, 0x19, &l)) && l >= 2) {
            const uint16_t app = (uint16_t)(u[0] | (u[1] << 8));
            if ((app >> 6) == 0x0F) hid = true;
        }
        int fi = -1;
        for (int k = 0; k < s_nfound; k++)
            if (memcmp(s_found[k].addr, r->addr, 6) == 0) fi = k;
        if (fi < 0 && !hid) continue;
        if (fi < 0) {
            if (s_nfound < BH_FOUND) fi = s_nfound++;
            else continue;
            memset(&s_found[fi], 0, sizeof(s_found[fi]));
            memcpy(s_found[fi].addr, r->addr, 6);
        }
        BhFound* f = &s_found[fi];
        f->type = r->addr_type;
        f->rssi = r->rssi;
        f->ms = r->ms;
        if ((u = ad_find(r->data, r->data_len, 0x09, &l)) || (u = ad_find(r->data, r->data_len, 0x08, &l))) {
            const int k = l < 32 ? l : 32;
            memcpy(f->name, u, (size_t)k);
            f->name[k] = '\0';
        }
    }
}

// The pads set up again from s_files (the Gamepad app changed its files).
static void pads_reload(void) {
    for (int i = 0; i < BH_DEV_MAX; i++) {
        BhDev* d = &s_dev[i];
        if (d->state != BH_READY || d->pad_unit < 0) continue;
        hid_pad_all_up(&d->pad, &d->sink);
        pad_setup(d);
        hid_pad_eval(&d->pad, &d->sink);
    }
}

// ── Lua surface ─────────────────────────────────────────────────────────────

static void set_int(lua_State* L, const char* k, lua_Integer v) { lua_pushinteger(L, v); lua_setfield(L, -2, k); }
static void set_str(lua_State* L, const char* k, const char* v) { lua_pushstring(L, v); lua_setfield(L, -2, k); }
static void set_bool(lua_State* L, const char* k, bool v) { lua_pushboolean(L, v ? 1 : 0); lua_setfield(L, -2, k); }
static int fail(lua_State* L, const char* why) { lua_pushnil(L); lua_pushstring(L, why); return 2; }

static int l_info(void* Lv) {
    lua_State* L = (lua_State*)Lv;
    const int nb = H->bond_list(s_bonds, 16);
    lua_createtable(L, 0, 8);
    set_str(L, "id", BH_ID);
    set_int(L, "abi", BLE_PROTO_ABI_VERSION);
    set_int(L, "max_devices", s_max_devices);
    set_str(L, "dir", s_dir);
    set_int(L, "feed", HID_PAD_EVENT_LEN);   // bytes an event of _blehid_pad_read
    set_bool(L, "scanning", s_pair_scan);
    set_int(L, "bonds", nb < 0 ? 0 : nb);
    set_int(L, "bond_capacity", H->bond_capacity());
    return 1;
}

static int l_scan(void* Lv) {
    lua_State* L = (lua_State*)Lv;
    const bool on = lua_toboolean(L, 1) != 0;
    if (on) {
        if (s_bg_scan) { H->scan_stop(); s_bg_scan = false; }
        s_nfound = 0;
        s_pair_seen = H->host.millis32();
        // A new search starts clean: an attempt that failed before a bond
        // was made is forgotten (a failed device that has its bond stays).
        const int nb = H->bond_list(s_bonds, 16);
        for (int i = 0; i < BH_DEV_MAX; i++) {
            BhDev* d = &s_dev[i];
            if (d->state != BH_FAILED || !d->pairing) continue;
            bool bonded = false;
            for (int k = 0; k < nb && !bonded; k++) bonded = memcmp(s_bonds[k].addr, d->addr, 6) == 0;
            if (!bonded) dev_drop(d, BH_FREE);
        }
        // During a connection attempt the stack cannot discover: the scan
        // starts when the attempt is over (scans_update).
        if (!s_connecting && !s_pair_running) {
            s_pair_running = H->scan_start(true, 60, 30);
            if (!s_pair_running) return fail(L, "the scan did not start");
        }
        s_pair_scan = true;
    } else if (s_pair_scan) {
        if (s_pair_running) H->scan_stop();
        s_pair_scan = s_pair_running = false;
    }
    lua_pushboolean(L, 1);
    return 1;
}

static int l_found(void* Lv) {
    lua_State* L = (lua_State*)Lv;
    const uint32_t now = H->host.millis32();
    s_pair_seen = now;
    found_prune(now);
    lua_createtable(L, s_nfound, 0);
    for (int i = 0; i < s_nfound; i++) {
        char a[18];
        addr_text(s_found[i].addr, a);
        lua_createtable(L, 0, 5);
        set_str(L, "addr", a);
        set_int(L, "type", s_found[i].type);
        set_str(L, "name", s_found[i].name);
        set_int(L, "rssi", s_found[i].rssi);
        set_int(L, "age", (lua_Integer)(now - s_found[i].ms));
        lua_rawseti(L, -2, i + 1);
    }
    return 1;
}

static int l_pair(void* Lv) {
    lua_State* L = (lua_State*)Lv;
    uint8_t a[6];
    if (!addr_parse(luaL_checklstring(L, 1, nullptr), a)) return fail(L, "not a Bluetooth address");
    const lua_Integer type = luaL_checkinteger(L, 2);
    if (type < 0 || type > 3) return fail(L, "address type 0 to 3");
    for (int i = 0; i < BH_DEV_MAX; i++)
        if (s_dev[i].pairing && s_dev[i].state >= BH_CONNECTING && s_dev[i].state < BH_READY)
            return fail(L, "another pairing runs");
    // One connection attempt at a time (a paired device may be reconnecting).
    if (s_connecting) return fail(L, "a device is connecting: try again in a moment");
    BhDev* d = dev_by_addr(a);
    if (d && d->state != BH_FAILED && d->state != BH_AWAY) return fail(L, "that device is connected");
    if (d && d->state == BH_FAILED) {
        dev_drop(d, BH_FREE);
        d = nullptr;
    }
    if (!d) {
        const int nb = H->bond_list(s_bonds, 16);
        if (nb >= H->bond_capacity()) return fail(L, "the bond store is full: remove a device in Settings > Ble");
        d = dev_free();
        if (!d) return fail(L, "no free device slot");
        memset(d, 0, sizeof(*d));
        d->link = -1;
        memcpy(d->addr, a, 6);
        d->addr_type = (uint8_t)type;
        dev_sink_init(d);
        for (int i = 0; i < s_nfound; i++)
            if (memcmp(s_found[i].addr, a, 6) == 0) memcpy(d->name, s_found[i].name, sizeof(d->name));
    }
    // The search pauses for the attempt and the device's setup, and goes on
    // after (scans_update) until the app stops it.
    if (s_pair_running) { H->scan_stop(); s_pair_running = false; }
    if (s_bg_scan)   { H->scan_stop(); s_bg_scan = false; }
    d->pairing = d->state != BH_AWAY;
    d->state = BH_FREE;   // dev_connect sets CONNECTING
    if (!dev_connect(d)) {
        d->state = BH_FAILED;
        snprintf(d->reason, sizeof(d->reason), "the connection did not start");
        return fail(L, d->reason);
    }
    lua_pushboolean(L, 1);
    return 1;
}

static int l_devices(void* Lv) {
    lua_State* L = (lua_State*)Lv;
    int n = 0;
    lua_createtable(L, BH_DEV_MAX, 0);
    for (int i = 0; i < BH_DEV_MAX; i++) {
        const BhDev* d = &s_dev[i];
        if (d->state == BH_FREE) continue;
        char a[18];
        addr_text(d->addr, a);
        lua_createtable(L, 0, 17);
        set_str(L, "addr", a);
        set_int(L, "type", d->addr_type);
        set_str(L, "name", d->name);
        set_str(L, "kinds", kinds_text(d->kinds));
        set_str(L, "state", kStateName[d->state]);
        set_str(L, "reason", d->reason);
        set_int(L, "passkey", (lua_Integer)d->passkey);
        set_int(L, "vid", d->vid);
        set_int(L, "pid", d->pid);
        set_int(L, "ready_ms", (lua_Integer)(d->state == BH_READY ? d->t_ready - d->t_seen : 0));
        // What a device that does not come back is doing.
        set_int(L, "adv_age", d->t_adv ? (lua_Integer)(H->host.millis32() - d->t_adv) : -1);
        set_int(L, "tries", d->tries);
        set_int(L, "refused", d->refused);
        set_int(L, "fails", d->fails);
        set_int(L, "last_status", (lua_Integer)d->last_st);
        // A gamepad's layout: its name ("" = none) and the file it came from.
        static const char* const kFrom[] = { "", "mypads", "pads", "builtin" };
        const bool pad = d->state == BH_READY && d->pad_unit >= 0;
        set_str(L, "layout", pad ? d->pad.layout : "");
        set_str(L, "layout_from", pad && d->pad.layout_from < 4 ? kFrom[d->pad.layout_from] : "");
        lua_rawseti(L, -2, ++n);
    }
    return 1;
}

static int l_pad_read(void* Lv) {
    lua_State* L = (lua_State*)Lv;
    static char blob[BH_FEED * HID_PAD_EVENT_LEN];
    int n = 0;
    while (s_feed_count > 0) {
        const int at = (s_feed_head - s_feed_count + BH_FEED) % BH_FEED;
        memcpy(blob + HID_PAD_EVENT_LEN * n, s_feed[at], HID_PAD_EVENT_LEN);
        n++;
        s_feed_count--;
    }
    lua_pushlstring(L, blob, (size_t)(HID_PAD_EVENT_LEN * n));
    lua_pushinteger(L, (lua_Integer)s_feed_seq);
    return 2;
}

// The Gamepad app changed its files: they are read again and the pads set
// up again. Bound functions run under the slot lock (no loop() pass runs).
static int l_reload(void* Lv) {
    lua_State* L = (lua_State*)Lv;
    files_read();
    pads_reload();
    lua_pushboolean(L, 1);
    return 1;
}

// ── The protocol ────────────────────────────────────────────────────────────

static bool bh_init(const void* host, const char* dir) {
    (void)dir;
    const BleHostApi* h = (const BleHostApi*)host;
    if (!h || h->host.abi < BLE_PROTO_ABI_VERSION) return false;
    H = h;
    return true;
}

static void tables_free(void) {
    if (s_dev) H->host.mem_free(s_dev);
    if (s_tab) H->host.mem_free(s_tab);
    if (s_files) H->host.mem_free(s_files);
    s_dev = nullptr;
    s_tab = nullptr;
    s_files = nullptr;
    s_app_dir = nullptr;
}

static bool bh_start(void) {
    s_dev = (BhDev*)H->host.mem_alloc(sizeof(BhDev) * BH_DEV_MAX);
    s_tab = (BleGattEntry*)H->host.mem_alloc(sizeof(BleGattEntry) * BLE_GATT_ENTRIES);
    if (!s_dev || !s_tab) {
        H->host.log("blehid: no room in the protocol pool for its tables (%u bytes)",
                    (unsigned)(sizeof(BhDev) * BH_DEV_MAX + sizeof(BleGattEntry) * BLE_GATT_ENTRIES));
        tables_free();
        return false;
    }
    memset(s_dev, 0, sizeof(BhDev) * BH_DEV_MAX);
    for (int i = 0; i < BH_DEV_MAX; i++) s_dev[i].link = -1;
    s_nfound = 0;
    s_pair_scan = s_pair_running = s_bg_scan = s_connecting = false;
    s_feed_head = s_feed_count = 0;
    const char* dir = H->host.data_dir();
    snprintf(s_dir, sizeof(s_dir), "%s", dir ? dir : "");
    files_read();
    if (!H->central_open()) {
        H->host.log("blehid: the central did not open");
        tables_free();
        return false;
    }
    s_central = true;
    if (!H->own_task(true)) H->host.log("blehid: own_task refused: loop() stays on the mesh task");
    reload_bonds();
    s_started = true;
    int n = 0;
    for (int i = 0; i < BH_DEV_MAX; i++) if (s_dev[i].state == BH_AWAY) n++;
    H->host.log("blehid: started, %d paired device(s)", n);
    return true;
}

static void bh_loop(void) {
    if (!s_started) return;
    for (;;) {
        const int n = H->event_read(s_ev, BH_EV_BATCH);
        for (int i = 0; i < n; i++) on_event(&s_ev[i]);
        if (n < BH_EV_BATCH) break;
    }
    scans_take();
    dev_ticks();
    scans_update();
}

// Everything held is released; the central closes (the stack goes down).
static void bh_stop(void) {
    s_started = false;
    if (s_dev) for (int i = 0; i < BH_DEV_MAX; i++) dev_release(&s_dev[i]);
    static const bool none[128] = {};
    if (H && H->input) { H->input->set_held(none, 0); H->input->mods(0); H->input->pointer(0, 0, 0, 0); }
    if (s_central) H->central_close();
    s_central = false;
    s_pair_scan = s_pair_running = s_bg_scan = s_connecting = false;
    tables_free();
}

static void bh_lua_open(void* L) {
    H->host.lua_bind(L, "_blehid_info", l_info);
    H->host.lua_bind(L, "_blehid_scan", l_scan);
    H->host.lua_bind(L, "_blehid_found", l_found);
    H->host.lua_bind(L, "_blehid_pair", l_pair);
    H->host.lua_bind(L, "_blehid_devices", l_devices);
    H->host.lua_bind(L, "_blehid_pad_read", l_pad_read);
    H->host.lua_bind(L, "_blehid_reload", l_reload);
}

extern "C" const BleProtoOps bleproto_ops = {
    BLE_PROTO_ABI_VERSION,
    BH_ID,
    BH_NAME,
    nullptr,            // needs: none (runs beside any LoRa protocol)
    bh_init,
    bh_start,
    bh_loop,
    bh_stop,
    nullptr,            // flush: nothing to write
    bh_lua_open,
    nullptr,            // lua_close: no reference to a Lua state is kept
    nullptr,            // lua_tick
};
