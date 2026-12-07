#pragma once

// ── Meshpunk BLE protocol-slot ABI ───────────────────────────────────────────
// The Bluetooth radio's protocol slot (docs/PROTOCOL_ABI.md). `ble_protocol=`
// in the settings file picks its protocol ("none" = Bluetooth off). The slot
// is independent of the LoRa slot: the two share no hardware and run at the
// same time. A protocol that proxies a LoRa protocol names it in
// ProtoOps.needs ("lora:<id>") and is selected only while that protocol is
// active; a standalone BLE protocol combines with any LoRa protocol.
//
// Plain C. The function table and the shared host services are proto_abi.h's;
// this header adds what the BLE slot's host API carries after them. The
// versioning rule is proto_abi.h's.

#include "proto_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

// Version 2: the first version with the proto_abi.h layout. The firmware
// loads version 2 and refuses version 1 modules.
#define BLE_PROTO_ABI_VERSION 2

// One report of the scan (BleHostApi.scan_read): one advertising PDU or scan
// response, as the Bluetooth stack (NimBLE) delivers it in a discovery event
// (struct ble_gap_disc_desc). A report carries no advertising channel: the
// controller's advertising report has none.
typedef struct BleAdvReport {
    uint8_t  addr[6];      // advertiser address, as the stack reports it: addr[0] is the
                           // least significant byte (written out addr[5]:...:addr[0])
    uint8_t  addr_type;    // BLE_ADDR_*: 0 public, 1 random; 2 / 3 a public / random
                           // identity address the controller reports for a private
                           // address it resolved
    int8_t   rssi;         // dBm; 127 when the controller has no value
    uint8_t  adv_type;     // the PDU type the stack reports (BLE_HCI_ADV_RPT_EVTYPE_*):
                           // 0 ADV_IND, 1 ADV_DIRECT_IND, 2 ADV_SCAN_IND,
                           // 3 ADV_NONCONN_IND, 4 SCAN_RSP
    uint8_t  data_len;     // bytes of data[] used
    uint8_t  data[31];     // advertising or scan-response payload
    uint32_t ms;           // host millis32() when the report arrived
} BleAdvReport;

// The BLE slot's host API. The Bluetooth stack (NimBLE) is part of the
// firmware; a protocol drives it through the serial transport or through
// the scan below, which never own the stack together: transport_open is
// refused while the scan is open, and scan_open while the transport is. The
// serial transport is polled and frame-based, one call per method of
// MeshCore's BaseSerialInterface. A frame is at most 172 bytes
// (BaseSerialInterface MAX_FRAME_SIZE).
typedef struct BleHostApi {
    ProtoHost host;                  // shared services (proto_abi.h)

    // ── Serial transport ──
    // open: bring the BLE stack up, start the secure serial service and
    // advertise as <name_prefix><dev_name> ("@@MAC" in dev_name expands to
    // the MAC tail) with the numeric pairing pin; false while the scan is
    // open. close: full teardown, the BLE stack's internal RAM is freed.
    bool (*transport_open)(const char* name_prefix, const char* dev_name,
                           uint32_t pin);
    void (*transport_close)(void);
    void (*transport_enable)(void);
    void (*transport_disable)(void);
    bool (*transport_connected)(void);
    bool (*transport_write_busy)(void);
    int  (*transport_write)(const uint8_t* frame, int len);
    // One whole frame into a buffer of at least 172 bytes; 0 = none pending.
    int  (*transport_read)(uint8_t* buf);

    // A device restart the user asked for through the protocol (the phone
    // app's reboot command, an identity change the app requested). The host
    // logs it, saves state and restarts. Not for a protocol's own purposes.
    void (*device_reboot)(void);

    // ── Scan (the observer role) ──
    // scan_open: the stack up (controller and host: the S3's own controller,
    // the T-Display P4's C6 over esp-hosted) with no GATT service and no
    // advertising, and an empty report ring. It returns once the host has
    // synchronised with the controller (200 ms or more). false (logged) when
    // it is not called on the loop task (Tasks below), while the transport
    // is open, or when the stack did not come up or no PSRAM was free for
    // the ring. A call on the loop task while the scan is open changes
    // nothing and returns true.
    bool (*scan_open)(void);
    // scan_close: the scan stopped, the stack down and its internal RAM
    // freed, the ring and the reports in it gone. A call that is not on the
    // loop task changes nothing (logged). A protocol that opened the scan
    // closes it in stop().
    void (*scan_close)(void);
    // scan_start: continuous discovery until scan_stop or scan_close. The
    // controller's duplicate filter is off: every advertising report the
    // stack takes in is reported, repeats included (the stack drops a report
    // that arrives while all its buffers for advertising reports are in
    // use). active false: passive; true: the controller sends scan requests
    // to scannable advertisers, and a scan response arrives as a report of
    // its own. interval_ms and window_ms: 3 to 10240, window_ms at most
    // interval_ms (the controller counts 0.625 ms units; the host rounds
    // down); 0 is NimBLE's default for either, 30 ms. A scan that runs is
    // restarted with the new parameters. false (logged) when the scan is not
    // open; when a value is out of range, when the stack has no own address
    // (ble_hs_id_infer_auto() fails) or when the running discovery did not
    // stop, and a running scan is then left as it is; or when the stack
    // refused the new discovery, and none runs then. A discovery the stack
    // ends by itself (a reset of the host) gets a console line; no report
    // arrives after it until the next scan_start.
    bool (*scan_start)(bool active, uint16_t interval_ms, uint16_t window_ms);
    // scan_stop: discovery ends; the stack stays up and the ring keeps its
    // reports.
    void (*scan_stop)(void);
    // scan_read: up to max reports into out, oldest first; returns the number
    // copied (0 when none is waiting or the scan is not open). A ring of 64
    // in PSRAM keeps the newest: a report that arrives while it is full
    // replaces the oldest.
    int  (*scan_read)(BleAdvReport* out, int max);
    // Tasks: scan_open and scan_close are called only from start(), stop()
    // or a function bound with lua_bind: on the loop task (the task that
    // runs Lua), with the mesh lock held. The firmware switches WiFi modem
    // sleep off for a transfer only when the Bluetooth stack is down as the
    // transfer begins, and does not look again before it ends; a transfer
    // runs on the loop task, or on a module's task while the loop task waits
    // for it, so none is in progress while one of those three runs. Both
    // calls check their task and refuse elsewhere with a console line: one
    // from loop() (the mesh task) is refused, and so is one from init() at
    // boot, which runs before the firmware records the loop task.
    // scan_start and scan_stop are called from init(), start(), stop(),
    // loop() or a function bound with lua_bind (the calls the engine makes
    // with the mesh lock held), so none of scan_open, scan_close, scan_start
    // and scan_stop overlaps another. scan_read is called from those
    // functions and also from lua_tick(). The stack fills the ring from its
    // host task; each report's copy into or out of the ring holds a critical
    // section.
} BleHostApi;

// A BLE protocol's function table is ProtoOps alone, exported from the module
// elf as `bleproto_ops`. init(host, dir): host is a const BleHostApi*.
// stop() is a full stop: the protocol closes the transport or the scan it
// opened, which shuts the Bluetooth stack down and frees its RAM; init() and
// start() bring it back.
typedef ProtoOps BleProtoOps;

#ifdef __cplusplus
}
#endif
