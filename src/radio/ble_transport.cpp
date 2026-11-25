// BleHostApi serial transport — the firmware half of the BLE slot's module
// seam. Wraps its OWN PunkBLEInterface instance (the BLE stack stays
// firmware: Bluedroid on the S3 boards' Arduino 2 builds, NimBLE on the
// ESP-IDF 5 builds, with the S3's own controller or the P4's C6 over
// esp-hosted).
// Polled + frame-based, one-to-one with MeshCore's BaseSerialInterface: the
// ported companion's McBleSerial calls straight through these.

#include "ble_proto.h"

#include <Arduino.h>

#include "../meshpunk_sync.h"   // SLog

#if BLE_COMPANION_ENABLED

#include "../punk_ble_interface.h"
#include <BLEDevice.h>
#if defined(CONFIG_BLUEDROID_ENABLED)
#include <esp_bt_main.h>        // esp_bluedroid_*
#endif
#if defined(CONFIG_NIMBLE_ENABLED) && defined(CONFIG_BT_CONTROLLER_ENABLED)
#include <esp_bt.h>             // esp_bt_controller_*
#endif

static PunkBLEInterface* s_bt = nullptr;

#if defined(CONFIG_NIMBLE_ENABLED)

// NimBLE (the ESP-IDF 5 builds): BLEDevice::init(), called by begin() in
// ble_transport_open(), brings the controller (the S3's own; on the P4 the
// C6 over esp-hosted) and the host up together, so there is no earlier
// stage to run here. Reports whether that has happened.
bool ble_transport_stack_up(void) {
    return BLEDevice::getInitialized();
}

bool ble_transport_stack_running(void) {
    return BLEDevice::getInitialized();
}

#if defined(CONFIG_BT_CONTROLLER_ENABLED)

// ESP-IDF's interrupt allocator gives each CPU interrupt it hands out a
// 16-byte descriptor the first time and never frees it (intr_alloc.c,
// get_desc_for_int). The controller allocates its interrupt as it starts,
// after its own blocks, so a descriptor made at the first Bluetooth start of
// a session sits behind them and splits the free block they leave when
// Bluetooth stops. One controller start and stop here, early in setup()
// while the internal heap is one large block, makes the descriptor now: the
// long-lived boot allocations that follow fill the space in front of it, and
// every later start finds it made. The sequence is the one NimBLE's port
// runs for a start and a stop (init, enable, disable, deinit).
void ble_transport_boot_controller_cycle(void) {
    const uint32_t t0 = millis();
    esp_bt_controller_config_t cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    esp_err_t err = esp_bt_controller_init(&cfg);
    if (err != ESP_OK) {
        SLog.printf("[BLE] FAIL: boot controller init: %s\n", esp_err_to_name(err));
        return;
    }
    err = esp_bt_controller_enable(ESP_BT_MODE_BLE);
    if (err == ESP_OK) err = esp_bt_controller_disable();
    const esp_err_t derr = esp_bt_controller_deinit();
    if (err == ESP_OK) err = derr;
    if (err != ESP_OK) {
        SLog.printf("[BLE] FAIL: boot controller cycle: %s\n", esp_err_to_name(err));
        return;
    }
    SLog.printf("[BLE] boot controller cycle: %u ms\n", (unsigned)(millis() - t0));
}

#else

void ble_transport_boot_controller_cycle(void) {}

#endif  // CONFIG_BT_CONTROLLER_ENABLED

#else

// The controller, then the Bluedroid host. The order and status checks are
// BLEDevice::init()'s own; ble_transport_open()'s begin() calls it, and it
// skips both layers once they are up. Returns at once when both are up.
bool ble_transport_stack_up(void) {
    if (btStarted() &&
        esp_bluedroid_get_status() == ESP_BLUEDROID_STATUS_ENABLED)
        return true;
    if (!btStarted() && !btStart()) {
        SLog.println("[BLE] FAIL: controller start (btStart)");
        return false;
    }
    esp_err_t err = ESP_OK;
    if (esp_bluedroid_get_status() == ESP_BLUEDROID_STATUS_UNINITIALIZED)
        err = esp_bluedroid_init();
    if (err == ESP_OK &&
        esp_bluedroid_get_status() != ESP_BLUEDROID_STATUS_ENABLED)
        err = esp_bluedroid_enable();
    if (err != ESP_OK)
        SLog.printf("[BLE] FAIL: Bluedroid host bring-up: %s\n", esp_err_to_name(err));
    return err == ESP_OK;
}

bool ble_transport_stack_running(void) {
    return btStarted();
}

// The Bluedroid builds (the S3 boards' Arduino 2 firmware): nothing.
void ble_transport_boot_controller_cycle(void) {}

#endif  // backend

bool ble_transport_open(const char* name_prefix, const char* dev_name,
                        uint32_t pin) {
    if (s_bt) return true;
    // begin() takes a MUTABLE name: it rewrites "@@MAC" in place with the
    // MAC digits (the firmware companion kept a static buffer for the same
    // reason). Sized like its ble_dev_name[13].
    static char name_buf[13];
    snprintf(name_buf, sizeof(name_buf), "%s",
             dev_name ? dev_name : "@@MAC");

    ble_transport_stack_up();
    s_bt = new PunkBLEInterface();
    s_bt->begin(name_prefix ? name_prefix : "", name_buf, pin);
    s_bt->enable();
    SLog.printf("[BLEPROTO] transport up: %s%s pin=%u\n",
                name_prefix ? name_prefix : "", name_buf, (unsigned)pin);
    return true;
}

void ble_transport_close(void) {
    if (!s_bt) return;
    s_bt->disable();
    // s_bt is the server's, the RX characteristic's and the security
    // callbacks, which the stack calls until it is down (NimBLE's
    // nimble_port_stop() ends open connections and delivers their
    // disconnect events): it is deleted after deinit().
    BLEDevice::deinit(false);
    delete s_bt;
    s_bt = nullptr;
    SLog.println("[BLEPROTO] transport closed, BLE resources freed");
}

void ble_transport_enable(void)  { if (s_bt) s_bt->enable(); }
void ble_transport_disable(void) { if (s_bt) s_bt->disable(); }

bool ble_transport_connected(void)  { return s_bt && s_bt->isConnected(); }
bool ble_transport_write_busy(void) { return s_bt && s_bt->isWriteBusy(); }

int ble_transport_write(const uint8_t* frame, int len) {
    if (!s_bt || !frame || len <= 0) return 0;
    return (int)s_bt->writeFrame(frame, (size_t)len);
}

int ble_transport_read(uint8_t* buf) {
    if (!s_bt || !buf) return 0;
    return (int)s_bt->checkRecvFrame(buf);
}

#else  // !BLE_COMPANION_ENABLED

bool ble_transport_stack_up(void) { return false; }
bool ble_transport_stack_running(void) { return false; }
void ble_transport_boot_controller_cycle(void) {}
bool ble_transport_open(const char*, const char*, uint32_t) { return false; }
void ble_transport_close(void) {}
void ble_transport_enable(void) {}
void ble_transport_disable(void) {}
bool ble_transport_connected(void) { return false; }
bool ble_transport_write_busy(void) { return false; }
int  ble_transport_write(const uint8_t*, int) { return 0; }
int  ble_transport_read(uint8_t*) { return 0; }

#endif
