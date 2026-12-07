#include "ble_slot.h"

#include <Arduino.h>
#include <stdarg.h>
#include <stdio.h>

#include "ble_proto_abi.h"
#include "ble_transport.h"
#include "proto_pool.h"
#include "../meshpunk_sync.h"   // SLog
#include "../notify.h"

extern void meshpunk_persist_and_quiesce(const char* why);   // main.cpp

// ── The BLE protocol slot ───────────────────────────────────────────────────
// The slot's description and the host API its protocols are handed. The
// slot engine (proto_slot.cpp) selects, loads, runs and switches the
// protocol; the Bluetooth stack is driven only through ble_transport.cpp.

// The choice when the settings file has none or an invalid one: the
// MeshCore phone companion in BLE_COMPANION_ENABLED builds (the only builds
// in which ble_transport.cpp drives the Bluetooth stack), else none.
#if BLE_COMPANION_ENABLED
#define BLE_SLOT_DEFAULT "meshcore_companion"
#else
#define BLE_SLOT_DEFAULT "none"
#endif

static ProtoSlot* s_slot = nullptr;

// ── Host functions of this slot ─────────────────────────────────────────────
static void bh_log(const char* fmt, ...) {
    char buf[192];
    va_list ap; va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    SLog.printf("[BLEPROTO] %s\n", buf);
}

static const char* bh_data_dir(void) {
    return proto_slot_data_dir(s_slot);
}

static void bh_lua_bind(void* L, const char* name, ProtoLuaFn fn) {
    proto_slot_lua_bind(s_slot, L, name, fn);
}

// A restart the user asked for through the protocol (phone app command).
static void bh_device_reboot(void) {
    SLog.println("[BLEPROTO] device reboot (user request via BLE protocol)");
    delay(500);
    meshpunk_persist_and_quiesce("restart via BLE protocol");
    ESP.restart();
}

// Not const: the engine writes host.abi before each init().
static BleHostApi s_host_api = {
    {
        0,                      // abi: the engine writes the module's abi here
        bh_log,
        proto_host_clock_now,
        proto_host_millis32,
        proto_host_delay_us,
        proto_pool_alloc,
        proto_pool_free,
        notify_post,
        bh_data_dir,
        bh_lua_bind,
    },
    // Serial transport (ble_transport.cpp: the serial service over NimBLE).
    ble_transport_open,
    ble_transport_close,
    ble_transport_enable,
    ble_transport_disable,
    ble_transport_connected,
    ble_transport_write_busy,
    ble_transport_write,
    ble_transport_read,
    bh_device_reboot,
    // Scan (ble_transport.cpp: NimBLE's discovery procedure, the observer role).
    ble_transport_scan_open,
    ble_transport_scan_close,
    ble_transport_scan_start,
    ble_transport_scan_stop,
    ble_transport_scan_read,
};

static const ProtoSlotDesc s_desc = {
    "ble",                      // slot
    "BLEPROTO",                 // tag
    "BLE",                      // label
    "BLE off",                  // off_text
    // resume_fail_text
    "Bluetooth did not come back after the game: select it again in Settings > Ble.",
    "ble_protocol",             // pref_key
    "/meshpunk/ble_protos",     // dir
    ".bleproto",                // elf_suffix
    "bleproto_ops",             // export_sym
    2,                          // abi_min
    BLE_PROTO_ABI_VERSION,      // abi_max
    &s_host_api,                // host_api
    nullptr,                    // builtins
    BLE_SLOT_DEFAULT,           // default_id
    true,                       // live
    nullptr,                    // present
    false,                      // on_card
    nullptr,                    // selected
    false,                      // runs_unstarted
    false,                      // unlocked_startstop
    nullptr,                    // stopped
};

ProtoSlot* ble_slot_register(void) {
    s_slot = proto_slot_register(&s_desc);
    return s_slot;
}

ProtoSlot* ble_slot(void) { return s_slot; }
