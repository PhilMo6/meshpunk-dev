#include "wifi_slot.h"

#include <Arduino.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "wifi_proto_abi.h"
#include "wifi_radio.h"         // the WiFi seam
#include "wifi_station.h"       // wifi_station_ops
#include "proto_pool.h"
#include "../meshpunk_sync.h"   // SLog
#include "../notify.h"

// ── The WiFi protocol slot ──────────────────────────────────────────────────
// The slot's description and the host API its module protocols are handed.
// The slot engine (proto_slot.cpp) selects, loads, runs and switches the
// protocol; the WiFi driver is driven only through wifi_radio.cpp.

static ProtoSlot* s_slot = nullptr;

// ── Host functions of this slot ─────────────────────────────────────────────
static void wh_log(const char* fmt, ...) {
    char buf[192];
    va_list ap; va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    SLog.printf("[WIFIPROTO] %s\n", buf);
}

static const char* wh_data_dir(void) {
    return proto_slot_data_dir(s_slot);
}

static void wh_lua_bind(void* L, const char* name, ProtoLuaFn fn) {
    proto_slot_lua_bind(s_slot, L, name, fn);
}

// ── Radio and scan (wifi_proto_abi.h has the contract) ──────────────────────
// The WiFi driver is driven on the loop task only (wifi_radio.h). Each of the
// five calls below checks its task first; on another task it logs one line
// and returns its failure value.
static bool wh_on_loop_task(const char* call) {
    if (wifi_radio_on_loop_task()) return true;
    wh_log("%s: refused on task '%s' (WiFi calls run on the loop task)", call, pcTaskGetName(nullptr));
    return false;
}

static bool wh_up(void) {
    if (!wh_on_loop_task("up")) return false;
    if (wifi_radio_up()) return true;
    wh_log("up: the radio did not come on");
    return false;
}

// A scan in flight is ended before the radio goes off. On the T-Display P4
// with Bluetooth off, WiFi.mode(WIFI_OFF) shuts down the link to the radio
// chip, and when a scan's done event arrives during that shutdown the loop
// task never returns from it (seen on the hardware: no line after "ESP-Hosted
// deinit", the device stays without WiFi until a reset). A scan that does
// not end within WH_SCAN_END_MS leaves the radio on.
#define WH_SCAN_END_MS 2000

// Then the radio goes off: a WiFi.mode(WIFI_OFF) that returned true removed
// Arduino's WiFi event handler, the one that copies a scan's records, under
// the lock Arduino's event task holds while it runs the handlers
// (Network.removeEvent), so no copy is in progress when Arduino's scan state
// is cleared after it, and none follows. A radio that did not go off keeps
// that handler, and its scan state is left as it is.
static void wh_down(void) {
    if (!wh_on_loop_task("down")) return;
    if (!wifi_radio_scan_end(WH_SCAN_END_MS)) {
        wh_log("down: the running scan did not end; the radio stays on");
        return;
    }
    if (!wifi_radio_down()) {
        wh_log("down: the radio did not go off");
        return;
    }
    wifi_radio_scan_delete();
}

static bool wh_scan_start(bool active, uint16_t dwell_ms, uint8_t channel) {
    if (!wh_on_loop_task("scan_start")) return false;
    if (dwell_ms == 0 || dwell_ms > 1500) {
        wh_log("scan_start: refused, dwell %u ms (1 to 1500)", (unsigned)dwell_ms);
        return false;
    }
    if (channel > 14) {
        wh_log("scan_start: refused, channel %u (0 = every channel, 1 to 14)", (unsigned)channel);
        return false;
    }
    if (wifi_radio_mode() == WIFI_MODE_NULL) {
        wh_log("scan_start: refused, the radio is off");
        return false;
    }
    // scanNetworks() starts nothing while a scan runs and still returns
    // WIFI_SCAN_RUNNING; refused here, so true means this call's scan started.
    if (wifi_radio_scan_count() == WIFI_SCAN_RUNNING) {
        wh_log("scan_start: refused, a scan is running");
        return false;
    }
    if (wifi_radio_scan_start_ex(active, dwell_ms, channel, true)) return true;
    wh_log("scan_start: the driver did not start the scan");
    return false;
}

static int wh_scan_done(void) {
    if (!wh_on_loop_task("scan_done")) return -2;
    const int16_t n = wifi_radio_scan_count();
    if (n == WIFI_SCAN_RUNNING) return -1;
    return n >= 0 ? n : -2;
}

// One record of Arduino's copy in the ABI's form; the phy byte packs four of
// the record's phy_ flags.
static void wh_copy_record(WifiApRecord* o, const wifi_ap_record_t* r) {
    memcpy(o->bssid, r->bssid, sizeof(o->bssid));
    strncpy(o->ssid, (const char*)r->ssid, sizeof(o->ssid) - 1);
    o->ssid[sizeof(o->ssid) - 1] = '\0';
    o->primary  = r->primary;
    o->second   = (uint8_t)r->second;
    o->rssi     = r->rssi;
    o->authmode = (uint8_t)r->authmode;
    o->phy      = (uint8_t)((r->phy_11b ? 0x01 : 0) | (r->phy_11g ? 0x02 : 0) |
                            (r->phy_11n ? 0x04 : 0) | (r->phy_11ax ? 0x08 : 0));
}

static int wh_scan_read(WifiApRecord* out, int max) {
    if (!wh_on_loop_task("scan_read")) return -1;
    if (!out && max > 0) {
        wh_log("scan_read: refused, no buffer for %d records", max);
        return -1;
    }
    const int16_t n = wifi_radio_scan_count();
    if (n < 0) return -1;   // a scan runs, or there is no finished one
    int copied = 0;
    for (int i = 0; i < n && copied < max; i++) {
        const wifi_ap_record_t* r = wifi_radio_scan_record(i);
        if (!r) break;
        wh_copy_record(&out[copied++], r);
    }
    wifi_radio_scan_delete();
    return copied;
}

// Not const: the engine writes host.abi before each init().
static WifiHostApi s_host_api = {
    {
        0,                      // abi: the engine writes the module's abi here
        wh_log,
        proto_host_clock_now,
        proto_host_millis32,
        proto_host_delay_us,
        proto_pool_alloc,
        proto_pool_free,
        notify_post,
        wh_data_dir,
        wh_lua_bind,
    },
    wh_up,
    wh_down,
    wh_scan_start,
    wh_scan_done,
    wh_scan_read,
};

// The built-in protocols: station. The row has no built-in "none": "none"
// leaves the slot empty.
static const ProtoOps* const s_builtins[] = { &wifi_station_ops, nullptr };

static const ProtoSlotDesc s_desc = {
    "wifi",                     // slot
    "WIFIPROTO",                // tag
    "WiFi",                     // label
    "WiFi off",                 // off_text
    // resume_fail_text
    "WiFi did not come back after the game: select it again in Settings > Wifi.",
    "wifi_protocol",            // pref_key
    "/meshpunk/wifi_protos",    // dir
    ".wifiproto",               // elf_suffix
    "wifiproto_ops",            // export_sym
    1,                          // abi_min
    WIFI_PROTO_ABI_VERSION,     // abi_max
    &s_host_api,                // host_api
    s_builtins,                 // builtins
    "station",                  // default_id
    true,                       // standby_stops
    nullptr,                    // present
    nullptr,                    // selected
    false,                      // runs_unstarted
    true,                       // unlocked_startstop
    nullptr,                    // stopped
    false,                      // own_block
    nullptr,                    // before_start
    nullptr,                    // after_start
    false,                      // lua_down
};

ProtoSlot* wifi_slot_register(void) {
    s_slot = proto_slot_register(&s_desc);
    return s_slot;
}

ProtoSlot* wifi_slot(void) { return s_slot; }
