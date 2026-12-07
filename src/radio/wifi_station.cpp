#include "wifi_station.h"

#include <Arduino.h>
#include <FS.h>
#include <LittleFS.h>
#include <stdio.h>
#include <string.h>
#include <soc/soc_caps.h>           // SOC_BT_SUPPORTED

#include "wifi_radio.h"
#include "wifi_slot.h"              // wifi_slot
#include "wifi_proto_abi.h"         // WIFI_PROTO_ABI_VERSION
#include "proto_slot.h"             // proto_slot_resuming
#include "ble_transport.h"          // ble_transport_stack_running
#include "../meshpunk_sync.h"       // SLog, sd_spi_take
#include "../usb_manager.h"         // UsbFlashGuard
#include "../storage/sd_dev.h"      // sd_dev_fs
#include "../ethernet.h"            // ethernet_connected, ethernet_ip

extern "C" {
#include <lua.h>
#include <lauxlib.h>
}

// ── Saved networks ──────────────────────────────────────────────────────────
// WIFI_CREDS_FILE holds alternating ssid/pass lines, so a single-network
// file (2 lines) reads as one entry.
#define WIFI_MAX_NETS 8
static String wifi_saved_ssid[WIFI_MAX_NETS];
static String wifi_saved_pass[WIFI_MAX_NETS];
static int    wifi_saved_count = 0;

static void write_wifi_creds(fs::FS& fs, const char* path) {
    File f = fs.open(path, "w", true);
    if (!f) { SLog.printf("[WIFI_CREDS] cannot write %s\n", path); return; }
    for (int i = 0; i < wifi_saved_count; i++) {
        f.println(wifi_saved_ssid[i].c_str());
        f.println(wifi_saved_pass[i].c_str());
    }
    f.close();
}

static void wifi_creds_save() {
    write_wifi_creds(LittleFS, WIFI_CREDS_FILE);
    if (sd_mounted && use_sd_pref) {
        sd_spi_take();
        write_wifi_creds(sd_dev_fs(), WIFI_CREDS_SD_FILE);
        sd_spi_release();
        SLog.println("[WIFI_CREDS] Saved to SD");
    }
}

static void wifi_creds_load() {
    File f = LittleFS.open(WIFI_CREDS_FILE, "r");
    if (!f) return;
    wifi_saved_count = 0;
    while (f.available() && wifi_saved_count < WIFI_MAX_NETS) {
        String ssid = f.readStringUntil('\n'); ssid.trim();
        String pass = f.readStringUntil('\n'); pass.trim();
        if (ssid.length() == 0) continue;   // blank line / trailing newline
        wifi_saved_ssid[wifi_saved_count] = ssid;
        wifi_saved_pass[wifi_saved_count] = pass;
        wifi_saved_count++;
    }
    f.close();
    if (wifi_saved_count > 0) {
        SLog.printf("[WIFI_CREDS] loaded %d saved network(s)\n", wifi_saved_count);
    }
}

static void wifi_creds_clear() {
    for (int i = 0; i < wifi_saved_count; i++) {
        wifi_saved_ssid[i] = "";
        wifi_saved_pass[i] = "";
    }
    wifi_saved_count = 0;
    LittleFS.remove(WIFI_CREDS_FILE);
    if (sd_mounted && use_sd_pref) {
        sd_spi_take();
        sd_dev_fs().remove(WIFI_CREDS_SD_FILE);
        sd_spi_release();
    }
}

static int wifi_creds_find(const char *ssid) {
    for (int i = 0; i < wifi_saved_count; i++) {
        if (wifi_saved_ssid[i].equals(ssid)) return i;
    }
    return -1;
}

// Add or update a saved network. At capacity the oldest entry is evicted.
static void wifi_creds_upsert(const char *ssid, const char *pass) {
    int idx = wifi_creds_find(ssid);
    if (idx < 0) {
        if (wifi_saved_count >= WIFI_MAX_NETS) {
            SLog.printf("[WIFI_CREDS] full — dropping oldest (%s)\n", wifi_saved_ssid[0].c_str());
            for (int i = 1; i < wifi_saved_count; i++) {
                wifi_saved_ssid[i - 1] = wifi_saved_ssid[i];
                wifi_saved_pass[i - 1] = wifi_saved_pass[i];
            }
            wifi_saved_count--;
        }
        idx = wifi_saved_count++;
        wifi_saved_ssid[idx] = ssid;
    }
    wifi_saved_pass[idx] = pass;
    wifi_creds_save();
}

static bool wifi_creds_forget(const char *ssid) {
    int idx = wifi_creds_find(ssid);
    if (idx < 0) return false;
    for (int i = idx + 1; i < wifi_saved_count; i++) {
        wifi_saved_ssid[i - 1] = wifi_saved_ssid[i];
        wifi_saved_pass[i - 1] = wifi_saved_pass[i];
    }
    wifi_saved_count--;
    wifi_saved_ssid[wifi_saved_count] = "";
    wifi_saved_pass[wifi_saved_count] = "";
    wifi_creds_save();
    return true;
}

// ── The station runs ────────────────────────────────────────────────────────
// True from the first line of station_start() until station_stop(): the wifi
// slot runs station. The engine marks the slot running only after start()
// returned, so the round that start() begins reads this flag, not
// proto_slot_running().
static bool s_on = false;
// Whether the radio was on (not parked) when station_stop() turned it off.
static bool s_radio_was_on = false;

static bool station_runs() { return s_on; }

// Whether a connect round scans a second time after a first pass that left a
// saved network unheard: on a chip with its own Bluetooth controller
// (SOC_BT_SUPPORTED: the S3 boards) while the Bluetooth stack runs. Never on
// the T-Display P4, where SOC_BT_SUPPORTED is 0.
static bool second_pass_applies() {
#if SOC_BT_SUPPORTED
    return ble_transport_stack_running();
#else
    return false;
#endif
}

// ── WiFi auto-connect: bounded rounds ───────────────────────────────────────
// Arduino's own auto-reconnect retries an unreachable network without end:
// nonstop scan+auth attempts that drain the battery, and while the STA is
// mid-connect esp_wifi_scan_start() fails, so a scan finds nothing. So:
// auto-reconnect is OFF (wifi_radio_boot() calls WiFi.setAutoReconnect(false))
// and all connect policy lives here as bounded rounds: one async scan (and a
// second one in the case wifi_auto_on_scan_done describes), then a begin()
// per known network heard, strongest first, and one more for a network whose
// join the driver reports as failed. If nothing connects the radio is
// parked (WIFI_OFF) until the next trigger: the station's start (boot, the
// slot switched to station, a come-back with the radio on), a scan or join
// in Settings > Wifi, or an app calling _wifi_auto_connect (the downloader
// does before fetching). After an unexpected AP loss one grace round runs
// ~10s later; if that fails the radio parks rather than retrying forever.
//
// Everything here runs on the loop task (Core 0): the station's start(),
// stop() and lua_tick and the _wifi_* bindings, so no locking is needed. The
// seam's event hook runs on Arduino's event task and writes only the counters
// wifi_radio_scan_events() and wifi_radio_join_fails() read.
enum WifiAutoState : uint8_t { WA_IDLE, WA_SCANNING, WA_CONNECTING };
static WifiAutoState wa_state = WA_IDLE;
static uint32_t wa_deadline = 0;         // current phase timeout (millis)
static int      wa_cand[WIFI_MAX_NETS];  // saved-cred indices, strongest first
static uint8_t  wa_cand_chan[WIFI_MAX_NETS];  // the channel the scan heard each candidate on
static int32_t  wa_cand_rssi[WIFI_MAX_NETS];  // its RSSI in that scan
static int      wa_cand_count = 0;
static int      wa_cand_next = 0;
static bool     wa_second_pass = false;   // the round's second scan pass is the one in progress
static uint8_t  wa_scan_retries = 0;
static bool     wa_user_scan = false;     // Settings > Wifi is waiting on this scan
static bool     wa_was_connected = false; // successful connect since last failure
static uint32_t wa_reconnect_at = 0;      // pending grace round after AP loss
// Join outcome from the driver events. Arduino's WiFi.begin() leaves the
// station status of the previous attempt in place (only driver events change
// it), so a round's join is judged by the events after its own begin(): the
// seam's event hook counts each STA_DISCONNECTED for the network
// wifi_radio_join_watch() named, with any reason except ASSOC_LEAVE (our own
// disconnect), and wifi_radio_join_fails() returns that count.
static uint32_t wa_join_fails_at_begin = 0;   // wifi_radio_join_fails() at the round's latest begin()
static uint8_t  wa_join_attempt = 0;           // 1 or 2: which join of that network is in progress
static bool     wa_join_again = false;         // the second join of it begins at the next tick
// Scan outcome from the driver events. Scans are started in
// wifi_scan_begin(). Arduino's WiFi class copies the driver's records at the
// scan-done event (_scanDone(), WiFiScan.cpp), at a failed scan's event as
// at a finished one; Arduino core 3 does so only for a scan its own
// scanNetworks() started. wifi_radio_scan_count(), wifi_radio_scan_ssid(i),
// wifi_radio_scan_rssi(i), wifi_radio_scan_channel(i),
// wifi_radio_scan_auth(i) and wifi_radio_scan_delete() read and free that
// copy. A scan is followed by its own done event: the seam's event hook
// stores the event count (upper 24 bits) and the latest event's status
// (lower 8 bits: 0 = done, 1 = failed) with one write, and
// wifi_radio_scan_events() returns that word. wa_scan_mark is that count as
// it was before the scan was started; wa_scan_started says the start was
// accepted.
static uint32_t wa_scan_mark = 0;
static bool     wa_scan_started = false;

enum WifiScanState : uint8_t {
    WS_NONE,      // nothing to wait for: no scan started, or the start was refused
    WS_RUNNING,   // started, its done event has not arrived
    WS_DONE,      // the driver finished it; wifi_radio_scan_count() is its network count
    WS_FAILED     // the driver ended it with status 1
};
static WifiScanState wifi_scan_state() {
    if (!wa_scan_started) return WS_NONE;
    uint32_t ev = wifi_radio_scan_events();
    if ((ev >> 8) == wa_scan_mark) return WS_RUNNING;
    return (ev & 0xFF) == 0 ? WS_DONE : WS_FAILED;
}

// How long a scan listens on each channel, in ms: wifi_radio_scan_start()
// gives it to the driver as the active scan's minimum and maximum time per
// channel.
static const uint32_t WIFI_SCAN_LISTEN_MS = 300;

// Start an async scan; the radio must already be in station mode. Every
// call arms a fresh 12 s deadline for the WA_SCANNING phase. While a scan
// started here still waits for its done event no second one is started, and
// that scan's done event is the one waited for.
// The scan is started with wifi_radio_scan_start() (WiFi.scanNetworks(),
// with the active min and max WIFI_SCAN_LISTEN_MS); Arduino core 3 copies
// the records only of a scan its own scanNetworks() started.
// Returns true when a scan is running.
static bool wifi_scan_begin() {
    if (wifi_scan_state() != WS_RUNNING) {
        wa_scan_mark = wifi_radio_scan_events() >> 8;   // taken before the start: the next done event is this scan's
        wa_scan_started = wifi_radio_scan_start(WIFI_SCAN_LISTEN_MS);
    }
    wa_deadline = millis() + 12000;
    return wa_scan_started;
}

// The network count of the scan wifi_scan_state() reports as WS_DONE:
// Arduino's copy of the driver's records, made at that done event. A
// negative value means Arduino holds no finished scan (its done flag is
// clear); the next done event is then the one followed.
static int wifi_scan_take() {
    int n = wifi_radio_scan_count();
    if (n < 0) wa_scan_mark = wifi_radio_scan_events() >> 8;
    return n;
}

static void wifi_radio_park(const char *why) {
    UsbFlashGuard _g;
    wifi_radio_disconnect(true);   // true = radio off too
    SLog.printf("[WIFI] radio parked: %s\n", why);
}

// Start a connect round (scan phase). Returns false when there is nothing to
// do (the station does not run / no saved networks); true when connected or
// a round is going.
static bool wifi_auto_kick() {
    if (!station_runs() || wifi_saved_count == 0) return false;
    if (wifi_radio_status() == WL_CONNECTED) return true;
    if (wa_state != WA_IDLE) return true;   // round already in the works
    SLog.println("[WIFI] connect round: scanning for known networks");
    {
        UsbFlashGuard _g;              // mode/begin can write PHY cal to NVS
        wifi_radio_up();               // radio may be parked
        wifi_radio_disconnect(false);  // abort any in-flight begin() so the scan can start
        wifi_scan_begin();             // async; tick retries if it couldn't start yet
    }
    wa_state = WA_SCANNING;
    wa_scan_retries = 0;
    wa_second_pass = false;
    return true;
}

// End a connect round that did not connect. A station that is connected at
// this point keeps its connection and the radio stays on; otherwise the
// radio is parked.
static void wifi_auto_fail_round(const char *why) {
    wa_state = WA_IDLE;
    if (wifi_radio_status() == WL_CONNECTED) return;
    wa_was_connected = false;
    wa_reconnect_at = 0;
    wifi_radio_park(why);
}

// Begin a join of saved network idx as one step of a connect round. attempt
// is 1 for a candidate's first join and 2 for the one more it gets when the
// driver reports the first as failed. channel is the one the round's scan
// heard it on; it goes into the station config, and the driver's join
// search starts its channel list there.
static void wifi_round_begin(int idx, uint8_t channel, uint8_t attempt) {
    wa_join_attempt = attempt;
    wa_join_again = false;
    wifi_radio_join_watch(wifi_saved_ssid[idx].c_str());
    wa_join_fails_at_begin = wifi_radio_join_fails();
    { UsbFlashGuard _g; wifi_radio_begin(wifi_saved_ssid[idx].c_str(), wifi_saved_pass[idx].c_str(), channel); }
    wa_deadline = millis() + 10000;
}

// The round's scanning is over: join its strongest candidate, or end the
// round when no saved network was heard.
static void wifi_round_join_first() {
    wa_second_pass = false;
    if (wa_cand_count == 0) {
        wifi_auto_fail_round("the scan heard no saved network");
        return;
    }
    int pos = wa_cand_next++;
    int idx = wa_cand[pos];
    SLog.printf("[WIFI] connecting to %s (channel %d; %d known network(s) in range)\n",
                wifi_saved_ssid[idx].c_str(), (int)wa_cand_chan[pos], wa_cand_count);
    wifi_round_begin(idx, wa_cand_chan[pos], 1);
    wa_state = WA_CONNECTING;
}

// A scan of the connect round finished with n results in Arduino's copy.
// The saved networks among them go into the candidate list, strongest
// first; one the round's first pass listed keeps that entry. Arduino's copy
// is freed here (a caller that needs the results reads them first). Where
// second_pass_applies() and a saved network is still unheard after the
// first pass, the round scans a second time. Otherwise, and after the
// second pass, the strongest candidate is joined.
static void wifi_auto_on_scan_done(int n) {
    if (!wa_second_pass) wa_cand_count = 0;
    wa_cand_next = 0;
    for (int i = 0; i < n; i++) {
        int idx = wifi_creds_find(wifi_radio_scan_ssid(i).c_str());
        if (idx < 0) continue;
        bool listed = false;
        for (int k = 0; k < wa_cand_count; k++) listed = listed || (wa_cand[k] == idx);
        if (listed) continue;
        int32_t r = wifi_radio_scan_rssi(i);
        int pos = wa_cand_count++;
        while (pos > 0 && wa_cand_rssi[pos - 1] < r) {   // insertion sort, RSSI desc
            wa_cand[pos] = wa_cand[pos - 1];
            wa_cand_chan[pos] = wa_cand_chan[pos - 1];
            wa_cand_rssi[pos] = wa_cand_rssi[pos - 1];
            pos--;
        }
        wa_cand[pos] = idx;
        wa_cand_chan[pos] = (uint8_t)wifi_radio_scan_channel(i);
        wa_cand_rssi[pos] = r;
    }
    wifi_radio_scan_delete();
    if (wifi_radio_status() == WL_CONNECTED) {   // user scan while connected — done
        wa_state = WA_IDLE;
        wa_second_pass = false;
        return;
    }
    if (!wa_second_pass && second_pass_applies() && wa_cand_count < wifi_saved_count) {
        wa_second_pass = true;
        wifi_scan_begin();
        return;
    }
    wifi_round_join_first();
}

static void wifi_auto_tick() {
    static uint32_t next_ms = 0;
    uint32_t now = millis();
    if ((int32_t)(now - next_ms) < 0) return;
    next_ms = now + 250;
    if (!station_runs()) return;

    switch (wa_state) {
    case WA_IDLE: {
        if (wifi_radio_status() == WL_CONNECTED) {
            wa_was_connected = true;
            wa_reconnect_at = 0;
        } else if (wa_was_connected && wifi_saved_count > 0) {
            // AP dropped on us: one grace round after a short settle, then park.
            if (wa_reconnect_at == 0) {
                wa_reconnect_at = now + 10000;
                SLog.println("[WIFI] connection lost — grace round in 10s");
            } else if ((int32_t)(now - wa_reconnect_at) >= 0) {
                wa_reconnect_at = 0;
                wa_was_connected = false;   // the grace round is one-shot
                wifi_auto_kick();
            }
        }
        break;
    }
    case WA_SCANNING: {
        WifiScanState ss = wifi_scan_state();
        bool expired = (int32_t)(now - wa_deadline) >= 0;
        if (ss == WS_DONE) {
            // A user scan's results are consumed by lua_wifi_scan_results (which
            // feeds them back here); only take over if the app never collects.
            if (!wa_user_scan || expired) {
                int n = wifi_scan_take();
                if (n >= 0) {
                    wa_user_scan = false;
                    wa_scan_started = false;
                    wifi_auto_on_scan_done(n);
                }
            }
        } else if (ss == WS_NONE || ss == WS_FAILED) {
            // WS_NONE: the driver refused the start (STA still tearing down a
            // connect attempt). WS_FAILED: the driver ended the scan with status 1;
            // the records Arduino took over from it are deleted. Both are retried.
            if (ss == WS_FAILED) wifi_radio_scan_delete();
            if (wa_scan_retries++ < 8) {
                wifi_scan_begin();
            } else {
                wa_user_scan = false;
                wa_scan_started = false;
                if (wa_second_pass) {   // the round goes on with what its first pass heard
                    wifi_round_join_first();
                } else {
                    wifi_auto_fail_round("no scan completed in 9 starts");
                }
            }
        } else if (expired) {   // WS_RUNNING for 12 s: no done event from the driver
            wifi_radio_scan_stop();
            wifi_radio_scan_delete();
            wa_user_scan = false;
            wa_scan_started = false;
            if (wa_second_pass) {   // the round goes on with what its first pass heard
                wifi_round_join_first();
            } else {
                wifi_auto_fail_round("the scan did not finish within 12 s");
            }
        }
        break;
    }
    case WA_CONNECTING: {
        if (wa_join_again) {   // the second join of the candidate, a tick after its disconnect()
            int pos = wa_cand_next - 1;
            wifi_round_begin(wa_cand[pos], wa_cand_chan[pos], 2);
            break;
        }
        wl_status_t st = wifi_radio_status();
        bool failed = wifi_radio_join_fails() != wa_join_fails_at_begin;   // a failure event since this begin()
        if (st == WL_CONNECTED) {
            wa_state = WA_IDLE;
            wa_was_connected = true;
            wa_reconnect_at = 0;
            SLog.printf("[WIFI] connected to %s (%s)\n",
                        wifi_radio_ssid().c_str(), wifi_radio_ip().toString().c_str());
        } else if (failed || (int32_t)(now - wa_deadline) >= 0) {
            if (failed && wa_join_attempt == 1) {
                // A join the driver reports as failed gets one more of the same
                // network. Arduino's event handler restarts the first failed join of
                // a boot itself (first_connect in its STA.cpp); disconnect() ends
                // that attempt. The second join begins
                // at the next tick, 250 ms later, after the driver's event for the
                // ended one.
                wifi_radio_disconnect(false);
                wa_join_again = true;
            } else if (wa_cand_next < wa_cand_count) {
                int pos = wa_cand_next++;
                int idx = wa_cand[pos];
                SLog.printf("[WIFI] trying next candidate: %s (channel %d)\n",
                            wifi_saved_ssid[idx].c_str(), (int)wa_cand_chan[pos]);
                wifi_round_begin(idx, wa_cand_chan[pos], 1);
            } else {
                char why[48];
                snprintf(why, sizeof(why), "no known network connected (%d tried)", wa_cand_count);
                wifi_auto_fail_round(why);
            }
        }
        break;
    }
    }
}

// ── The protocol: start, stop, tick ─────────────────────────────────────────

// The radio on in station mode and a connect round. On a come-back after a
// standby or a launch pause, a radio that was off at the stop (parked: no
// known network was in range) stays off and no round starts; the station
// runs all the same. The line about no saved network is logged at a start
// that is not a come-back.
static bool station_start(void) {
    s_on = true;
    const bool comeback = proto_slot_resuming(wifi_slot());
    if (comeback && !s_radio_was_on) return true;
    wifi_radio_up();
    if (!wifi_auto_kick() && !comeback) {
        SLog.println("WiFi initialized in station mode (no saved network)");
    }
    return true;
}

// The round machine back in its idle state: a scan or a join in progress is
// dropped with its bookkeeping, and Arduino's scan records and scanning flag
// are cleared (WiFi.scanDelete() clears both), so the next round starts a
// scan of its own. Then a disconnect when the radio is on, and the radio
// off; a radio that did not go off (wifi_radio_down() false) gets a console
// line. Whether the radio was on is recorded first, for station_start() on
// a come-back.
static void station_stop(void) {
    s_radio_was_on = (wifi_radio_mode() != WIFI_MODE_NULL);
    s_on = false;
    {
        // WiFi mode/connect can write PHY calibration to NVS (internal flash):
        // any USB audio stream is paused around it so the cache stall cannot
        // crash it.
        UsbFlashGuard _g;
        wa_state = WA_IDLE;
        wa_was_connected = false;
        wa_reconnect_at = 0;
        wa_scan_started = false;
        wa_user_scan = false;
        wa_second_pass = false;
        wa_join_again = false;
        wifi_radio_scan_delete();
        if (s_radio_was_on) wifi_radio_disconnect(false);
        if (!wifi_radio_down()) SLog.println("[WIFI] station stop: the radio did not go off");
    }
}

// The auto-connect tick (4 Hz, limited inside wifi_auto_tick()).
static void station_lua_tick(void* L) {
    (void)L;
    wifi_auto_tick();
}

const ProtoOps wifi_station_ops = {
    WIFI_PROTO_ABI_VERSION,     // abi
    "station",                  // id
    "Station",                  // name
    nullptr,                    // needs
    nullptr,                    // init
    station_start,              // start
    nullptr,                    // loop
    station_stop,               // stop
    nullptr,                    // flush
    nullptr,                    // lua_open
    nullptr,                    // lua_close
    station_lua_tick,           // lua_tick
};

void wifi_station_boot(void) {
    wifi_creds_load();
    wifi_radio_boot();
}

// ── Lua bindings ────────────────────────────────────────────────────────────
// Status bindings answer whatever the wifi slot holds. Control bindings
// (_wifi_connect, _wifi_connect_saved, _wifi_scan_start, _wifi_auto_connect,
// _wifi_disconnect) act only while the slot runs station and otherwise
// return their failure value.

// _wifi_connect(ssid, pass): a manual join.
static int lua_wifi_connect(lua_State *L) {
    const char *network = luaL_checkstring(L, 1);
    const char *pass = luaL_checkstring(L, 2);
    if (!station_runs()) return 0;

    wa_state = WA_IDLE;   // manual join overrides any auto round
    wa_reconnect_at = 0;
    {
        UsbFlashGuard _g;   // WiFi init can write PHY cal to NVS
        wifi_radio_up();    // radio may be parked
        wifi_radio_begin(network, pass, 0);
    }

    return 0;
}

// _wifi_status() -> status, ip, ssid
static int lua_wifi_status(lua_State *L) {
    wl_status_t status = wifi_radio_status();
    const char *status_str = "unknown";

    if (ethernet_connected()) {
        // The wired port has an address and carries the default route: it is
        // what the apps' "connected" means. "Ethernet" sits in the SSID slot.
        lua_pushstring(L, "connected");
        lua_pushstring(L, ethernet_ip().toString().c_str());
        lua_pushstring(L, "Ethernet");
        return 3;
    }

    if (wifi_radio_mode() == WIFI_MODE_NULL) {
        // Radio parked (no known network reachable) or off — not an error state.
        lua_pushstring(L, "off");
        lua_pushstring(L, "");
        lua_pushstring(L, "");
        return 3;
    }
    if (status != WL_CONNECTED && wa_state == WA_CONNECTING) {
        // A connect round is joining a known network — report it as one state so
        // the UI doesn't flicker through disconnected/failed between candidates.
        lua_pushstring(L, "connecting");
        lua_pushstring(L, "");
        lua_pushstring(L, "");
        return 3;
    }

    switch (status) {
    case WL_CONNECTED:
        status_str = "connected";
        break;
    case WL_IDLE_STATUS:
        status_str = "idle";
        break;
    case WL_DISCONNECTED:
        status_str = "disconnected";
        break;
    case WL_CONNECT_FAILED:
        status_str = "failed";
        break;
    case WL_CONNECTION_LOST:
        status_str = "lost";
        break;
    case WL_NO_SSID_AVAIL:
        status_str = "no_ssid";
        break;
    default:
        status_str = "unknown";
        break;
    }

    lua_pushstring(L, status_str);
    if (status == WL_CONNECTED) {
        lua_pushstring(L, wifi_radio_ip().toString().c_str());
        lua_pushstring(L, wifi_radio_ssid().c_str());
    } else {
        lua_pushstring(L, "");
        lua_pushstring(L, "");
    }

    return 3; // Return status, IP, and SSID
}

// _wifi_disconnect()
static int lua_wifi_disconnect(lua_State *L) {
    (void)L;
    if (!station_runs()) return 0;
    wa_state = WA_IDLE;
    wa_was_connected = false;   // intentional disconnect — no grace round
    wa_reconnect_at = 0;
    wifi_radio_disconnect(false);
    return 0;
}

// _wifi_scan_start() -> bool
static int lua_wifi_scan_start(lua_State *L) {
    if (!station_runs()) {
        lua_pushboolean(L, 0);
        return 1;
    }
    {
        UsbFlashGuard _g;
        wifi_radio_up();   // radio may be parked
        // esp_wifi_scan_start() fails while the STA is mid-connect, so a scan
        // finds nothing while a saved network is (re)connecting. The attempt
        // is aborted first; the connect round restarts from these results.
        if (wifi_radio_status() != WL_CONNECTED) wifi_radio_disconnect(false);   // no-op when idle
        wifi_scan_begin();   // a scan still running is kept and waited for
    }
    // Fold the user scan into the state machine: it retries starts that failed
    // (disconnect needs a beat to land) and auto-joins known networks after.
    wa_state = WA_SCANNING;
    wa_scan_retries = 0;
    wa_second_pass = false;
    wa_user_scan = true;
    lua_pushboolean(L, 1);
    return 1;
}

// _wifi_scan_results() -> nil while scanning, else { {ssid, rssi, secure}, ... }
static int lua_wifi_scan_results(lua_State *L) {
    WifiScanState ss = wifi_scan_state();
    if (ss == WS_RUNNING) {
        lua_pushnil(L);
        return 1;
    }
    if (ss != WS_DONE && wa_state == WA_SCANNING) {
        // No finished scan yet and wifi_auto_tick is retrying (a refused start,
        // or a scan the driver ended as failed) — report "still scanning", not
        // an empty result. Once the retries are used up the machine leaves
        // WA_SCANNING and this returns the empty table below.
        lua_pushnil(L);
        return 1;
    }
    int n = -1;
    if (ss == WS_DONE) {
        n = wifi_scan_take();
        if (n < 0) {   // Arduino holds no finished scan: still scanning
            lua_pushnil(L);
            return 1;
        }
    } else if (ss == WS_FAILED) {
        wifi_radio_scan_delete();   // the records Arduino took over from the failed scan
        wa_scan_started = false;
    }
    lua_newtable(L);
    if (n > 0) {
        for (int i = 0; i < n && i < 16; i++) {
            lua_newtable(L);
            lua_pushstring(L, wifi_radio_scan_ssid(i).c_str());
            lua_setfield(L, -2, "ssid");
            lua_pushinteger(L, wifi_radio_scan_rssi(i));
            lua_setfield(L, -2, "rssi");
            lua_pushboolean(L, wifi_radio_scan_auth(i) != WIFI_AUTH_OPEN);
            lua_setfield(L, -2, "secure");
            lua_rawseti(L, -2, i + 1);
        }
    }
    if (n >= 0) {
        wa_scan_started = false;
        if (wa_state == WA_SCANNING) wifi_auto_on_scan_done(n);   // frees Arduino's copy
        else wifi_radio_scan_delete();
    }
    wa_user_scan = false;
    return 1;
}

// Returns the saved-network list: { {ssid=..., has_password=...}, ... }
static int lua_wifi_get_saved_creds(lua_State *L) {
    lua_newtable(L);
    for (int i = 0; i < wifi_saved_count; i++) {
        lua_newtable(L);
        lua_pushstring(L, wifi_saved_ssid[i].c_str());
        lua_setfield(L, -2, "ssid");
        lua_pushboolean(L, wifi_saved_pass[i].length() > 0);
        lua_setfield(L, -2, "has_password");
        lua_rawseti(L, -2, i + 1);
    }
    return 1;
}

// _wifi_save_creds(ssid [, pass])
static int lua_wifi_save_creds(lua_State *L) {
    const char *ssid = luaL_checkstring(L, 1);
    const char *pass = luaL_optstring(L, 2, "");
    wifi_creds_upsert(ssid, pass);
    return 0;
}

// _wifi_clear_creds()
static int lua_wifi_clear_creds(lua_State *L) {
    (void)L;
    wifi_creds_clear();
    return 0;
}

// _wifi_forget_cred(ssid) -> bool. While the station runs it also drops the
// link when the radio is on that network.
static int lua_wifi_forget_cred(lua_State *L) {
    const char *ssid = luaL_checkstring(L, 1);
    bool removed = wifi_creds_forget(ssid);
    if (removed && station_runs() && wifi_radio_status() == WL_CONNECTED && wifi_radio_ssid().equals(ssid)) {
        wa_state = WA_IDLE;
        wa_was_connected = false;
        wa_reconnect_at = 0;
        wifi_radio_disconnect(false);
    }
    lua_pushboolean(L, removed ? 1 : 0);
    return 1;
}

// _wifi_connect_saved(ssid) -> bool. Join a saved network with its stored
// password (Lua never sees stored passwords, only has_password).
static int lua_wifi_connect_saved(lua_State *L) {
    const char *ssid = luaL_checkstring(L, 1);
    if (!station_runs()) {
        lua_pushboolean(L, 0);
        return 1;
    }
    int idx = wifi_creds_find(ssid);
    if (idx < 0) {
        lua_pushboolean(L, 0);
        return 1;
    }
    wa_state = WA_IDLE;   // manual join overrides any auto round
    wa_reconnect_at = 0;
    {
        UsbFlashGuard _g;
        wifi_radio_up();   // radio may be parked
        wifi_radio_begin(wifi_saved_ssid[idx].c_str(), wifi_saved_pass[idx].c_str(), 0);
    }
    lua_pushboolean(L, 1);
    return 1;
}

// _wifi_auto_connect() -> bool: true when connected or a round started.
static int lua_wifi_auto_connect(lua_State *L) {
    if (wifi_radio_status() == WL_CONNECTED) {
        lua_pushboolean(L, 1);
        return 1;
    }
    // Async: kicks a connect round (wifi_auto_kick() returns false while the
    // station does not run); callers poll _wifi_status() for "connected"
    // (downloader.wifi_wait does).
    lua_pushboolean(L, wifi_auto_kick() ? 1 : 0);
    return 1;
}

void wifi_station_lua_register(struct lua_State* L) {
    lua_register(L, "_wifi_connect", lua_wifi_connect);
    lua_register(L, "_wifi_status", lua_wifi_status);
    lua_register(L, "_wifi_disconnect", lua_wifi_disconnect);
    lua_register(L, "_wifi_scan_start", lua_wifi_scan_start);
    lua_register(L, "_wifi_scan_results", lua_wifi_scan_results);
    lua_register(L, "_wifi_get_saved_creds", lua_wifi_get_saved_creds);
    lua_register(L, "_wifi_save_creds", lua_wifi_save_creds);
    lua_register(L, "_wifi_clear_creds", lua_wifi_clear_creds);
    lua_register(L, "_wifi_forget_cred", lua_wifi_forget_cred);
    lua_register(L, "_wifi_connect_saved", lua_wifi_connect_saved);
    lua_register(L, "_wifi_auto_connect", lua_wifi_auto_connect);
}
