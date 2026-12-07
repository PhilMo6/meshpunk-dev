// slottest_ble.cpp — the BLE slot's test protocol,
// slottest.bleproto[.rv32].elf (README.md). start() opens the scan (the
// Bluetooth stack up with no service and no advertising) and stop() closes
// it. Its Lua binding _slottest_ble(cmd, ...) runs one command against the
// scan calls of the BLE slot's host API (ble_proto_abi.h) and returns what
// they gave. loop() only counts.

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "ble_proto_abi.h"
#include "slottest.h"

static const BleHostApi* H = nullptr;
static bool     s_started = false;   // start() returned true
static uint32_t s_loops = 0;         // loop() calls since init()

// The host's report ring holds 64 reports (ble_proto_abi.h scan_read); one
// "read" takes at most that many.
#define ST_RING 64
static BleAdvReport s_reports[ST_RING];

// The advertiser address as written out: addr[5] first (addr[0] is the
// least significant byte, ble_proto_abi.h). out: 18 bytes.
static void st_addr(const uint8_t* a, char* out) {
    static const char kDigits[] = "0123456789ABCDEF";
    for (int i = 0; i < 6; i++) {
        const uint8_t b = a[5 - i];
        out[3 * i]     = kDigits[b >> 4];
        out[3 * i + 1] = kDigits[b & 0x0F];
        out[3 * i + 2] = (i < 5) ? ':' : '\0';
    }
}

// ── The binding ─────────────────────────────────────────────────────────────
// _slottest_ble(cmd, ...):
//  "info", "error"                    slottest.h
//  "start", active [, interval_ms [, window_ms]]
//                                  -> scan_start(active, interval_ms, window_ms):
//                                     true or false; interval_ms and window_ms
//                                     default 0 (the stack's 30 ms), 0 to
//                                     65535 here (the host takes 3 to 10240)
//  "stop"                          -> true, after scan_stop()
//  "read" [, max]                  -> { report, ... } from scan_read(max),
//                                     oldest first; max 1 to 64, default 64.
//                                     A report: { addr = "AA:BB:CC:DD:EE:FF",
//                                     type = addr_type, rssi = dBm (127: none),
//                                     adv = adv_type, data = hex string,
//                                     ms = millis32 when it arrived }
static int st_lua(void* Lv) {
    lua_State* L = (lua_State*)Lv;
    const char* cmd = luaL_checklstring(L, 1, nullptr);
    const int common = st_common_cmd(L, cmd, "ble", BLE_PROTO_ABI_VERSION, s_started, s_loops);
    if (common >= 0) return common;

    if (strcmp(cmd, "start") == 0) {
        const bool active = st_bool_arg(L, 2, "start: active");
        const lua_Integer interval = st_int_arg(L, 3, false, 0, 0, 65535, "start: interval_ms");
        const lua_Integer window = st_int_arg(L, 4, false, 0, 0, 65535, "start: window_ms");
        lua_pushboolean(L, H->scan_start(active, (uint16_t)interval, (uint16_t)window) ? 1 : 0);
        return 1;
    }
    if (strcmp(cmd, "stop") == 0) {
        H->scan_stop();
        lua_pushboolean(L, 1);
        return 1;
    }
    if (strcmp(cmd, "read") == 0) {
        const int max = (int)st_int_arg(L, 2, false, ST_RING, 1, ST_RING, "read: max");
        const int n = H->scan_read(s_reports, max);
        lua_createtable(L, n > 0 ? n : 0, 0);
        for (int i = 0; i < n; i++) {
            const BleAdvReport* r = &s_reports[i];
            char addr[18];
            char data[2 * sizeof(r->data) + 1];
            const int len = r->data_len <= (int)sizeof(r->data) ? r->data_len : (int)sizeof(r->data);
            st_addr(r->addr, addr);
            st_hex(r->data, len, data);
            lua_createtable(L, 0, 6);
            st_set_str(L, "addr", addr);
            st_set_int(L, "type", (lua_Integer)r->addr_type);
            st_set_int(L, "rssi", (lua_Integer)r->rssi);
            st_set_int(L, "adv", (lua_Integer)r->adv_type);
            st_set_str(L, "data", data);
            st_set_int(L, "ms", (lua_Integer)r->ms);
            lua_rawseti(L, -2, i + 1);
        }
        return 1;
    }
    return st_unknown_cmd(L, cmd, "ble");
}

// ── The protocol ────────────────────────────────────────────────────────────

static bool st_init(const void* host, const char* dir) {
    (void)dir;
    const BleHostApi* h = (const BleHostApi*)host;
    if (!h || h->host.abi < BLE_PROTO_ABI_VERSION) return false;
    H = h;
    s_started = false;
    s_loops = 0;
    H->host.log("slottest: init");
    return true;
}

static bool st_start(void) {
    if (!H->scan_open()) {
        H->host.log("slottest: scan_open failed");
        return false;
    }
    s_started = true;
    H->host.log("slottest: started, scan open");
    return true;
}

static void st_loop(void) {
    s_loops++;
}

// ble_proto_abi.h: a protocol that opened the scan closes it in stop(); the
// stack goes down and its RAM is freed. A scan that is not open is left as
// it is (the stop() after a failed start()).
static void st_stop(void) {
    s_started = false;
    H->scan_close();
}

static void st_lua_open(void* L) {
    H->host.lua_bind(L, "_slottest_ble", st_lua);
}

extern "C" const BleProtoOps bleproto_ops = {
    BLE_PROTO_ABI_VERSION,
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
