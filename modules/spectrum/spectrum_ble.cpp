// spectrum_ble.cpp — the BLE slot's spectrum protocol,
// spectrum.bleproto[.rv32].elf (README.md). It opens the scan (the
// Bluetooth stack up with no service and no advertising) and keeps the
// advertisers it hears in a table of devices: levels, a short level history,
// the name and the manufacturer a device advertises.
//
// ble_proto_abi.h: scan_open and scan_close are called from start() and
// stop(); scan_start and scan_stop from the bindings; scan_read from loop()
// and from _spec_ble_start. The engine makes all of those calls with the
// mesh lock held, so none overlaps another.
//
// Advertising data is a row of AD structures: a length byte, a type byte and
// length - 1 data bytes (Bluetooth Core Specification, Vol 3, Part C,
// section 11). The types read here are from the Core Specification
// Supplement, Part A: 0x08 shortened local name, 0x09 complete local name,
// 0xFF manufacturer specific data, whose first two bytes are the company
// identifier, least significant byte first.

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "ble_proto_abi.h"
#include "spectrum.h"

static const BleHostApi* H = nullptr;

#define SP_DEVS        64           // the table
#define SP_IN          16           // reports taken from the host's ring in one call
#define SP_RING        64           // the host's ring (ble_proto_abi.h scan_read)
#define SP_HIST        8            // levels kept per device
#define SP_NAME        29           // the longest name one AD structure of 31 bytes holds
#define SP_NO_RSSI     127          // a report without a level (ble_proto_abi.h)
#define SP_MS_MIN      3            // scan_start's range for a value that is not 0
#define SP_MS_MAX      10240
#define SP_MS_DEFAULT  30           // what scan_start takes 0 as (ble_proto_abi.h)
#define AD_NAME_SHORT  0x08
#define AD_NAME_FULL   0x09
#define AD_MFR_DATA    0xFF

struct Dev {
    bool     used;
    uint8_t  addr[6];               // addr[0] the least significant byte
    uint8_t  addr_type;
    bool     has_rssi;              // a report with a level was heard
    int8_t   rssi;                  // the last level
    int8_t   max;                   // the strongest level
    uint8_t  adv;                   // bit n: a report of adv_type n was heard
    bool     name_full;             // name is a complete local name
    uint8_t  name_len;
    bool     has_company;
    uint16_t company;
    uint32_t count;                 // reports
    uint32_t ms;                    // millis32 of the last report
    uint8_t  hist[SP_HIST];         // the last levels as level bytes, a ring
    uint8_t  hist_n;                // levels held
    uint8_t  hist_at;               // where the next level goes
    char     name[SP_NAME];
};

static bool s_started = false;      // start() returned true: the scan is open
static bool s_running = false;      // _spec_ble_start to _spec_ble_stop
static Dev  s_devs[SP_DEVS];
static BleAdvReport s_in[SP_IN];

// The advertiser address as written out: addr[5] first. out: 18 bytes.
static void sp_addr(const uint8_t* a, char* out) {
    static const char kDigits[] = "0123456789ABCDEF";
    for (int i = 0; i < 6; i++) {
        const uint8_t b = a[5 - i];
        out[3 * i]     = kDigits[b >> 4];
        out[3 * i + 1] = kDigits[b & 0x0F];
        out[3 * i + 2] = (i < 5) ? ':' : 0;
    }
}

// The reverse of sp_addr: 17 characters into addr. false: not an address.
static bool sp_addr_parse(const char* s, size_t len, uint8_t* addr) {
    if (len != 17) return false;
    for (int i = 0; i < 6; i++) {
        uint8_t b = 0;
        for (int k = 0; k < 2; k++) {
            const char c = s[3 * i + k];
            uint8_t v;
            if (c >= '0' && c <= '9') v = (uint8_t)(c - '0');
            else if (c >= 'A' && c <= 'F') v = (uint8_t)(c - 'A' + 10);
            else if (c >= 'a' && c <= 'f') v = (uint8_t)(c - 'a' + 10);
            else return false;
            b = (uint8_t)((b << 4) | v);
        }
        if (i < 5 && s[3 * i + 2] != ':') return false;
        addr[5 - i] = b;
    }
    return true;
}

// The table entry of an advertiser: its own, else a free one, else the
// entry heard longest ago.
static Dev* dev_entry(const BleAdvReport* r) {
    Dev* spare = nullptr;
    Dev* oldest = nullptr;
    for (Dev& d : s_devs) {
        if (!d.used) {
            if (!spare) spare = &d;
            continue;
        }
        if (d.addr_type == r->addr_type && memcmp(d.addr, r->addr, sizeof(d.addr)) == 0) return &d;
        if (!oldest || (uint32_t)(r->ms - d.ms) > (uint32_t)(r->ms - oldest->ms)) oldest = &d;
    }
    Dev* d = spare ? spare : oldest;
    memset(d, 0, sizeof(*d));
    d->used = true;
    memcpy(d->addr, r->addr, sizeof(d->addr));
    d->addr_type = r->addr_type;
    return d;
}

// A name's bytes into d: control characters become '?'.
static void dev_name(Dev* d, const uint8_t* p, uint8_t len, bool full) {
    if (len > SP_NAME) len = SP_NAME;
    for (uint8_t i = 0; i < len; i++) d->name[i] = (p[i] < 0x20 || p[i] == 0x7F) ? '?' : (char)p[i];
    d->name_len = len;
    d->name_full = full;
}

// The AD structures of one report. A length of 0 ends the data; a structure
// that runs past the end is not read.
static void dev_parse(Dev* d, const uint8_t* p, uint8_t len) {
    uint8_t i = 0;
    while (i + 1 < len) {
        const uint8_t l = p[i];
        if (l == 0 || i + 1 + l > len) return;
        const uint8_t type = p[i + 1];
        const uint8_t* data = &p[i + 2];
        const uint8_t n = (uint8_t)(l - 1);
        if (type == AD_NAME_FULL) dev_name(d, data, n, true);
        else if (type == AD_NAME_SHORT && !d->name_full) dev_name(d, data, n, false);
        else if (type == AD_MFR_DATA && n >= 2) {
            d->company = (uint16_t)(data[0] | (data[1] << 8));
            d->has_company = true;
        }
        i = (uint8_t)(i + 1 + l);
    }
}

static void dev_report(const BleAdvReport* r) {
    Dev* d = dev_entry(r);
    d->count++;
    d->ms = r->ms;
    if (r->adv_type < 8) d->adv |= (uint8_t)(1u << r->adv_type);
    if (r->rssi != SP_NO_RSSI) {
        if (!d->has_rssi || r->rssi > d->max) d->max = r->rssi;
        d->rssi = r->rssi;
        d->has_rssi = true;
        d->hist[d->hist_at] = sp_level((float)r->rssi);
        d->hist_at = (uint8_t)((d->hist_at + 1) % SP_HIST);
        if (d->hist_n < SP_HIST) d->hist_n++;
    }
    dev_parse(d, r->data, r->data_len > sizeof(r->data) ? (uint8_t)sizeof(r->data) : r->data_len);
}

// One device as a Lua table on the stack: { addr = "AA:BB:CC:DD:EE:FF",
// type, count, age, adv, name, hist [, rssi, max] [, company] }.
static void dev_push(lua_State* L, const Dev* d, uint32_t now) {
    char addr[18];
    sp_addr(d->addr, addr);
    uint8_t hist[SP_HIST];
    const uint8_t first = d->hist_n < SP_HIST ? 0 : d->hist_at;
    for (uint8_t i = 0; i < d->hist_n; i++) hist[i] = d->hist[(first + i) % SP_HIST];
    lua_createtable(L, 0, 10);
    sp_set_str(L, "addr", addr);
    sp_set_int(L, "type", d->addr_type);
    sp_set_int(L, "count", (lua_Integer)d->count);
    sp_set_int(L, "age", (lua_Integer)(uint32_t)(now - d->ms));
    sp_set_int(L, "adv", d->adv);
    sp_set_bytes(L, "name", (const uint8_t*)d->name, d->name_len);
    sp_set_bytes(L, "hist", hist, d->hist_n);
    if (d->has_rssi) {
        sp_set_int(L, "rssi", d->rssi);
        sp_set_int(L, "max", d->max);
    }
    if (d->has_company) sp_set_int(L, "company", d->company);
}

// ── Bindings ────────────────────────────────────────────────────────────────

// _spec_ble_info() -> { id, slot, abi, running, max_devices, hist }.
static int sp_info(void* Lv) {
    lua_State* L = (lua_State*)Lv;
    lua_createtable(L, 0, 6);
    sp_set_str(L, "id", SPECTRUM_ID);
    sp_set_str(L, "slot", "ble");
    sp_set_int(L, "abi", BLE_PROTO_ABI_VERSION);
    sp_set_bool(L, "running", s_running);
    sp_set_int(L, "max_devices", SP_DEVS);
    sp_set_int(L, "hist", SP_HIST);
    return 1;
}

static bool ms_ok(float v) {
    return v == 0.0f || (v >= (float)SP_MS_MIN && v <= (float)SP_MS_MAX);
}

// _spec_ble_start{ active, interval_ms, window_ms } -> true, or nil and a
// reason. active (default false): scan requests are sent and scan responses
// arrive as reports too. interval_ms and window_ms: 0 (default, the stack's
// 30 ms) or 3 to 10240, the window at most the interval. A refused value
// changes nothing. When the Bluetooth stack does not start the scan, no
// scan runs afterwards and the table stays as it was. Otherwise the new
// scan replaces one that runs, the reports already in the host's ring are
// dropped and the table starts empty.
static int sp_start(void* Lv) {
    lua_State* L = (lua_State*)Lv;
    const bool have = sp_opts(L, "_spec_ble_start");
    if (!s_started) return sp_fail(L, "the scan did not open");
    const bool active = sp_opt_bool(L, have, "active", false);
    const float interval = sp_opt_num(L, have, "interval_ms", 0.0f);
    const float window = sp_opt_num(L, have, "window_ms", 0.0f);
    if (!ms_ok(interval) || !ms_ok(window)) return sp_fail(L, "interval_ms and window_ms: 0, or 3 to 10240");
    const float itvl = interval == 0.0f ? (float)SP_MS_DEFAULT : interval;
    const float win = window == 0.0f ? (float)SP_MS_DEFAULT : window;
    if (win > itvl) return sp_fail(L, "window_ms: at most interval_ms (0 counts as 30)");
    // scan_start ends a discovery that runs and starts the new one. After a
    // failure one may still run, or none (ble_proto_abi.h): scan_stop makes
    // it none.
    if (!H->scan_start(active, (uint16_t)interval, (uint16_t)window)) {
        H->scan_stop();
        s_running = false;
        return sp_fail(L, "the Bluetooth stack did not start the scan; none runs now");
    }
    // What the ring holds was heard before this scan or in its first
    // moments: dropped.
    for (int i = 0; i < SP_RING / SP_IN + 1; i++) {
        if (H->scan_read(s_in, SP_IN) <= 0) break;
    }
    memset(s_devs, 0, sizeof(s_devs));
    s_running = true;
    lua_pushboolean(L, 1);
    return 1;
}

// _spec_ble_read() -> { running, n, devices }: the n devices of the table,
// in no order.
// _spec_ble_read(addr [, type]) -> that device, or nil when the table has
// none with the address (and the address type, when given).
// A device: { addr = "AA:BB:CC:DD:EE:FF", type (0 public, 1 random, 2 / 3 a
// resolved identity), count (reports), age (ms since the last report), adv
// (bit n: a report of advertising type n was heard; 4 = a scan response),
// name ("" when none was advertised), hist (the last levels, at most 8,
// oldest first, as level bytes: spectrum.h), rssi and max (dBm, the last and
// the strongest level; absent while no report had one), company (the
// company identifier of its manufacturer data; absent when none) }.
static int sp_read(void* Lv) {
    lua_State* L = (lua_State*)Lv;
    const uint32_t now = H->host.millis32();
    if (lua_type(L, 1) == LUA_TSTRING) {
        size_t len = 0;
        const char* s = lua_tolstring(L, 1, &len);
        uint8_t addr[6];
        if (!sp_addr_parse(s, len, addr)) return luaL_error(L, "_spec_ble_read: an address AA:BB:CC:DD:EE:FF expected");
        int want = -1;
        if (lua_type(L, 2) == LUA_TNUMBER) {
            const float t = (float)lua_tonumberx(L, 2, nullptr);
            if (!(t >= 0.0f && t <= 3.0f)) return luaL_error(L, "_spec_ble_read: an address type 0 to 3 expected");
            want = (int)t;
        }
        for (const Dev& d : s_devs) {
            if (!d.used || memcmp(d.addr, addr, sizeof(addr)) != 0) continue;
            if (want >= 0 && want != (int)d.addr_type) continue;
            dev_push(L, &d, now);
            return 1;
        }
        lua_pushnil(L);
        return 1;
    }
    lua_createtable(L, 0, 3);
    sp_set_bool(L, "running", s_running);
    lua_createtable(L, SP_DEVS, 0);
    int n = 0;
    for (const Dev& d : s_devs) {
        if (!d.used) continue;
        dev_push(L, &d, now);
        lua_rawseti(L, -2, ++n);
    }
    lua_setfield(L, -2, "devices");
    sp_set_int(L, "n", n);
    return 1;
}

// _spec_ble_stop() -> true. The table stays readable.
static int sp_stop(void* Lv) {
    lua_State* L = (lua_State*)Lv;
    if (s_started) H->scan_stop();
    s_running = false;
    lua_pushboolean(L, 1);
    return 1;
}

// ── The protocol ────────────────────────────────────────────────────────────

static bool sp_init(const void* host, const char* dir) {
    (void)dir;
    const BleHostApi* h = (const BleHostApi*)host;
    if (!h || h->host.abi < BLE_PROTO_ABI_VERSION) return false;
    H = h;
    s_started = false;
    s_running = false;
    return true;
}

static bool sp_start_proto(void) {
    if (!H->scan_open()) {
        H->host.log("spectrum: the scan did not open");
        return false;
    }
    s_started = true;
    H->host.log("spectrum: started, scan open");
    return true;
}

// Up to SP_IN reports a call from the host's ring into the table.
static void sp_loop(void) {
    if (!s_running) return;
    const int n = H->scan_read(s_in, SP_IN);
    for (int i = 0; i < n; i++) dev_report(&s_in[i]);
}

// ble_proto_abi.h: stop() closes the scan it opened, which shuts the
// Bluetooth stack down.
static void sp_stop_proto(void) {
    s_running = false;
    s_started = false;
    H->scan_close();
}

static void sp_lua_open(void* L) {
    H->host.lua_bind(L, "_spec_ble_info", sp_info);
    H->host.lua_bind(L, "_spec_ble_start", sp_start);
    H->host.lua_bind(L, "_spec_ble_read", sp_read);
    H->host.lua_bind(L, "_spec_ble_stop", sp_stop);
}

extern "C" const BleProtoOps bleproto_ops = {
    BLE_PROTO_ABI_VERSION,
    SPECTRUM_ID,
    SPECTRUM_NAME,
    nullptr,            // needs: none
    sp_init,
    sp_start_proto,
    sp_loop,
    sp_stop_proto,
    nullptr,            // flush: nothing to persist
    sp_lua_open,
    nullptr,            // lua_close: no reference to a Lua state is kept
    nullptr,            // lua_tick
};
