#pragma once

// ── Meshpunk WiFi protocol-slot ABI ─────────────────────────────────────────
// The WiFi radio's protocol slot (docs/PROTOCOL_ABI.md). `wifi_protocol=` in
// the settings file picks its protocol: "station" (the built-in that joins
// saved networks) or "none" (WiFi off). The slot is independent of the LoRa
// and BLE slots.
//
// Plain C. The function table and the shared host services are proto_abi.h's;
// this header adds what the WiFi slot's host API carries after them. The
// versioning rule is proto_abi.h's. The slot's row sets unlocked_startstop
// (proto_slot.h): a WiFi protocol's init(), start() and stop() run on the Lua
// task without the mesh lock.
//
// RULE in addition to proto_abi.h's: the firmware drives the WiFi driver on
// one task, the one that runs Lua (the Arduino loop task, Core 0). A protocol
// calls the host API's radio and scan functions from init(), start(),
// stop(), lua_open(), lua_close(), lua_tick() or a function it bound with
// lua_bind, which all run on that task; never from loop() (the mesh task) or
// flush(). Each of those functions checks the task it is called on: on
// another task it does nothing, logs one console line and returns the
// failure value its comment names.

#include "proto_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

// Version 1: the first version.
#define WIFI_PROTO_ABI_VERSION 1

// One access point heard by a finished scan, as scan_read() copies it from
// the driver's record (wifi_ap_record_t).
typedef struct {
    uint8_t bssid[6];
    char    ssid[33];      // NUL-terminated; "" for a hidden network
    uint8_t primary;       // channel
    uint8_t second;        // 0 none, 1 above, 2 below (wifi_second_chan_t)
    int8_t  rssi;          // dBm
    uint8_t authmode;      // wifi_auth_mode_t
    uint8_t phy;           // bit 0 11b, 1 11g, 2 11n, 3 11ax (the record's phy_ flags)
} WifiApRecord;

// The WiFi slot's host API.
typedef struct WifiHostApi {
    ProtoHost host;                  // shared services (proto_abi.h)

    // ── Radio ──
    // The radio on in station mode. True once it is on (at once when it was
    // on already); false when it did not come on, or the call was refused.
    // On the T-Display P4 turning the radio on re-initialises the C6's WiFi
    // and blocks for about 2.5 s. A function bound with lua_bind runs with
    // the mesh lock held, so the mesh task would wait that long: a protocol
    // turns the radio on in start() or lua_tick().
    bool (*up)(void);
    // The radio off. A scan in progress is ended first (the call waits for
    // its end, at most 2 s); its records and those of a finished scan not
    // read yet are dropped. stop() leaves the radio off (the slot's rule),
    // so a protocol that turned it on calls this there. When the scan does
    // not end or the radio does not go off, one console line says so, the
    // radio stays on and no record is dropped. A refused call changes
    // nothing.
    void (*down)(void);

    // ── Scan (the radio is on) ──
    // Starts one scan, which runs in the background. channel 0 scans every
    // channel the driver allows, 1 to 14 that channel alone. active: the
    // radio sends probe requests and listens dwell_ms on each channel (the
    // minimum and the maximum time per channel); passive: it listens dwell_ms
    // on each channel. On the channels its country setting keeps passive the
    // driver only listens in an active scan too, also dwell_ms. Measured on
    // the T-Display P4 with Bluetooth off: a scan of every channel takes 14 x
    // dwell_ms, a scan of one channel dwell_ms, each plus about 30 ms. With
    // the Bluetooth stack up and advertising a channel takes about twice
    // dwell_ms and at least about 240 ms (every channel: 3.4 s at 120 ms
    // and at 30 ms). dwell_ms is 1 to 1500 (1500 is the
    // driver's limit per channel). Hidden networks are reported, with ssid
    // "". The records of a finished scan not read yet are dropped. True when
    // the scan started; false, with one console line, when dwell_ms or
    // channel is out of range, the radio is off, a scan runs already, the
    // driver did not start it, or the call was refused.
    bool (*scan_start)(bool active, uint16_t dwell_ms, uint8_t channel);
    // -1 while the scan runs. When it has finished: the number of records it
    // holds (0 or more), until scan_read() or down() drops them. -2 when
    // there is no scan to report (none was started, or its records were
    // dropped), when the driver did not report the end of the scan within
    // 60 s of its start, or when the call was refused.
    int  (*scan_done)(void);
    // Copies up to max records of the finished scan into out, in the
    // driver's order (strongest first), then drops every record of that scan
    // (max 0 or below copies none and drops them). Returns the number
    // copied; -1 when there is no finished scan to read (a scan runs, or
    // there is none), or when the call was refused (also when out is NULL
    // and max is above 0).
    int  (*scan_read)(WifiApRecord* out, int max);
} WifiHostApi;

// A WiFi protocol's function table is ProtoOps alone, exported from the
// module elf as `wifiproto_ops`. init(host, dir): host is a const
// WifiHostApi*. stop() leaves the WiFi radio off.
typedef ProtoOps WifiProtoOps;

#ifdef __cplusplus
}
#endif
