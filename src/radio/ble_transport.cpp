// BleHostApi serial transport and scan — the firmware half of the BLE slot's
// module seam. The transport wraps its OWN PunkBLEInterface instance (the
// BLE stack stays firmware: NimBLE, with the S3's own controller or the P4's
// C6 over esp-hosted), polled + frame-based, one-to-one with MeshCore's
// BaseSerialInterface: the ported companion's McBleSerial calls straight
// through these. The scan runs NimBLE's discovery procedure (the observer
// role) on the same stack; the transport and the scan never own it together.

#include "ble_transport.h"

#include <Arduino.h>

#include "../meshpunk_sync.h"   // SLog

#if BLE_COMPANION_ENABLED

#include "../punk_ble_interface.h"
#include "wifi_radio.h"         // wifi_radio_on_loop_task
#include <BLEDevice.h>
#include <esp_heap_caps.h>      // heap_caps_malloc: the scan's report ring
#include <host/ble_hs.h>        // ble_gap_disc, ble_gap_disc_cancel, ble_hs_id_infer_auto
#if defined(CONFIG_BT_CONTROLLER_ENABLED)
#include <esp_bt.h>             // esp_bt_controller_*
#endif

static PunkBLEInterface* s_bt = nullptr;
// The scan owns the stack (from ble_transport_scan_open to _close).
static bool s_scan_open = false;

// NimBLE: BLEDevice::init(), called by begin() in ble_transport_open() and
// by ble_transport_scan_open(), brings the controller (the S3's own; on the
// P4 the C6 over esp-hosted) and the host up together. Reports whether that
// has happened.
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

bool ble_transport_open(const char* name_prefix, const char* dev_name,
                        uint32_t pin) {
    if (s_bt) return true;
    if (s_scan_open) {
        SLog.println("[BLEPROTO] transport refused: the scan owns the Bluetooth stack");
        return false;
    }
    // begin() takes a MUTABLE name: it rewrites "@@MAC" in place with the
    // MAC digits (the firmware companion kept a static buffer for the same
    // reason). Sized like its ble_dev_name[13].
    static char name_buf[13];
    snprintf(name_buf, sizeof(name_buf), "%s",
             dev_name ? dev_name : "@@MAC");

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

// ── Scan (the observer role) ────────────────────────────────────────────────
// NimBLE's discovery procedure (ble_gap_disc) on the stack BLEDevice::init()
// brings up. Arduino's BLEScan, the library's layer over the same call, does
// not deliver every report: it makes a heap object per address, and in an
// active scan it reports a scannable advertiser only once its scan response
// has come, merged with the advertisement into one result
// (p4/libraries/arduino_ble/src/BLEScan.cpp, the NimBLE handleGAPEvent).
//
// Tasks: ble_transport_scan_open and ble_transport_scan_close run only on
// the loop task, so the scan starts and stops the Bluetooth stack only
// there: each checks wifi_radio_on_loop_task() first (false on any other
// task, and before wifi_radio_boot() recorded the loop task) and refuses
// with a console line. The WiFi seam's keep-awake switches modem sleep off
// only when ble_transport_stack_running() is false as it begins, and does
// not look again before its end. It is held around a download on the loop
// task (the download runs no protocol code), or for a module's sockets
// during a module run (net_bridge.cpp), and then it ends at the latest in
// the run's cleanup on the loop task, before the protocols the run paused
// come back (elf_host.cpp). scan_gap_event runs on the NimBLE host task and
// writes the ring; ble_transport_scan_read runs on the task its caller runs
// on. The ring's pointer, head and count change only inside s_scan_mux,
// which is held for one report's copy. The other scan functions are called
// with the mesh lock held (ble_proto_abi.h), so no two overlap.

// ble_gap_disc returns BLE_HS_ENOTSUP without the observer role (the central
// role, which would also provide discovery, is off), and it delivers
// BLE_GAP_EVENT_DISC, the report event scan_gap_event takes, only while
// NimBLE's extended advertising is off (with it on, BLE_GAP_EVENT_EXT_DISC:
// ble_gap.c ble_gap_disc_report). sdkconfig.defaults turns the observer role
// on and the BLE 5.0 features, which extended advertising depends on, off.
#if !MYNEWT_VAL(BLE_ROLE_OBSERVER)
#error "the BLE scan needs NimBLE's observer role: CONFIG_BT_NIMBLE_ROLE_OBSERVER=y"
#endif
#if MYNEWT_VAL(BLE_EXT_ADV)
#error "the BLE scan takes BLE_GAP_EVENT_DISC, which ble_gap_disc does not deliver with CONFIG_BT_NIMBLE_EXT_ADV=y"
#endif

#define BLE_SCAN_RING 64        // reports the ring holds

static portMUX_TYPE  s_scan_mux = portMUX_INITIALIZER_UNLOCKED;
static BleAdvReport* s_ring = nullptr;   // BLE_SCAN_RING reports in PSRAM; NULL while the scan is closed
static int           s_ring_head = 0;    // where the next report goes
static int           s_ring_count = 0;   // reports waiting; the oldest is count places behind head

// NimBLE's discovery callback. A discovery event becomes one report in the
// ring, in place of the oldest when the ring is full. A discovery-complete
// event comes only when the stack ends the procedure itself (a host reset:
// ble_gap.c ble_gap_master_failed; a pre-emption: ble_gap_preempt_done): a
// cancel ends it without one, and the scan runs with no time limit.
static int scan_gap_event(struct ble_gap_event* ev, void* arg) {
    (void)arg;
    if (ev->type == BLE_GAP_EVENT_DISC) {
        const struct ble_gap_disc_desc* d = &ev->disc;
        BleAdvReport r;
        memset(&r, 0, sizeof(r));
        memcpy(r.addr, d->addr.val, sizeof(r.addr));
        r.addr_type = d->addr.type;
        r.rssi = d->rssi;
        r.adv_type = d->event_type;
        // A legacy advertising report carries at most 31 bytes
        // (BLE_HCI_MAX_ADV_DATA_LEN); the host's event parser checks only that
        // the event holds the lengths it states. A direct advertising report
        // carries none (data NULL, length 0).
        const uint8_t n = d->length_data < sizeof(r.data) ? d->length_data : (uint8_t)sizeof(r.data);
        if (n) memcpy(r.data, d->data, n);
        r.data_len = n;
        r.ms = (uint32_t)millis();
        portENTER_CRITICAL(&s_scan_mux);
        if (s_ring) {
            s_ring[s_ring_head] = r;
            s_ring_head = (s_ring_head + 1) % BLE_SCAN_RING;
            if (s_ring_count < BLE_SCAN_RING) s_ring_count++;
        }
        portEXIT_CRITICAL(&s_scan_mux);
    } else if (ev->type == BLE_GAP_EVENT_DISC_COMPLETE) {
        SLog.printf("[BLEPROTO] scan ended by the Bluetooth stack (reason %d)\n",
                    ev->disc_complete.reason);
    }
    return 0;
}

bool ble_transport_scan_open(void) {
    if (!wifi_radio_on_loop_task()) {
        SLog.printf("[BLEPROTO] scan refused on task '%s': the scan opens and closes on the"
                    " loop task (start(), stop(), a Lua binding)\n", pcTaskGetName(nullptr));
        return false;
    }
    if (s_scan_open) return true;
    if (s_bt) {
        SLog.println("[BLEPROTO] scan refused: the transport owns the Bluetooth stack");
        return false;
    }
    const size_t ring_bytes = BLE_SCAN_RING * sizeof(BleAdvReport);
    BleAdvReport* ring = (BleAdvReport*)heap_caps_malloc(ring_bytes,
                                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!ring) {
        SLog.printf("[BLEPROTO] scan refused: no PSRAM for the report ring (%u bytes)\n",
                    (unsigned)ring_bytes);
        return false;
    }
    // The controller and host as the transport's begin() brings them up, with
    // no device name (nothing advertises it), no server and no advertising.
    // init() returns once the host has synchronised with the controller.
    if (!BLEDevice::init()) {
        heap_caps_free(ring);
        SLog.println("[BLEPROTO] scan refused: the Bluetooth stack did not come up");
        return false;
    }
    portENTER_CRITICAL(&s_scan_mux);
    s_ring = ring;
    s_ring_head = 0;
    s_ring_count = 0;
    portEXIT_CRITICAL(&s_scan_mux);
    s_scan_open = true;
    SLog.println("[BLEPROTO] scan open: Bluetooth stack up, no service, no advertising");
    return true;
}

void ble_transport_scan_close(void) {
    if (!wifi_radio_on_loop_task()) {
        SLog.printf("[BLEPROTO] scan close refused on task '%s': the scan opens and closes on"
                    " the loop task (start(), stop(), a Lua binding)\n", pcTaskGetName(nullptr));
        return;
    }
    if (!s_scan_open) return;
    // A cancel ends the discovery with no event; the host's stop inside
    // deinit() would pre-empt it and report it ended (ble_hs_stop).
    const int rc = ble_gap_disc_cancel();
    if (rc != 0 && rc != BLE_HS_EALREADY)
        SLog.printf("[BLEPROTO] scan cancel failed: rc=%d\n", rc);
    // nimble_port_stop() returns once the host task has left its event loop,
    // so no discovery callback runs after deinit().
    BLEDevice::deinit(false);
    portENTER_CRITICAL(&s_scan_mux);
    BleAdvReport* ring = s_ring;
    s_ring = nullptr;
    s_ring_head = 0;
    s_ring_count = 0;
    portEXIT_CRITICAL(&s_scan_mux);
    heap_caps_free(ring);
    s_scan_open = false;
    SLog.println("[BLEPROTO] scan closed, BLE resources freed");
}

bool ble_transport_scan_start(bool active, uint16_t interval_ms, uint16_t window_ms) {
    if (!s_scan_open) {
        SLog.println("[BLEPROTO] scan start refused: the scan is not open");
        return false;
    }
    // Milliseconds to the controller's 0.625 ms units, rounded down; 0 is the
    // value ble_gap_disc_fill_dflts gives a general discovery, 30 ms. The
    // limits are ble_gap_disc_validate's (4 to 0x4000 units, the window at
    // most the interval), checked here so that a refused value leaves a
    // running discovery as it is.
    const uint32_t itvl = interval_ms ? (uint32_t)BLE_GAP_SCAN_ITVL_MS((uint32_t)interval_ms)
                                      : (uint32_t)BLE_GAP_SCAN_FAST_INTERVAL_MIN;
    const uint32_t win  = window_ms ? (uint32_t)BLE_GAP_SCAN_WIN_MS((uint32_t)window_ms)
                                    : (uint32_t)BLE_GAP_SCAN_FAST_WINDOW;
    if (itvl < BLE_HCI_SCAN_ITVL_MIN || itvl > BLE_HCI_SCAN_ITVL_MAX ||
        win < BLE_HCI_SCAN_WINDOW_MIN || win > BLE_HCI_SCAN_WINDOW_MAX || win > itvl) {
        SLog.printf("[BLEPROTO] scan start refused: interval %u ms, window %u ms"
                    " (3 to 10240, window at most interval)\n",
                    (unsigned)interval_ms, (unsigned)window_ms);
        return false;
    }
    // The address an active scan's requests carry: the random static address
    // when the host has one (BLEDevice's sync makes one,
    // ble_hs_util_ensure_addr(1)), else the public one (ble_hs_id_infer_auto
    // without privacy).
    uint8_t own = BLE_OWN_ADDR_PUBLIC;
    int rc = ble_hs_id_infer_auto(0, &own);
    if (rc != 0) {
        SLog.printf("[BLEPROTO] scan start refused: no own address: rc=%d\n", rc);
        return false;
    }
    // ble_gap_disc refuses a second discovery (BLE_HS_EALREADY): one that runs
    // is cancelled, so the new parameters apply. A cancel that fails resets
    // nothing (ble_gap_disc_cancel_no_lock), and the discovery runs on.
    rc = ble_gap_disc_cancel();
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        SLog.printf("[BLEPROTO] scan start refused: the running scan did not stop: rc=%d\n", rc);
        return false;
    }
    struct ble_gap_disc_params p;
    memset(&p, 0, sizeof(p));
    p.itvl = (uint16_t)itvl;
    p.window = (uint16_t)win;
    p.filter_policy = BLE_HCI_SCAN_FILT_NO_WL;
    p.limited = 0;
    p.passive = active ? 0 : 1;
    p.filter_duplicates = 0;        // the controller's duplicate filter off: repeats reported
    p.disable_observer_mode = 0;    // every report, with a Flags field or without
    rc = ble_gap_disc(own, BLE_HS_FOREVER, &p, scan_gap_event, nullptr);
    if (rc != 0) {
        SLog.printf("[BLEPROTO] scan start failed: ble_gap_disc rc=%d\n", rc);
        return false;
    }
    return true;
}

void ble_transport_scan_stop(void) {
    if (!s_scan_open) return;
    const int rc = ble_gap_disc_cancel();
    if (rc != 0 && rc != BLE_HS_EALREADY)
        SLog.printf("[BLEPROTO] scan stop failed: rc=%d\n", rc);
}

int ble_transport_scan_read(BleAdvReport* out, int max) {
    if (!out || max <= 0) return 0;
    int n = 0;
    while (n < max) {
        bool got = false;
        portENTER_CRITICAL(&s_scan_mux);
        if (s_ring && s_ring_count > 0) {
            const int oldest = (s_ring_head - s_ring_count + BLE_SCAN_RING) % BLE_SCAN_RING;
            out[n] = s_ring[oldest];
            s_ring_count--;
            got = true;
        }
        portEXIT_CRITICAL(&s_scan_mux);
        if (!got) break;
        n++;
    }
    return n;
}

#else  // !BLE_COMPANION_ENABLED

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
bool ble_transport_scan_open(void) { return false; }
void ble_transport_scan_close(void) {}
bool ble_transport_scan_start(bool, uint16_t, uint16_t) { return false; }
void ble_transport_scan_stop(void) {}
int  ble_transport_scan_read(BleAdvReport*, int) { return 0; }

#endif
