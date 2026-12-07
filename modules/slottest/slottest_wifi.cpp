// slottest_wifi.cpp — the WiFi slot's test protocol,
// slottest.wifiproto[.rv32].elf (README.md). start() turns the radio on in
// station mode (up) and joins nothing; stop() turns it off (down). Its Lua
// binding _slottest_wifi(cmd, ...) runs one command against the scan calls
// of the WiFi slot's host API (wifi_proto_abi.h) and returns what they gave.
// wifi_proto_abi.h: the WiFi calls run on the Lua task only, so they are
// made from start(), stop() and the binding; loop() runs on the mesh task
// and only counts.

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "wifi_proto_abi.h"
#include "slottest.h"

static const WifiHostApi* H = nullptr;
static bool     s_started = false;   // start() returned true
static uint32_t s_loops = 0;         // loop() calls since init()

// One "read" takes at most this many records; scan_read drops the rest of
// the scan's records (wifi_proto_abi.h).
#define ST_RECORDS 64
static WifiApRecord s_records[ST_RECORDS];

// A MAC address written out bssid[0] first. out: 18 bytes.
static void st_mac(const uint8_t* m, char* out) {
    static const char kDigits[] = "0123456789ABCDEF";
    for (int i = 0; i < 6; i++) {
        out[3 * i]     = kDigits[m[i] >> 4];
        out[3 * i + 1] = kDigits[m[i] & 0x0F];
        out[3 * i + 2] = (i < 5) ? ':' : '\0';
    }
}

// ── The binding ─────────────────────────────────────────────────────────────
// _slottest_wifi(cmd, ...):
//  "info", "error"                    slottest.h
//  "scan", active, dwell_ms [, channel]
//                                  -> scan_start(active, dwell_ms, channel):
//                                     true or false; channel default 0 (every
//                                     channel); dwell_ms 0 to 65535 and
//                                     channel 0 to 255 here (the host takes
//                                     1 to 1500 and 0 to 14)
//  "done"                          -> scan_done(): -1 running, n >= 0
//                                     records, -2 nothing to report
//  "read" [, max]                  -> { record, ... } from scan_read(max),
//                                     strongest first; max 0 to 64, default
//                                     64 (0 drops the records); nil, reason
//                                     when scan_read returned -1. A record:
//                                     { bssid = "AA:BB:CC:DD:EE:FF", ssid,
//                                     channel = primary, second, rssi = dBm,
//                                     auth = authmode, phy = the phy bits }
static int st_lua(void* Lv) {
    lua_State* L = (lua_State*)Lv;
    const char* cmd = luaL_checklstring(L, 1, nullptr);
    const int common = st_common_cmd(L, cmd, "wifi", WIFI_PROTO_ABI_VERSION, s_started, s_loops);
    if (common >= 0) return common;

    if (strcmp(cmd, "scan") == 0) {
        const bool active = st_bool_arg(L, 2, "scan: active");
        const lua_Integer dwell = st_int_arg(L, 3, true, 0, 0, 65535, "scan: dwell_ms");
        const lua_Integer channel = st_int_arg(L, 4, false, 0, 0, 255, "scan: channel");
        lua_pushboolean(L, H->scan_start(active, (uint16_t)dwell, (uint8_t)channel) ? 1 : 0);
        return 1;
    }
    if (strcmp(cmd, "done") == 0) {
        lua_pushinteger(L, (lua_Integer)H->scan_done());
        return 1;
    }
    if (strcmp(cmd, "read") == 0) {
        const int max = (int)st_int_arg(L, 2, false, ST_RECORDS, 0, ST_RECORDS, "read: max");
        const int n = H->scan_read(s_records, max);
        if (n < 0) return st_fail(L, "scan_read returned -1 (no finished scan, or refused)");
        lua_createtable(L, n, 0);
        for (int i = 0; i < n; i++) {
            const WifiApRecord* r = &s_records[i];
            char bssid[18];
            st_mac(r->bssid, bssid);
            size_t ssid_len = 0;
            while (ssid_len < sizeof(r->ssid) && r->ssid[ssid_len] != '\0') ssid_len++;
            lua_createtable(L, 0, 7);
            st_set_str(L, "bssid", bssid);
            lua_pushlstring(L, r->ssid, ssid_len);
            lua_setfield(L, -2, "ssid");
            st_set_int(L, "channel", (lua_Integer)r->primary);
            st_set_int(L, "second", (lua_Integer)r->second);
            st_set_int(L, "rssi", (lua_Integer)r->rssi);
            st_set_int(L, "auth", (lua_Integer)r->authmode);
            st_set_int(L, "phy", (lua_Integer)r->phy);
            lua_rawseti(L, -2, i + 1);
        }
        return 1;
    }
    return st_unknown_cmd(L, cmd, "wifi");
}

// ── The protocol ────────────────────────────────────────────────────────────

static bool st_init(const void* host, const char* dir) {
    (void)dir;
    const WifiHostApi* h = (const WifiHostApi*)host;
    if (!h || h->host.abi < WIFI_PROTO_ABI_VERSION) return false;
    H = h;
    s_started = false;
    s_loops = 0;
    H->host.log("slottest: init");
    return true;
}

// The WiFi row runs start() and stop() on the Lua task without the mesh
// lock (wifi_proto_abi.h), where up() may block (about 2.5 s on the
// T-Display P4).
static bool st_start(void) {
    if (!H->up()) {
        H->host.log("slottest: up failed");
        return false;
    }
    s_started = true;
    H->host.log("slottest: started, radio on");
    return true;
}

static void st_loop(void) {
    s_loops++;
}

// wifi_proto_abi.h: stop() leaves the radio off; the slot turns nothing off
// itself.
static void st_stop(void) {
    s_started = false;
    H->down();
}

static void st_lua_open(void* L) {
    H->host.lua_bind(L, "_slottest_wifi", st_lua);
}

extern "C" const WifiProtoOps wifiproto_ops = {
    WIFI_PROTO_ABI_VERSION,
    SLOTTEST_ID,
    SLOTTEST_NAME,
    nullptr,            // needs: none
    st_init,
    st_start,
    st_loop,
    st_stop,
    nullptr,            // flush: nothing to persist
    st_lua_open,
    nullptr,            // lua_close: no reference to a Lua state is kept
    nullptr,            // lua_tick
};
