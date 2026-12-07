#pragma once

#include <stdint.h>
#include <WiFi.h>   // wl_status_t, wifi_mode_t, wifi_auth_mode_t, wifi_ap_record_t, IPAddress, String

// ── The WiFi seam ───────────────────────────────────────────────────────────
// The only code that calls the WiFi driver (wifi_radio.cpp: Arduino's WiFi
// class, esp_wifi_* and the driver event hook). Each function is one thin
// call into the driver; the connect policy is the station's
// (wifi_station.h). Functions that turn the radio on or off or begin a join
// hold the USB flash guard (usb_manager.h) around the driver call, since
// those calls can write PHY calibration to NVS (internal flash).
//
// Tasks: every function that changes the radio's state is called on the loop
// task (Core 0, the task that runs Lua). wifi_radio_connected() and
// wifi_radio_ip() are called from any task without a lock (the online tests
// in ethernet.cpp), and wifi_radio_on_loop_task() from any task (the WiFi
// slot's host API checks with it that a module protocol calls on the loop
// task). The event hook runs on Arduino's event task and writes only the
// two counters below.

// ── Boot ──
// Records the calling task as the loop task (setup() runs on the Arduino
// loop task, which then runs loop() and Lua), then WiFi.persistent(false)
// (no NVS copy of the credentials at a begin()), WiFi.setAutoReconnect(false)
// (the station's rounds are the reconnect policy) and WiFi.onEvent(hook) for
// the counters below. Once, from wifi_station_boot() in setup(); a second
// call does nothing.
void wifi_radio_boot(void);
// True when the caller runs on the task wifi_radio_boot() recorded; false on
// any other task and before wifi_radio_boot(). Any task.
bool wifi_radio_on_loop_task(void);

// ── Radio on / off ──
// WiFi.mode(WIFI_STA) under the flash guard: the radio on in station mode
// (a parked radio wakes; on the T-Display P4 this re-initialises the C6's
// WiFi and blocks for about 2.5 s). The first call that returns true also
// calls net_boot_residents() (net_boot.h). Loop task.
bool wifi_radio_up(void);
// WiFi.mode(WIFI_OFF) under the flash guard: the radio off. Returns what
// mode() returned: true once the radio is off (at once when it was off
// already); false when Arduino's stop of the driver failed, and then Arduino
// keeps its WiFi event handler registered (WiFiGenericClass::_eventCallback,
// which copies a scan's records at the scan's done event). Loop task.
bool wifi_radio_down(void);
// WiFi.getMode(): WIFI_MODE_NULL while the radio is off (parked or down).
// Loop task.
wifi_mode_t wifi_radio_mode(void);

// ── Join / leave ──
// WiFi.begin(ssid, pass, channel) under the flash guard. channel 0 lets the
// driver search every channel (Arduino's default); another value is the
// channel the join search starts on. Loop task.
void wifi_radio_begin(const char* ssid, const char* pass, int32_t channel);
// WiFi.disconnect(radio_off). radio_off true also turns the radio off and
// holds the flash guard around the call. Loop task.
bool wifi_radio_disconnect(bool radio_off);

// ── Event counters (fed by the hook wifi_radio_boot() registers) ──
// Scan done events: (event count << 8) | status of the latest event
// (0 = done, 1 = failed), stored with one write by the event task. Any task.
uint32_t wifi_radio_scan_events(void);
// The network whose failed joins are counted: a STA_DISCONNECTED event for
// that SSID with any reason except WIFI_REASON_ASSOC_LEAVE (our own
// disconnect) adds one to wifi_radio_join_fails(). The hook reads the name
// without a lock. Loop task.
void wifi_radio_join_watch(const char* ssid);
// The failed-join count, written only by the event task. Any task.
uint32_t wifi_radio_join_fails(void);

// ── Scan ──
// Every scan goes through Arduino's WiFi class (WiFiScan.cpp). At a scan's
// done event Arduino copies the driver's records whole (wifi_ap_record_t),
// before the hook's counter moves, and only for a scan its own
// scanNetworks() started.
// One scan: esp_wifi_set_scan_parameters() with dwell_ms as the driver's
// default passive time, WiFi.setScanActiveMinTime(dwell_ms), then
// WiFi.scanNetworks(async = true, show_hidden, passive = !active, dwell_ms,
// channel). channel 0 scans every channel. An active scan listens dwell_ms
// per channel as its minimum and maximum, and dwell_ms too on the channels
// the driver's country setting keeps passive (the default passive time: the
// driver's own is 360 ms); a passive scan listens dwell_ms. False, with one
// console line, when the driver refuses the default (a join in progress).
// Arduino drops the records it holds first. True when scanNetworks() returned
// WIFI_SCAN_RUNNING: the driver accepted the start, or a scan Arduino
// started runs already (then nothing is started or dropped and the
// arguments are not used). The caller has the radio on in station mode:
// scanNetworks() calls WiFi.enableSTA(true), which turns a radio that is off
// on. Loop task.
bool wifi_radio_scan_start_ex(bool active, uint32_t dwell_ms, uint8_t channel,
                              bool show_hidden);
// The station's scan: wifi_radio_scan_start_ex(true, listen_ms, 0, false).
bool wifi_radio_scan_start(uint32_t listen_ms);
// WiFi.scanComplete(): the network count of Arduino's copy of the finished
// scan; WIFI_SCAN_RUNNING (-1) while a scan Arduino started runs;
// WIFI_SCAN_FAILED (-2) when Arduino holds no finished scan and none runs,
// also once 60 s passed since the start without a done event (Arduino's
// scan timeout: scanComplete() then clears its scanning flag). Loop task.
int16_t wifi_radio_scan_count(void);
// One record of that copy: WiFi.SSID(i), WiFi.RSSI(i), WiFi.channel(i),
// WiFi.encryptionType(i). Loop task.
String           wifi_radio_scan_ssid(uint8_t i);
int32_t          wifi_radio_scan_rssi(uint8_t i);
int32_t          wifi_radio_scan_channel(uint8_t i);
wifi_auth_mode_t wifi_radio_scan_auth(uint8_t i);
// Record i of that copy, whole (WiFiScanClass::getScanInfoByIndex); NULL
// when i is outside the copy. Valid until wifi_radio_scan_delete() or the
// next scan start. Loop task.
const wifi_ap_record_t* wifi_radio_scan_record(int i);
// WiFi.scanDelete(): frees Arduino's copy of the records and clears its
// scan flags, so the done event of a scan still running is not copied.
// Loop task.
void wifi_radio_scan_delete(void);
// esp_wifi_scan_stop(): ends a scan in progress. Loop task.
void wifi_radio_scan_stop(void);
// Ends a scan Arduino started and waits for its end: esp_wifi_scan_stop(),
// then, for at most bound_ms, until WiFi.scanComplete() no longer says a
// scan runs. Arduino's handler has then taken the scan's done event and
// made its last call into the driver. True when no such scan runs
// afterwards (at once when none ran). Loop task.
bool wifi_radio_scan_end(uint32_t bound_ms);

// ── Status ──
// WiFi.status(): the station's status as Arduino's event handler last set
// it. Loop task.
wl_status_t wifi_radio_status(void);
// WiFi.SSID(): the network the station is on. Loop task.
String wifi_radio_ssid(void);
// WiFi.status() == WL_CONNECTED. Any task, no lock.
bool wifi_radio_connected(void);
// WiFi.localIP(): the station's address. Any task, no lock.
IPAddress wifi_radio_ip(void);

// ── Keep awake ──
// Modem sleep off for a transfer: begin switches the power-save mode to
// WIFI_PS_NONE (esp_wifi_get_ps / esp_wifi_set_ps), end puts the mode read
// at begin back. Calls nest: the outermost begin switches, the matching
// outermost end restores. begin changes nothing while the Bluetooth stack
// runs (ble_transport_stack_running(): with Bluetooth enabled, WIFI_PS_NONE
// makes the S3's WiFi library abort), when the mode cannot be read (WiFi not
// running), or when it is WIFI_PS_NONE already. Every end matches one begin;
// an end without one is logged and changes nothing. Called on the loop task
// (the download) and on a module's task (net_bridge.cpp), which never run at
// the same time.
void wifi_radio_awake_begin(void);
void wifi_radio_awake_end(void);
