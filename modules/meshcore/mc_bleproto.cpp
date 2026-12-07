// The MeshCore phone companion as the package's BLE-slot protocol
// (bleproto_ops, its own elf beside the package's loraproto_ops elf). It
// needs "lora:meshcore" (proto_needs below): its imports of the package's
// mesh code (PunkMesh, the shim, the_mesh) are linked against the loaded
// MeshCore module. The NimBLE stack is firmware, driven through the
// BleHostApi serial transport; McBleSerial adapts it to the
// BaseSerialInterface the companion handler consumes.

#include "punkmesh.h"

#if BLE_COMPANION_ENABLED

#include "ble_proto_abi.h"
#include "ble_companion.h"
#include "mc_internal.h"
#include "shim/meshpunk_sync.h"

extern PunkMesh* the_mesh;   // mcmain.cpp

static const BleHostApi* MCB = nullptr;

// User-initiated restart (phone app commands) — the host performs it.
void mc_device_reboot(void) {
    if (MCB && MCB->device_reboot) MCB->device_reboot();
}

// ── BaseSerialInterface over the host transport ─────────────────────────────
class McBleSerial : public BaseSerialInterface {
    bool _enabled = false;
public:
    void enable() override  { ble_transport_up(); }
    void disable() override { if (MCB) MCB->transport_disable(); _enabled = false; }
    bool isEnabled() const override { return _enabled; }
    bool isConnected() const override {
        return MCB && MCB->transport_connected();
    }
    bool isWriteBusy() const override {
        return MCB && MCB->transport_write_busy();
    }
    size_t writeFrame(const uint8_t src[], size_t len) override {
        return MCB ? (size_t)MCB->transport_write(src, (int)len) : 0;
    }
    size_t checkRecvFrame(uint8_t dest[]) override {
        return MCB ? (size_t)MCB->transport_read(dest) : 0;
    }

    void ble_transport_up() {
        if (!MCB) return;
        // Same identity the firmware companion advertised: prefix + @@MAC
        // (the transport expands the MAC), the build's pairing pin.
        MCB->transport_open("MeshCore-", "@@MAC", BLE_PIN_CODE);
        MCB->transport_enable();
        _enabled = true;
    }
};

static McBleSerial s_serial;

// ── BleProtoOps ─────────────────────────────────────────────────────────────
// host: the firmware's const BleHostApi*; dir: this module's install folder
// (unused).
static bool bp_init(const void* host, const char* dir) {
    (void)dir;
    const BleHostApi* api = (const BleHostApi*)host;
    if (!api || api->host.abi < 2) return false;
    MCB = api;
    return true;
}

static bool bp_start(void) {
    // the_mesh is the LoRa module's; the engine selects this protocol only
    // while "lora:meshcore" is active (needs below).
    if (!the_mesh) return false;
    s_serial.enable();
    ble_companion_attach(*the_mesh, s_serial);
    MCB->host.log("companion up (package)");
    return true;
}

static void bp_loop(void) {
    if (ble_companion) ble_companion->loop();
}

static void bp_stop(void) {
    ble_companion_detach();
    if (MCB) MCB->transport_close();
}

// The protocol and the build of it this one is linked against (proto_abi.h):
// the firmware reads this string before it links the module. MC_PAIR_ID is
// the id build.ps1 gives both elfs of one build (mcmain.cpp proto_pair).
#define MC_STR2(x) #x
#define MC_STR(x)  MC_STR2(x)
extern "C" const char proto_needs[] = "lora:meshcore@" MC_STR(MC_PAIR_ID);

extern "C" const BleProtoOps bleproto_ops = {
    BLE_PROTO_ABI_VERSION,
    "meshcore_companion",
    "MeshCore app link",
    proto_needs,        // proxies this package's mesh
    bp_init,
    bp_start,
    bp_loop,
    bp_stop,
    nullptr,        // flush: the companion holds no unpersisted state
    nullptr,        // lua_open
    nullptr,        // lua_close
    nullptr,        // lua_tick
};

#endif  // BLE_COMPANION_ENABLED
