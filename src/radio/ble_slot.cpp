#include "ble_slot.h"

#include <Arduino.h>
#include <stdarg.h>
#include <stdio.h>

#include "ble_proto_abi.h"
#include "ble_transport.h"
#include "proto_pool.h"
#include "../meshpunk_sync.h"   // SLog
#include "../meshpunk_main.h"   // meshpunk_persist_and_quiesce
#include "../notify.h"
#include "../input/input_ext.h"   // the slot's input source and sockets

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

static bool bh_own_task(bool on) {
    return proto_slot_own_task(s_slot, on);
}

// ── The slot's input source (input_ext.h) ──
// Opened at registration and kept; cleared whenever the slot's protocol
// stops (the row's stopped hook): with no protocol nobody holds anything.
// -1 when the table was full (logged); the input then goes nowhere.
static int s_src = -1;

static void bi_set_held(const bool held[128], int n) { input_ext_set_held(s_src, held, n); }
static void bi_pointer(int dx, int dy, int wheel, uint32_t buttons) {
    input_ext_pointer(s_src, dx, dy, wheel, buttons);
}
static void bi_mods(uint32_t levels) { input_ext_mods(s_src, levels); }

static const ProtoInput s_input = {
    input_ext_key,
    bi_set_held,
    input_ext_nav,
    input_ext_kbd_nav,
    bi_pointer,
    bi_mods,
    input_ext_module_active,
};

static void bh_stopped(void) {
    input_ext_clear(s_src);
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
    // Version 3: the central (ble_transport.cpp: the central role, the GATT
    // client, the bonds), and the slot's own task (proto_slot.cpp).
    ble_transport_central_open,
    ble_transport_central_close,
    ble_transport_link_connect,
    ble_transport_link_disconnect,
    ble_transport_link_info,
    ble_transport_link_secure,
    ble_transport_bond_list,
    ble_transport_bond_label,
    ble_transport_bond_delete,
    ble_transport_bond_capacity,
    ble_transport_gatt_discover,
    ble_transport_gatt_table,
    ble_transport_gatt_read,
    ble_transport_gatt_value,
    ble_transport_gatt_write,
    ble_transport_event_read,
    bh_own_task,
    &s_input,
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
    true,                       // standby_stops
    nullptr,                    // present
    nullptr,                    // selected
    false,                      // runs_unstarted
    false,                      // unlocked_startstop
    bh_stopped,                 // stopped: the slot's input source cleared
    false,                      // own_block
    nullptr,                    // before_start
    nullptr,                    // after_start
    false,                      // lua_down
};

ProtoSlot* ble_slot_register(void) {
    s_slot = proto_slot_register(&s_desc);
    if (s_slot) {
        s_src = input_ext_open();
        if (s_src < 0) SLog.println("[BLEPROTO] no free input source: the slot's input goes nowhere");
    }
    return s_slot;
}

ProtoSlot* ble_slot(void) { return s_slot; }
