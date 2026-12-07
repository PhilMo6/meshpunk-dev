// spectrum_wifi.cpp — the WiFi slot's spectrum protocol,
// spectrum.wifiproto[.rv32].elf (README.md). It turns the radio on without
// joining a network, runs one scan after another and keeps what the scans
// heard in a table of access points.
//
// wifi_proto_abi.h: the radio and scan calls are made on the task that runs
// Lua only, so they are in start(), stop() and lua_tick(); this protocol has
// no loop(). Its bindings and lua_tick() run on that one task and never
// overlap.

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "wifi_proto_abi.h"
#include "spectrum.h"

static const WifiHostApi* H = nullptr;

// The table's size, and the most records taken from one scan (scan_read
// gives the strongest first and drops the rest).
#define SP_APS          64
#define SP_DWELL_MS     120
#define SP_DWELL_MAX_MS 1500        // scan_start's limit (wifi_proto_abi.h)
#define SP_CHANNEL_MAX  14

struct Ap {
    bool     used;
    uint8_t  bssid[6];
    char     ssid[33];              // NUL-terminated; "" for a hidden network
    uint8_t  channel, second, auth, phy;
    int8_t   rssi;                  // in the last scan that heard it
    uint32_t round;                 // the last scan that heard it
    uint32_t count;                 // scans that heard it
};

static bool     s_started = false;  // start() returned true
static bool     s_running = false;  // _spec_wifi_start to _spec_wifi_stop
static bool     s_scanning = false; // a scan was started and its end not seen yet
static bool     s_drop = false;     // the running scan's records are not wanted
static bool     s_active = false;
static uint16_t s_dwell_ms = SP_DWELL_MS;
static uint8_t  s_channel = 0;
static uint32_t s_round = 0;        // scans finished since _start
static uint32_t s_t_scan = 0;       // millis32 at the running scan's start
static uint32_t s_ms = 0;           // the last finished scan's time
static const char* s_error = nullptr;   // why the scans stopped by themselves
static Ap           s_aps[SP_APS];
static WifiApRecord s_recs[SP_APS];

// A MAC address written out bssid[0] first. out: 18 bytes.
static void sp_mac(const uint8_t* m, char* out) {
    static const char kDigits[] = "0123456789ABCDEF";
    for (int i = 0; i < 6; i++) {
        out[3 * i]     = kDigits[m[i] >> 4];
        out[3 * i + 1] = kDigits[m[i] & 0x0F];
        out[3 * i + 2] = (i < 5) ? ':' : 0;
    }
}

// The table entry of bssid: its own, else a free one, else the entry whose
// last scan lies furthest back (the weakest of several). A scan gives at
// most SP_APS records, one per BSSID, so an entry an earlier record of the
// same scan has written is never the one replaced.
static Ap* ap_entry(const uint8_t* bssid) {
    Ap* spare = nullptr;
    Ap* oldest = nullptr;
    for (Ap& a : s_aps) {
        if (!a.used) {
            if (!spare) spare = &a;
            continue;
        }
        if (memcmp(a.bssid, bssid, sizeof(a.bssid)) == 0) return &a;
        if (!oldest || a.round < oldest->round ||
            (a.round == oldest->round && a.rssi < oldest->rssi)) oldest = &a;
    }
    Ap* a = spare ? spare : oldest;
    memset(a, 0, sizeof(*a));
    a->used = true;
    memcpy(a->bssid, bssid, sizeof(a->bssid));
    return a;
}

// The records of scan s_round into the table.
static void merge(int n) {
    for (int i = 0; i < n; i++) {
        const WifiApRecord* r = &s_recs[i];
        Ap* a = ap_entry(r->bssid);
        memcpy(a->ssid, r->ssid, sizeof(a->ssid));
        a->ssid[sizeof(a->ssid) - 1] = 0;
        a->channel = r->primary;
        a->second = r->second;
        a->auth = r->authmode;
        a->phy = r->phy;
        a->rssi = r->rssi;
        a->round = s_round;
        a->count++;
    }
}

// ── Bindings ────────────────────────────────────────────────────────────────

// _spec_wifi_info() -> { id, slot, abi, running, max_aps }.
static int sp_info(void* Lv) {
    lua_State* L = (lua_State*)Lv;
    lua_createtable(L, 0, 5);
    sp_set_str(L, "id", SPECTRUM_ID);
    sp_set_str(L, "slot", "wifi");
    sp_set_int(L, "abi", WIFI_PROTO_ABI_VERSION);
    sp_set_bool(L, "running", s_running);
    sp_set_int(L, "max_aps", SP_APS);
    return 1;
}

// _spec_wifi_start{ active, dwell_ms, channel } -> true, or nil and a
// reason. active false (default): the radio only listens; true: it sends
// probe requests. dwell_ms 1 to 1500 (default 120): the time on each
// channel. channel 0 (default) = every channel, 1 to 14 = that one. The
// table starts empty and scan follows scan until _spec_wifi_stop(). A scan
// an earlier _start left running ends first and is not counted.
static int sp_start(void* Lv) {
    lua_State* L = (lua_State*)Lv;
    const bool have = sp_opts(L, "_spec_wifi_start");
    if (!s_started) return sp_fail(L, "the radio did not come on");
    const bool active = sp_opt_bool(L, have, "active", false);
    const float dwell = sp_opt_num(L, have, "dwell_ms", (float)SP_DWELL_MS);
    const float channel = sp_opt_num(L, have, "channel", 0.0f);
    if (!(dwell >= 1.0f && dwell <= (float)SP_DWELL_MAX_MS)) return sp_fail(L, "dwell_ms: 1 to 1500");
    if (!(channel >= 0.0f && channel <= (float)SP_CHANNEL_MAX)) return sp_fail(L, "channel: 0 to 14");
    s_active = active;
    s_dwell_ms = (uint16_t)dwell;
    s_channel = (uint8_t)channel;
    memset(s_aps, 0, sizeof(s_aps));
    s_round = 0;
    s_ms = 0;
    s_error = nullptr;
    s_drop = s_scanning;
    s_running = true;
    lua_pushboolean(L, 1);
    return 1;
}

// _spec_wifi_read() -> { running, scanning, round, ms, n, aps [, error] }:
// round = scans finished since _start, ms = the last one's time, aps = the n
// access points of the table, in no order, each { bssid =
// "AA:BB:CC:DD:EE:FF", ssid ("" hidden), channel, second (0 none, 1 above,
// 2 below), rssi (dBm, in the last scan that heard it), auth, phy (bit 0
// 11b, 1 11g, 2 11n, 3 11ax), round (the last scan that heard it), count
// (scans that heard it) }; error = why the scans stopped by themselves.
static int sp_read(void* Lv) {
    lua_State* L = (lua_State*)Lv;
    lua_createtable(L, 0, 7);
    sp_set_bool(L, "running", s_running);
    sp_set_bool(L, "scanning", s_scanning);
    sp_set_int(L, "round", (lua_Integer)s_round);
    sp_set_int(L, "ms", (lua_Integer)s_ms);
    if (s_error) sp_set_str(L, "error", s_error);
    lua_createtable(L, SP_APS, 0);
    int n = 0;
    for (const Ap& a : s_aps) {
        if (!a.used) continue;
        char bssid[18];
        sp_mac(a.bssid, bssid);
        lua_createtable(L, 0, 9);
        sp_set_str(L, "bssid", bssid);
        sp_set_str(L, "ssid", a.ssid);
        sp_set_int(L, "channel", a.channel);
        sp_set_int(L, "second", a.second);
        sp_set_int(L, "rssi", a.rssi);
        sp_set_int(L, "auth", a.auth);
        sp_set_int(L, "phy", a.phy);
        sp_set_int(L, "round", (lua_Integer)a.round);
        sp_set_int(L, "count", (lua_Integer)a.count);
        lua_rawseti(L, -2, ++n);
    }
    lua_setfield(L, -2, "aps");
    sp_set_int(L, "n", n);
    return 1;
}

// _spec_wifi_stop() -> true. A scan in progress ends by itself; its records
// are dropped. The table stays readable.
static int sp_stop(void* Lv) {
    lua_State* L = (lua_State*)Lv;
    s_running = false;
    lua_pushboolean(L, 1);
    return 1;
}

// ── The protocol ────────────────────────────────────────────────────────────

static bool sp_init(const void* host, const char* dir) {
    (void)dir;
    const WifiHostApi* h = (const WifiHostApi*)host;
    if (!h || h->host.abi < WIFI_PROTO_ABI_VERSION) return false;
    H = h;
    s_started = false;
    s_running = false;
    s_scanning = false;
    s_drop = false;
    return true;
}

// The WiFi row runs start() and stop() on the Lua task without the mesh
// lock (wifi_proto_abi.h), where up() may block (about 2.5 s on the
// T-Display P4).
static bool sp_start_proto(void) {
    if (!H->up()) {
        H->host.log("spectrum: the radio did not come on");
        return false;
    }
    s_started = true;
    H->host.log("spectrum: started, radio on");
    return true;
}

// One step a call. A scan that was started is followed to its end whether
// or not the scans still run, so its records never stay with the driver.
static void sp_lua_tick(void* Lv) {
    (void)Lv;
    if (s_scanning) {
        const int n = H->scan_done();
        if (n == -1) return;
        s_scanning = false;
        const bool wanted = s_running && !s_drop;
        s_drop = false;
        if (n < 0) {
            if (wanted) {
                s_error = "the scan did not end";
                s_running = false;
            }
            return;
        }
        if (!wanted) {
            H->scan_read(s_recs, 0);
            return;
        }
        const int got = H->scan_read(s_recs, SP_APS);
        if (got < 0) {
            s_error = "scan_read failed";
            s_running = false;
            return;
        }
        s_round++;
        s_ms = H->host.millis32() - s_t_scan;
        merge(got);
        return;
    }
    if (!s_running) return;
    if (!H->scan_start(s_active, s_dwell_ms, s_channel)) {
        s_error = "scan_start failed";
        s_running = false;
        return;
    }
    s_t_scan = H->host.millis32();
    s_scanning = true;
}

// wifi_proto_abi.h: stop() leaves the radio off. down() ends a scan in
// progress and drops its records.
static void sp_stop_proto(void) {
    s_running = false;
    s_started = false;
    s_scanning = false;
    s_drop = false;
    H->down();
}

static void sp_lua_open(void* L) {
    H->host.lua_bind(L, "_spec_wifi_info", sp_info);
    H->host.lua_bind(L, "_spec_wifi_start", sp_start);
    H->host.lua_bind(L, "_spec_wifi_read", sp_read);
    H->host.lua_bind(L, "_spec_wifi_stop", sp_stop);
}

extern "C" const WifiProtoOps wifiproto_ops = {
    WIFI_PROTO_ABI_VERSION,
    SPECTRUM_ID,
    SPECTRUM_NAME,
    nullptr,            // needs: none
    sp_init,
    sp_start_proto,
    nullptr,            // loop: the scans are driven from lua_tick
    sp_stop_proto,
    nullptr,            // flush: nothing to persist
    sp_lua_open,
    nullptr,            // lua_close: no reference to a Lua state is kept
    sp_lua_tick,
};
