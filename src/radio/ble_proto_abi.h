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

// Version 2: the first version with the proto_abi.h layout, ending at
// scan_read. Version 3 appends the central (links to Bluetooth devices, a
// GATT client, bonds, events) and own_task. The firmware loads versions 2
// and 3 and refuses version 1 modules; a version 2 module reads nothing
// after scan_read.
#define BLE_PROTO_ABI_VERSION 3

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

// ── The central's records (version 3) ──
#define BLE_LINKS_MAX      4     // links the central holds at once
#define BLE_GATT_ENTRIES   160   // entries of one link's GATT table
#define BLE_EVENT_DATA     64    // notification bytes an event carries
#define BLE_GATT_VALUE_MAX 512   // the longest attribute value (ATT)

#define BLE_LINK_FREE       0
#define BLE_LINK_CONNECTING 1
#define BLE_LINK_UP         2

// A link (BleHostApi.link_info). Addresses as in BleAdvReport: addr[0] is
// the least significant byte.
typedef struct BleLinkInfo {
    uint8_t  state;          // BLE_LINK_*
    uint8_t  addr[6];        // the address connected to
    uint8_t  addr_type;
    uint8_t  id_addr[6];     // the identity address (after pairing; else addr)
    uint8_t  id_addr_type;
    bool     encrypted;
    bool     authenticated;  // pairing with a passkey (MITM)
    bool     bonded;
    uint16_t interval;       // connection interval, 1.25 ms units
    uint16_t latency;        // connection events the peer may skip
    uint16_t timeout;        // supervision timeout, 10 ms units
    uint16_t mtu;            // ATT MTU
} BleLinkInfo;

// A bond of the Bluetooth stack (BleHostApi.bond_list): every owner's, the
// phone link's too.
typedef struct BleBond {
    uint8_t  addr[6];        // identity address
    uint8_t  addr_type;
    bool     connected;      // a link of the central or the phone link holds it now
    char     owner[24];      // the id of the protocol that made it; "" unknown
    char     label[33];      // its label; "" none
} BleBond;

#define BLE_GATT_SVC 1
#define BLE_GATT_CHR 2
#define BLE_GATT_DSC 3

// One entry of a link's GATT table (BleHostApi.gatt_table), in discovery
// order: every service first, then the characteristics service by service,
// then the descriptors characteristic by characteristic; parent ties an
// entry to its service or characteristic.
typedef struct BleGattEntry {
    uint8_t  kind;           // BLE_GATT_*
    uint8_t  parent;         // index of the entry's service (CHR) or characteristic (DSC); 0xFF for a service
    uint8_t  props;          // CHR: the characteristic properties (BLE_GATT_CHR_PROP_*); else 0
    uint8_t  uuid_len;       // 2 or 16
    uint8_t  uuid[16];       // little-endian, as on the air; uuid_len bytes used
    uint16_t handle;         // SVC: first handle; CHR: value handle; DSC: handle
    uint16_t end_handle;     // SVC: last handle; CHR: definition handle; DSC: 0
} BleGattEntry;

#define BLE_EV_CONNECT    1   // status: 0, or why the connection failed
#define BLE_EV_DISCONNECT 2   // status: the reason; the link is free again
#define BLE_EV_PASSKEY    3   // value: the 6 digits for the user to type on the device
#define BLE_EV_ENC        4   // status: 0 = the link is encrypted, else why not
#define BLE_EV_DISCOVERED 5   // status: 0, or the first error (BLE_HS_ENOMEM: the table is full)
#define BLE_EV_READ       6   // handle, status; the value with gatt_value
#define BLE_EV_WRITE      7   // handle, status (a write with response)
#define BLE_EV_NOTIFY     8   // handle, value = full length, data = the first BLE_EVENT_DATA bytes
#define BLE_EV_BONDS      9   // link -1: the bond store changed
#define BLE_EV_OVERFLOW   10  // link -1: value events were lost (the ring was full)

// Status values of BLE_EV_CONNECT and BLE_EV_ENC a protocol may tell apart
// (NimBLE's codes). A pairing the two sides did not finish has the Security
// Manager's "Pairing Failed" reason (Bluetooth Core, SMP) in its low byte,
// on the base that says which side gave up.
#define BLE_ST_NOTCONN        7        // the link ended first
#define BLE_ST_TIMEOUT        13       // no answer in time (a connection attempt; a pairing step, 30 s)
#define BLE_ST_HCI            0x200    // + the controller's error code (Bluetooth Core, Vol 1 Part F)
#define BLE_HCI_KEY_MISSING   0x06     // on BLE_ST_HCI: the device has no key for this bond
#define BLE_HCI_MIC_FAILURE   0x3D     // on BLE_ST_HCI, a DISCONNECT's reason: the two sides
                                       // encrypt with different keys
#define BLE_ST_SM_US          0x400    // + reason: this board ended the pairing
#define BLE_ST_SM_PEER        0x500    // + reason: the device ended the pairing
#define BLE_SM_REASON_PASSKEY 0x01     // the passkey entry failed or was cancelled
#define BLE_SM_REASON_CONFIRM 0x04     // the digits typed are not the digits shown

// One event of the central (BleHostApi.event_read), posted from the
// Bluetooth stack's host task.
typedef struct BleEvent {
    uint8_t  kind;           // BLE_EV_*
    int8_t   link;           // the link, -1 when none
    uint16_t handle;         // the attribute (READ, WRITE, NOTIFY)
    int32_t  status;         // 0 = success; else NimBLE's code (DISCONNECT: the reason)
    uint32_t value;          // PASSKEY: the digits; NOTIFY: the full length
    uint32_t ms;             // host millis32() when the stack delivered it
    uint8_t  len;            // bytes of data used
    uint8_t  data[BLE_EVENT_DATA];
} BleEvent;

// The BLE slot's host API. The Bluetooth stack (NimBLE) is part of the
// firmware; a protocol drives it through the serial transport, the scan or
// the central below. The transport and the central never own the stack
// together with each other or with the scan: transport_open is refused
// while the scan or the central is open, scan_open while the transport or
// the central is, and central_open while the transport or the scan is. The
// scan calls scan_start / scan_stop / scan_read also work while the central
// is open (it owns the stack and lends its discovery to them). The serial
// transport is polled and frame-based, one call per method of MeshCore's
// BaseSerialInterface. A frame is at most BLE_TRANSPORT_FRAME_MAX bytes: the
// firmware's transport and every protocol that uses it size their frames
// from this constant. 176 = MeshCore's companion frame limit since its
// v1.16.0 (BaseSerialInterface.h MAX_FRAME_SIZE; 172 before); a protocol
// built for 172 runs on this transport unchanged.
#define BLE_TRANSPORT_FRAME_MAX 176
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
    // One whole frame into a buffer of at least BLE_TRANSPORT_FRAME_MAX
    // bytes; 0 = none pending.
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
    // section. A protocol on its slot's own task (own_task below) holds the
    // slot's lock in place of the mesh lock for all of these.

    // ── Version 3: the central ──
    // Bluetooth devices (keyboards, mice, gamepads) through a GATT client.
    // A call that is refused returns false (or -1) and logs one line.
    //
    // central_open: the stack up (controller and host) with no GATT service
    // and no advertising, its security set for this owner (passkeys shown on
    // the board, bonding, secure connections, MITM asked for), and the
    // central's memory in PSRAM (an event ring of 256, the link table, the
    // GATT tables). Tasks as scan_open. Refused while the transport or the
    // scan is open, when the stack has no public address (the central always
    // connects with it, so a bonded device knows the board after a restart),
    // or when the stack or the memory did not come. A call while the central
    // is open returns true.
    bool (*central_open)(void);
    // central_close: links ended, the stack down and its RAM freed, the
    // central's memory freed. Tasks as scan_close. A protocol that opened the
    // central closes it in stop().
    void (*central_close)(void);
    // link_connect: one connection attempt to addr / addr_type with the
    // board's public address, ending after timeout_ms (0 = 10 s). A running
    // discovery (scan_start) is stopped first: the stack connects only while
    // it is not discovering; the protocol starts it again when it wants it.
    // Returns the link (0 to BLE_LINKS_MAX - 1); the outcome is a
    // BLE_EV_CONNECT. Refused when the central is not open, while another
    // attempt runs, when no link is free, or when the address is linked. A
    // link that ended is free again only once event_read has delivered the
    // event that ended it, so a link number never carries an old
    // connection's events into a new one.
    int  (*link_connect)(const uint8_t* addr, uint8_t addr_type, uint32_t timeout_ms);
    // link_disconnect: ends the link, or cancels its attempt; a
    // BLE_EV_DISCONNECT (or a failed BLE_EV_CONNECT) follows.
    void (*link_disconnect)(int link);
    // link_info: false for a link number out of range; a free link reads
    // state BLE_LINK_FREE.
    bool (*link_info)(int link, BleLinkInfo* out);
    // link_secure: encryption with the stored key when the peer is bonded,
    // else pairing, refused while the bond store is full (a bond is never
    // evicted to make room). A BLE_EV_PASSKEY comes when the device wants
    // digits typed on it; a BLE_EV_ENC ends it. A device that asks for
    // security itself as it connects is paired (or encrypted) by the stack
    // without this call; link_secure then returns true and the same
    // BLE_EV_ENC ends it (when the link is encrypted already, that event is
    // the one already queued or read, and nothing is started). Refused when
    // the link is not up.
    // Encrypting an encrypted link again is a key refresh, which some
    // devices' radios end with a MIC failure (DISCONNECT, BLE_ST_HCI |
    // BLE_HCI_MIC_FAILURE; the 8BitDo Ultimate 2C does). NimBLE starts one
    // in two places: ble_gap_security_initiate does not look at the link's
    // encryption (link_secure does, and starts nothing then), and the stack
    // answers a device's own request for security that arrives after the
    // link is encrypted (ble_sm_sec_req_rx). A protocol therefore gives the
    // device the first word: it calls link_secure a moment after
    // BLE_EV_CONNECT, not at it.
    bool (*link_secure)(int link);
    // bond_list: the stack's bonds with their owner, label and whether a
    // link holds them now; returns the count. Refused while no owner has the
    // stack up.
    int  (*bond_list)(BleBond* out, int max);
    // bond_label: the label of a bond that exists, at most 32 characters
    // (control characters dropped); the protocol that holds the slot becomes
    // its owner. The firmware keeps labels in a file of its own.
    bool (*bond_label)(const uint8_t* addr, uint8_t addr_type, const char* text);
    // bond_delete: the bond's keys deleted, a link to it ended, its label
    // gone; a BLE_EV_BONDS follows. Refused while the stack is down.
    bool (*bond_delete)(const uint8_t* addr, uint8_t addr_type);
    // bond_capacity: the most bonds the store holds.
    int  (*bond_capacity)(void);
    // gatt_discover: the link's GATT table: every service (n = 0) or the
    // services with the listed 16-bit UUIDs, their characteristics and
    // descriptors; a BLE_EV_DISCOVERED ends it. One GATT procedure at a time
    // per link: refused while one runs, or when the link is not up.
    bool (*gatt_discover)(int link, const uint16_t* svc_uuid16s, int n);
    // gatt_table: the link's table (complete after BLE_EV_DISCOVERED);
    // returns the count copied.
    int  (*gatt_table)(int link, BleGattEntry* out, int max);
    // gatt_read: a read of the whole value (long read); BLE_EV_READ ends it,
    // and gatt_value then gives the value (at most BLE_GATT_VALUE_MAX
    // bytes; returns the length).
    bool (*gatt_read)(int link, uint16_t handle);
    int  (*gatt_value)(int link, uint8_t* buf, int max);
    // gatt_write: with_response: a BLE_EV_WRITE ends it, and it is the link's
    // GATT procedure while it runs; without: no event. Refused when longer
    // than the link's MTU - 3.
    bool (*gatt_write)(int link, uint16_t handle, const uint8_t* data, int len, bool with_response);
    // event_read: up to max events, oldest first; returns the count. A ring
    // of 256 in PSRAM; when it is full the oldest is replaced, and the next
    // event_read starts with a BLE_EV_OVERFLOW whose value is the count
    // replaced.
    int  (*event_read)(BleEvent* out, int max);
    // own_task(true), called in start() only: the protocol's loop() runs on
    // its slot's own task instead of the mesh task, and its loop(), its Lua
    // functions, stop() and flush() run under the slot's lock instead of the
    // mesh lock (proto_abi.h). Its loop() and Lua functions then touch
    // neither the LoRa radio nor another protocol's state, and its loop()
    // opens no file. Refused outside start() and for a protocol whose
    // ProtoOps.needs names another protocol.
    bool (*own_task)(bool on);
    // input: the slot's input sockets (proto_abi.h ProtoInput); never NULL
    // in version 3.
    const ProtoInput* input;
    // Tasks (version 3): central_open and central_close as scan_open and
    // scan_close; every other call from init(), start(), stop(), loop() or a
    // function bound with lua_bind (the engine holds one lock around all of
    // those), event_read also from lua_tick(). The stack's host task posts
    // the events; each event's copy into or out of the ring holds a critical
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
