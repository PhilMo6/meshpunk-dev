#pragma once

#include <stdint.h>

#include "ble_proto_abi.h"     // BleAdvReport

// ── The Bluetooth seam ──────────────────────────────────────────────────────
// The only code that drives the Bluetooth stack (ble_transport.cpp, over
// NimBLE: the S3 boards' own controller, the T-Display P4's C6 through
// esp-hosted). The BLE slot's host API (ble_proto_abi.h) is built on these
// calls; nothing else in the firmware reaches the stack but the queries
// below.

// The Bluetooth stack is up (the serial transport, the scan or the central
// is open); a
// query that starts nothing: BLEDevice is initialized (controller and host
// come up together).
bool ble_transport_stack_running(void);
// Builds with the chip's own controller (the S3 boards): the controller
// started and stopped once, for setup() while the internal heap is still
// one large block (ble_transport.cpp says why). Other builds: nothing.
void ble_transport_boot_controller_cycle(void);

// The serial transport: polled and frame-based. open: the controller and
// host (BLEDevice::init), then the GATT serial service and advertising as
// <name_prefix><dev_name> ("@@MAC" in dev_name expands to the MAC tail) with
// the numeric pairing pin; refused (false) while the scan is open. close:
// full teardown, the stack's RAM is freed.
bool ble_transport_open(const char* name_prefix, const char* dev_name,
                        uint32_t pin);
void ble_transport_close(void);
void ble_transport_enable(void);
void ble_transport_disable(void);
bool ble_transport_connected(void);
bool ble_transport_write_busy(void);
int  ble_transport_write(const uint8_t* frame, int len);
// One whole frame into a buffer of at least 172 bytes; 0 = none pending.
int  ble_transport_read(uint8_t* buf);

// The scan (the observer role; BleHostApi in ble_proto_abi.h has the
// contract). open and close run only on the loop task: each checks
// wifi_radio_on_loop_task() first and, when it is false, refuses with a
// console line (open returns false, close changes nothing). open: the
// controller and host (BLEDevice::init) with no GATT service and no
// advertising, and an empty ring of 64 reports in PSRAM; refused (false)
// while the serial transport is open. close: full teardown, the stack's RAM
// and the ring are freed. start: continuous discovery through NimBLE's GAP
// (ble_gap_disc) with the controller's duplicate filter off. Not every
// report is delivered: the HCI transport drops a report while its
// advertising-report buffers are in use, and the ring replaces its oldest
// report when it is full. A discovery that runs is restarted with the new
// parameters; it is left as it is when they are out of range, when the
// stack has no own address or when it did not stop, and none runs when
// ble_gap_disc refuses the new one after the cancel. read: up to max
// reports, oldest first.
// The scan calls start, stop and read also work while the central is open.
bool ble_transport_scan_open(void);
void ble_transport_scan_close(void);
bool ble_transport_scan_start(bool active, uint16_t interval_ms, uint16_t window_ms);
void ble_transport_scan_stop(void);
int  ble_transport_scan_read(BleAdvReport* out, int max);

// The central (the central role and the GATT client): one call per
// BleHostApi member of version 3; ble_proto_abi.h has the contract. open
// and close run only on the loop task, as the scan's. open: the stack up
// with no service and no advertising, the central's security settings, its
// tables and an event ring of 256 in PSRAM, and the scan's report ring
// (the central lends its discovery to the scan calls); refused while the
// transport or the scan is open, or when the controller has no public
// address. close: links ended, full teardown, the memory freed.
bool ble_transport_central_open(void);
void ble_transport_central_close(void);
int  ble_transport_link_connect(const uint8_t* addr, uint8_t addr_type, uint32_t timeout_ms);
void ble_transport_link_disconnect(int link);
bool ble_transport_link_info(int link, BleLinkInfo* out);
bool ble_transport_link_secure(int link);
bool ble_transport_gatt_discover(int link, const uint16_t* svc_uuid16s, int n);
int  ble_transport_gatt_table(int link, BleGattEntry* out, int max);
bool ble_transport_gatt_read(int link, uint16_t handle);
int  ble_transport_gatt_value(int link, uint8_t* buf, int max);
bool ble_transport_gatt_write(int link, uint16_t handle, const uint8_t* data, int len,
                              bool with_response);
int  ble_transport_event_read(BleEvent* out, int max);

// Bonds: every owner's (the transport's phone bonds, the central's device
// bonds). list, label and delete work while any owner has the stack up and
// refuse while it is down; the store answers nothing then. Each bond has a
// line in the labels file (L:/meshpunk/ble_bonds): the id of the protocol
// that held the slot when it was made, and a label. note: a bond was made
// (the phone link calls it at the end of a pairing; the central notes its
// own); any task. tick: on the loop task, every pass of loop(): reads the
// labels file the first time, and writes it when a line changed, inside the
// USB flash-write guard.
int  ble_transport_bond_list(BleBond* out, int max);
bool ble_transport_bond_label(const uint8_t* addr, uint8_t addr_type, const char* text);
bool ble_transport_bond_delete(const uint8_t* addr, uint8_t addr_type);
int  ble_transport_bond_capacity(void);
void ble_transport_bond_note(const uint8_t* addr, uint8_t addr_type);
void ble_transport_tick(void);
// "AA:BB:CC:DD:EE:FF" (the most significant byte first) to addr[6] (addr[0]
// the least significant byte). false for any other text.
bool ble_transport_addr_parse(const char* text, uint8_t* out);
