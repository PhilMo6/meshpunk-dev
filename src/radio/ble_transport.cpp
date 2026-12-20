// BleHostApi serial transport, scan and central — the firmware half of the
// BLE slot's module seam. The transport wraps its OWN PunkBLEInterface
// instance (the BLE stack stays firmware: NimBLE, with the S3's own
// controller or the P4's C6 over esp-hosted), polled + frame-based,
// one-to-one with MeshCore's BaseSerialInterface: the ported companion's
// McBleSerial calls straight through these. The scan runs NimBLE's
// discovery procedure (the observer role) on the same stack. The central
// connects to Bluetooth devices as a GATT client (the central role) and
// lends its discovery to the scan calls. The transport, the scan and the
// central never own the stack together. The bond labels file belongs to all
// three.

#include "ble_transport.h"

#include <Arduino.h>

#include "../meshpunk_sync.h"   // SLog

#if BLE_COMPANION_ENABLED

#include "../punk_ble_interface.h"
#include "wifi_radio.h"         // wifi_radio_on_loop_task
#include "ble_slot.h"           // ble_slot: the id of the protocol that holds the slot
#include "proto_slot.h"         // proto_slot_active
#include <BLEDevice.h>
#include <LittleFS.h>
#include <esp_heap_caps.h>      // heap_caps_malloc: the rings, the central's tables
#include <esp_random.h>         // esp_random: the passkey
#include <host/ble_hs.h>        // ble_gap_*, ble_gattc_*, ble_hs_id_*
#include <host/ble_store.h>     // ble_store_util_*, ble_store_read_peer_sec
#include <host/ble_sm.h>        // ble_sm_inject_io
#include <os/os_mbuf.h>         // os_mbuf_copydata
#if defined(CONFIG_BT_CONTROLLER_ENABLED)
#include <esp_bt.h>             // esp_bt_controller_*
#endif

static PunkBLEInterface* s_bt = nullptr;
// The scan owns the stack (from ble_transport_scan_open to _close).
static bool s_scan_open = false;
// The central owns the stack (from ble_transport_central_open to _close).
static bool s_cen_open = false;

static void labels_load(void);
static void labels_note(const ble_addr_t* addr, const char* owner, const char* label);
static const char* slot_owner(void);

// NimBLE: BLEDevice::init(), called by begin() in ble_transport_open() and
// by ble_transport_scan_open(), brings the controller (the S3's own; on the
// P4 the C6 over esp-hosted) and the host up together. Reports whether that
// has happened.
bool ble_transport_stack_running(void) {
    return BLEDevice::getInitialized();
}

// The WiFi seam's keep-awake gives way to Bluetooth (radio/wifi_radio.h):
// wifi_radio_bt_starting() comes before every start of the stack here, and
// this after every stop or failed start. It reports the stack down only
// when it is: a start that failed half way may have left it up.
static void bt_down(void) {
    if (!ble_transport_stack_running()) wifi_radio_bt_stopped();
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
    wifi_radio_bt_starting();
    esp_bt_controller_config_t cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    esp_err_t err = esp_bt_controller_init(&cfg);
    if (err != ESP_OK) {
        SLog.printf("[BLE] FAIL: boot controller init: %s\n", esp_err_to_name(err));
        wifi_radio_bt_stopped();   // nothing came up
        return;
    }
    err = esp_bt_controller_enable(ESP_BT_MODE_BLE);
    if (err == ESP_OK) err = esp_bt_controller_disable();
    const esp_err_t derr = esp_bt_controller_deinit();
    if (err == ESP_OK) err = derr;
    if (err != ESP_OK) {
        // The controller may still be up: the keep-awake stays off.
        SLog.printf("[BLE] FAIL: boot controller cycle: %s\n", esp_err_to_name(err));
        return;
    }
    wifi_radio_bt_stopped();
    SLog.printf("[BLE] boot controller cycle: %u ms\n", (unsigned)(millis() - t0));
}

#else

void ble_transport_boot_controller_cycle(void) {}

#endif  // CONFIG_BT_CONTROLLER_ENABLED

bool ble_transport_open(const char* name_prefix, const char* dev_name,
                        uint32_t pin) {
    if (s_bt) return true;
    if (s_scan_open || s_cen_open) {
        SLog.printf("[BLEPROTO] transport refused: the %s owns the Bluetooth stack\n",
                    s_scan_open ? "scan" : "central");
        return false;
    }
    labels_load();
    // begin() takes a MUTABLE name: it rewrites "@@MAC" in place with the
    // MAC digits (the firmware companion kept a static buffer for the same
    // reason). Sized like its ble_dev_name[13].
    static char name_buf[13];
    snprintf(name_buf, sizeof(name_buf), "%s",
             dev_name ? dev_name : "@@MAC");

    s_bt = new PunkBLEInterface();
    wifi_radio_bt_starting();   // begin() starts the stack (BLEDevice::init)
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
    bt_down();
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
// with the engine's one lock held (ble_proto_abi.h), so no two overlap.
// While the central is open it owns the stack and the ring, and
// scan_start, scan_stop and scan_read work on them as on the scan's.

// ble_gap_disc returns BLE_HS_ENOTSUP without the observer role (the central
// role also provides it; the observer role is kept on in its own right), and
// it delivers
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
    if (s_bt || s_cen_open) {
        SLog.printf("[BLEPROTO] scan refused: the %s owns the Bluetooth stack\n",
                    s_bt ? "transport" : "central");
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
    wifi_radio_bt_starting();
    if (!BLEDevice::init()) {
        bt_down();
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
    bt_down();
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
    if (!s_scan_open && !s_cen_open) {
        SLog.println("[BLEPROTO] scan start refused: neither the scan nor the central is open");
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
    // The address the scan runs with (an active scan's requests carry it):
    // while the central is open, the board's public address, the one it
    // connects and bonds with: a bonded device that reconnects by directed
    // advertising aims it at that address, and the controller reports a
    // directed advertisement only to the address it is aimed at. For the
    // scan alone, the random static address when the host has one
    // (BLEDevice's sync makes one, ble_hs_util_ensure_addr(1)), else the
    // public one (ble_hs_id_infer_auto without privacy).
    uint8_t own = BLE_OWN_ADDR_PUBLIC;
    int rc = 0;
    if (!s_cen_open) rc = ble_hs_id_infer_auto(0, &own);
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
    if (!s_scan_open && !s_cen_open) return;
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

// ── Central (the central role, the GATT client) ─────────────────────────────
// Connections to Bluetooth devices made with the board's public address,
// one GATT procedure (or a chain of them: a discovery) at a time per link,
// and a ring of events. BleHostApi in ble_proto_abi.h has the contract.
//
// Tasks: central_open and central_close on the loop task, as the scan's.
// The NimBLE host task runs the callbacks below: it writes the link states,
// the event ring and, during a GATT procedure, that link's table or value.
// The link states and the ring change only inside s_cen_mux; a link's table
// and value are written only while its busy flag is set, and read only
// while it is clear. The other calls come from the engine's one lock
// (ble_proto_abi.h). NimBLE calls are made outside s_cen_mux; NimBLE takes
// its own lock.
#if !MYNEWT_VAL(BLE_ROLE_CENTRAL)
#error "the BLE central needs NimBLE's central role: CONFIG_BT_NIMBLE_ROLE_CENTRAL=y"
#endif

#define BLE_CEN_RING 256        // events the ring holds

#define DISC_IDLE 0
#define DISC_MTU  1
#define DISC_SVC  2
#define DISC_CHR  3
#define DISC_DSC  4

#define DISC_UUIDS_MAX 8        // 16-bit service UUIDs one gatt_discover asks for

struct CenLink {
    uint8_t       state;        // BLE_LINK_*
    uint16_t      conn;         // the NimBLE connection handle while UP
    ble_addr_t    addr;         // the address connected to
    volatile bool busy;         // a GATT procedure (or a discovery's chain) runs
    uint8_t       disc;         // DISC_*: the step of a discovery
    int           disc_idx;     // the uuid, service or characteristic being worked on
    int           svc_n;        // entries 0 .. svc_n-1 are the services
    int           chr_end;      // entries svc_n .. chr_end-1 are the characteristics
    uint16_t      want[DISC_UUIDS_MAX];
    int           want_n;
    int           count;        // entries in the table
    int           value_len;    // bytes of the last read
    uint16_t      op_handle;    // the attribute of the read or write that runs
    // FREE again, but the event that freed it (a DISCONNECT, a failed
    // CONNECT) has not been read yet: the link is not handed out again until
    // event_read delivers that event, so the protocol never sees an old
    // link's events land on a new connection with the same number.
    bool          held;
};

// The central's memory: one PSRAM block, from central_open to central_close.
struct CenState {
    CenLink      links[BLE_LINKS_MAX];
    BleGattEntry tables[BLE_LINKS_MAX][BLE_GATT_ENTRIES];
    uint8_t      values[BLE_LINKS_MAX][BLE_GATT_VALUE_MAX];
    BleEvent     ring[BLE_CEN_RING];
    int          ev_head;       // where the next event goes
    int          ev_count;      // events waiting
    uint32_t     ev_lost;       // events replaced since the last read
    bool         connecting;    // a connection attempt runs
};

static portMUX_TYPE s_cen_mux = portMUX_INITIALIZER_UNLOCKED;
static CenState*    s_cen = nullptr;

static void cen_post(const BleEvent& e) {
    bool first_loss = false;
    portENTER_CRITICAL(&s_cen_mux);
    if (s_cen) {
        if (s_cen->ev_count == BLE_CEN_RING) {
            // The oldest event is replaced. When it is the one that freed a
            // link, the link is released here (its reader never sees it).
            const int oldest = (s_cen->ev_head - s_cen->ev_count + BLE_CEN_RING) % BLE_CEN_RING;
            const BleEvent& old = s_cen->ring[oldest];
            if ((old.kind == BLE_EV_DISCONNECT || (old.kind == BLE_EV_CONNECT && old.status != 0)) &&
                old.link >= 0 && old.link < BLE_LINKS_MAX)
                s_cen->links[old.link].held = false;
            s_cen->ev_count--;
            first_loss = s_cen->ev_lost == 0;
            s_cen->ev_lost++;
        }
        s_cen->ring[s_cen->ev_head] = e;
        s_cen->ev_head = (s_cen->ev_head + 1) % BLE_CEN_RING;
        s_cen->ev_count++;
    }
    portEXIT_CRITICAL(&s_cen_mux);
    if (first_loss) SLog.println("[BLEPROTO] central: event ring full, the oldest are replaced");
}

static void cen_event(uint8_t kind, int link, int32_t status, uint16_t handle, uint32_t value) {
    BleEvent e;
    memset(&e, 0, sizeof(e));
    e.kind = kind;
    e.link = (int8_t)link;
    e.status = status;
    e.handle = handle;
    e.value = value;
    e.ms = (uint32_t)millis();
    cen_post(e);
}

// The central is open and the link is a link number in range that is UP.
static bool link_up(int link) {
    if (!s_cen || link < 0 || link >= BLE_LINKS_MAX) return false;
    return s_cen->links[link].state == BLE_LINK_UP;
}

// 16-bit or 128-bit, little-endian; a 32-bit UUID becomes its 128-bit form
// (the Bluetooth base UUID).
static void uuid_copy(const ble_uuid_any_t* u, BleGattEntry* out) {
    static const uint8_t kBase[12] = { 0xFB, 0x34, 0x9B, 0x5F, 0x80, 0x00,
                                       0x00, 0x80, 0x00, 0x10, 0x00, 0x00 };
    memset(out->uuid, 0, sizeof(out->uuid));
    if (u->u.type == BLE_UUID_TYPE_16) {
        out->uuid_len = 2;
        out->uuid[0] = (uint8_t)(u->u16.value & 0xFF);
        out->uuid[1] = (uint8_t)(u->u16.value >> 8);
    } else if (u->u.type == BLE_UUID_TYPE_32) {
        out->uuid_len = 16;
        memcpy(out->uuid, kBase, sizeof(kBase));
        for (int i = 0; i < 4; i++) out->uuid[12 + i] = (uint8_t)(u->u32.value >> (8 * i));
    } else {
        out->uuid_len = 16;
        memcpy(out->uuid, u->u128.value, 16);
    }
}

// ── GAP events of a link (arg: the link number) ──
static int cen_gap_event(struct ble_gap_event* ev, void* arg) {
    const int li = (int)(intptr_t)arg;
    if (!s_cen || li < 0 || li >= BLE_LINKS_MAX) return 0;
    CenLink* L = &s_cen->links[li];
    switch (ev->type) {
    case BLE_GAP_EVENT_CONNECT:
        portENTER_CRITICAL(&s_cen_mux);
        s_cen->connecting = false;
        if (ev->connect.status == 0) {
            L->state = BLE_LINK_UP;
            L->conn = ev->connect.conn_handle;
        } else {
            L->state = BLE_LINK_FREE;
            L->held = true;
        }
        portEXIT_CRITICAL(&s_cen_mux);
        cen_event(BLE_EV_CONNECT, li, ev->connect.status, 0, 0);
        return 0;
    case BLE_GAP_EVENT_DISCONNECT:
        // A GATT procedure on the link has already ended with BLE_HS_ENOTCONN
        // (ble_gap_conn_broken fails the procedures before this event).
        portENTER_CRITICAL(&s_cen_mux);
        L->state = BLE_LINK_FREE;
        L->held = true;
        L->busy = false;
        L->disc = DISC_IDLE;
        L->count = 0;
        L->value_len = 0;
        portEXIT_CRITICAL(&s_cen_mux);
        cen_event(BLE_EV_DISCONNECT, li, ev->disconnect.reason, 0, 0);
        return 0;
    case BLE_GAP_EVENT_CONN_UPDATE_REQ:
    case BLE_GAP_EVENT_L2CAP_UPDATE_REQ:
        return 0;   // the peer's parameters accepted as asked
    case BLE_GAP_EVENT_PASSKEY_ACTION: {
        // The board shows digits (BLE_HS_IO_DISPLAY_ONLY); the user types
        // them on the device.
        if (ev->passkey.params.action != BLE_SM_IOACT_DISP) {
            SLog.printf("[BLEPROTO] central: link %d asked for pairing action %u, not offered\n",
                        li, (unsigned)ev->passkey.params.action);
            return 0;
        }
        struct ble_sm_io io;
        memset(&io, 0, sizeof(io));
        io.action = BLE_SM_IOACT_DISP;
        io.passkey = esp_random() % 1000000;
        const int rc = ble_sm_inject_io(ev->passkey.conn_handle, &io);
        cen_event(BLE_EV_PASSKEY, li, rc, 0, io.passkey);
        return 0;
    }
    case BLE_GAP_EVENT_ENC_CHANGE: {
        if (ev->enc_change.status == 0) {
            struct ble_gap_conn_desc d;
            if (ble_gap_conn_find(ev->enc_change.conn_handle, &d) == 0 && d.sec_state.bonded)
                labels_note(&d.peer_id_addr, slot_owner(), nullptr);
        }
        cen_event(BLE_EV_ENC, li, ev->enc_change.status, 0, 0);
        return 0;
    }
    case BLE_GAP_EVENT_NOTIFY_RX: {
        BleEvent e;
        memset(&e, 0, sizeof(e));
        e.kind = BLE_EV_NOTIFY;
        e.link = (int8_t)li;
        e.handle = ev->notify_rx.attr_handle;
        const uint16_t len = OS_MBUF_PKTLEN(ev->notify_rx.om);
        const uint16_t n = len < BLE_EVENT_DATA ? len : (uint16_t)BLE_EVENT_DATA;
        os_mbuf_copydata(ev->notify_rx.om, 0, n, e.data);
        e.len = (uint8_t)n;
        e.value = len;
        e.ms = (uint32_t)millis();
        cen_post(e);
        return 0;   // the host frees the notification's mbuf
    }
    case BLE_GAP_EVENT_REPEAT_PAIRING: {
        // The device lost its keys and pairs again: the old bond goes.
        struct ble_gap_conn_desc d;
        if (ble_gap_conn_find(ev->repeat_pairing.conn_handle, &d) == 0) {
            ble_store_util_delete_peer(&d.peer_id_addr);
            cen_event(BLE_EV_BONDS, -1, 0, 0, 0);
        }
        return BLE_GAP_REPEAT_PAIRING_RETRY;
    }
    default:
        return 0;
    }
}

// The bond store is full: a new bond is refused (A3), nothing is evicted.
static int cen_store_status(struct ble_store_status_event* event, void* arg) {
    (void)arg;
    if (event->event_code == BLE_STORE_EVENT_OVERFLOW) {
        SLog.println("[BLEPROTO] central: the bond store is full, the new bond is refused");
        return BLE_HS_ESTORE_CAP;
    }
    return 0;
}

bool ble_transport_central_open(void) {
    if (!wifi_radio_on_loop_task()) {
        SLog.printf("[BLEPROTO] central refused on task '%s': the central opens and closes on the"
                    " loop task (start(), stop(), a Lua binding)\n", pcTaskGetName(nullptr));
        return false;
    }
    if (s_cen_open) return true;
    if (s_bt || s_scan_open) {
        SLog.printf("[BLEPROTO] central refused: the %s owns the Bluetooth stack\n",
                    s_bt ? "transport" : "scan");
        return false;
    }
    labels_load();
    CenState* cs = (CenState*)heap_caps_calloc(1, sizeof(CenState), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    BleAdvReport* ring = (BleAdvReport*)heap_caps_malloc(BLE_SCAN_RING * sizeof(BleAdvReport),
                                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!cs || !ring) {
        heap_caps_free(cs);
        heap_caps_free(ring);
        SLog.printf("[BLEPROTO] central refused: no PSRAM for its tables (%u bytes)\n",
                    (unsigned)(sizeof(CenState) + BLE_SCAN_RING * sizeof(BleAdvReport)));
        return false;
    }
    wifi_radio_bt_starting();
    if (!BLEDevice::init()) {
        bt_down();
        heap_caps_free(cs);
        heap_caps_free(ring);
        SLog.println("[BLEPROTO] central refused: the Bluetooth stack did not come up");
        return false;
    }
    // Every connection is made with the public address: the bonded devices
    // know the board by it after a restart (the random static address
    // BLEDevice makes changes at every start).
    if (ble_hs_id_copy_addr(BLE_ADDR_PUBLIC, nullptr, nullptr) != 0) {
        BLEDevice::deinit(false);
        bt_down();
        heap_caps_free(cs);
        heap_caps_free(ring);
        SLog.println("[BLEPROTO] central refused: the controller has no public address");
        return false;
    }
    // BLEDevice::init() sets these for its own users at every start; the
    // central's are set after it. The board shows a passkey, never types
    // one; bonds with identity keys both ways (a device with a private
    // address is known again); a full store refuses a new bond.
    ble_hs_cfg.sm_io_cap = BLE_HS_IO_DISPLAY_ONLY;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_mitm = 1;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.store_status_cb = cen_store_status;
    portENTER_CRITICAL(&s_cen_mux);
    s_cen = cs;
    portEXIT_CRITICAL(&s_cen_mux);
    portENTER_CRITICAL(&s_scan_mux);
    s_ring = ring;
    s_ring_head = 0;
    s_ring_count = 0;
    portEXIT_CRITICAL(&s_scan_mux);
    s_cen_open = true;
    SLog.println("[BLEPROTO] central open: Bluetooth stack up, no service, no advertising");
    return true;
}

void ble_transport_central_close(void) {
    if (!wifi_radio_on_loop_task()) {
        SLog.printf("[BLEPROTO] central close refused on task '%s': the central opens and closes on"
                    " the loop task (start(), stop(), a Lua binding)\n", pcTaskGetName(nullptr));
        return;
    }
    if (!s_cen_open) return;
    int rc = ble_gap_disc_cancel();
    if (rc != 0 && rc != BLE_HS_EALREADY)
        SLog.printf("[BLEPROTO] central: scan cancel failed: rc=%d\n", rc);
    rc = ble_gap_conn_cancel();
    if (rc != 0 && rc != BLE_HS_EALREADY)
        SLog.printf("[BLEPROTO] central: connection cancel failed: rc=%d\n", rc);
    // nimble_port_stop() ends the links (their DISCONNECT events still go to
    // the ring) and returns once the host task has left its event loop, so
    // no callback runs after deinit().
    BLEDevice::deinit(false);
    bt_down();
    portENTER_CRITICAL(&s_cen_mux);
    CenState* cs = s_cen;
    s_cen = nullptr;
    portEXIT_CRITICAL(&s_cen_mux);
    portENTER_CRITICAL(&s_scan_mux);
    BleAdvReport* ring = s_ring;
    s_ring = nullptr;
    s_ring_head = 0;
    s_ring_count = 0;
    portEXIT_CRITICAL(&s_scan_mux);
    heap_caps_free(cs);
    heap_caps_free(ring);
    s_cen_open = false;
    SLog.println("[BLEPROTO] central closed, BLE resources freed");
}

int ble_transport_link_connect(const uint8_t* addr, uint8_t addr_type, uint32_t timeout_ms) {
    if (!s_cen_open || !addr) {
        SLog.println("[BLEPROTO] connect refused: the central is not open");
        return -1;
    }
    ble_addr_t peer;
    peer.type = addr_type;
    memcpy(peer.val, addr, 6);
    int li = -1;
    bool refused_busy = false, refused_dup = false;
    portENTER_CRITICAL(&s_cen_mux);
    if (s_cen->connecting) {
        refused_busy = true;
    } else {
        for (int i = 0; i < BLE_LINKS_MAX; i++) {
            const CenLink& L = s_cen->links[i];
            if (L.state != BLE_LINK_FREE && ble_addr_cmp(&L.addr, &peer) == 0) refused_dup = true;
        }
        for (int i = 0; i < BLE_LINKS_MAX && li < 0 && !refused_dup; i++)
            if (s_cen->links[i].state == BLE_LINK_FREE && !s_cen->links[i].held) li = i;
        if (li >= 0) {
            CenLink& L = s_cen->links[li];
            memset(&L, 0, sizeof(L));
            L.state = BLE_LINK_CONNECTING;
            L.addr = peer;
            s_cen->connecting = true;
        }
    }
    portEXIT_CRITICAL(&s_cen_mux);
    if (refused_busy) {
        SLog.println("[BLEPROTO] connect refused: another connection attempt runs");
        return -1;
    }
    if (refused_dup) {
        SLog.println("[BLEPROTO] connect refused: that address is linked already");
        return -1;
    }
    if (li < 0) {
        SLog.printf("[BLEPROTO] connect refused: all %d links are in use\n", BLE_LINKS_MAX);
        return -1;
    }
    // The stack connects only while it is not discovering (BLE_HS_EBUSY).
    int rc = ble_gap_disc_cancel();
    if (rc != 0 && rc != BLE_HS_EALREADY)
        SLog.printf("[BLEPROTO] connect: scan cancel failed: rc=%d\n", rc);
    // Scan 16 ms in 16 ms; interval 7.5 to 15 ms, no latency, 4 s supervision
    // timeout (units of 0.625 ms, 1.25 ms and 10 ms).
    struct ble_gap_conn_params p;
    memset(&p, 0, sizeof(p));
    p.scan_itvl = 0x0019;
    p.scan_window = 0x0019;
    p.itvl_min = 6;
    p.itvl_max = 12;
    p.latency = 0;
    p.supervision_timeout = 400;
    rc = ble_gap_connect(BLE_OWN_ADDR_PUBLIC, &peer, timeout_ms ? (int32_t)timeout_ms : 10000, &p,
                         cen_gap_event, (void*)(intptr_t)li);
    if (rc != 0) {
        portENTER_CRITICAL(&s_cen_mux);
        s_cen->links[li].state = BLE_LINK_FREE;
        s_cen->connecting = false;
        portEXIT_CRITICAL(&s_cen_mux);
        SLog.printf("[BLEPROTO] connect failed: ble_gap_connect rc=%d\n", rc);
        return -1;
    }
    return li;
}

void ble_transport_link_disconnect(int link) {
    if (!s_cen || link < 0 || link >= BLE_LINKS_MAX) return;
    const CenLink& L = s_cen->links[link];
    if (L.state == BLE_LINK_CONNECTING) {
        const int rc = ble_gap_conn_cancel();
        if (rc != 0) SLog.printf("[BLEPROTO] link %d: connection cancel failed: rc=%d\n", link, rc);
    } else if (L.state == BLE_LINK_UP) {
        const int rc = ble_gap_terminate(L.conn, BLE_ERR_REM_USER_CONN_TERM);
        if (rc != 0) SLog.printf("[BLEPROTO] link %d: disconnect failed: rc=%d\n", link, rc);
    }
}

bool ble_transport_link_info(int link, BleLinkInfo* out) {
    if (!out || link < 0 || link >= BLE_LINKS_MAX) return false;
    memset(out, 0, sizeof(*out));
    if (!s_cen) return true;
    const CenLink& L = s_cen->links[link];
    out->state = L.state;
    memcpy(out->addr, L.addr.val, 6);
    out->addr_type = L.addr.type;
    memcpy(out->id_addr, L.addr.val, 6);
    out->id_addr_type = L.addr.type;
    if (L.state != BLE_LINK_UP) return true;
    struct ble_gap_conn_desc d;
    if (ble_gap_conn_find(L.conn, &d) != 0) return true;
    memcpy(out->id_addr, d.peer_id_addr.val, 6);
    out->id_addr_type = d.peer_id_addr.type;
    out->encrypted = d.sec_state.encrypted;
    out->authenticated = d.sec_state.authenticated;
    out->bonded = d.sec_state.bonded;
    out->interval = d.conn_itvl;
    out->latency = d.conn_latency;
    out->timeout = d.supervision_timeout;
    out->mtu = ble_att_mtu(L.conn);
    return true;
}

bool ble_transport_link_secure(int link) {
    if (!link_up(link)) {
        SLog.printf("[BLEPROTO] secure refused: link %d is not up\n", link);
        return false;
    }
    const uint16_t conn = s_cen->links[link].conn;
    struct ble_gap_conn_desc d;
    if (ble_gap_conn_find(conn, &d) != 0) {
        SLog.printf("[BLEPROTO] secure refused: link %d has no connection\n", link);
        return false;
    }
    // The link is encrypted already (the device asked for security as it
    // connected and the stack answered): nothing is started.
    // ble_gap_security_initiate does not look at that: with a stored key it
    // encrypts again, a key refresh, which some devices' radios end with a
    // MIC failure (the 8BitDo Ultimate 2C does).
    if (d.sec_state.encrypted) return true;
    struct ble_store_key_sec key;
    memset(&key, 0, sizeof(key));
    key.peer_addr = d.peer_id_addr;
    struct ble_store_value_sec val;
    const bool bonded = ble_store_read_peer_sec(&key, &val) == 0;
    if (!bonded) {
        int n = 0;
        if (ble_store_util_count(BLE_STORE_OBJ_TYPE_PEER_SEC, &n) == 0 &&
            n >= MYNEWT_VAL(BLE_STORE_MAX_BONDS)) {
            SLog.printf("[BLEPROTO] pairing refused: the bond store is full (%d of %d)\n", n,
                        (int)MYNEWT_VAL(BLE_STORE_MAX_BONDS));
            return false;
        }
    }
    // BLE_HS_EALREADY: the device asked for security as it connected and
    // the stack is already pairing or encrypting; its BLE_EV_ENC follows.
    const int rc = ble_gap_security_initiate(conn);
    if (rc == BLE_HS_EALREADY) return true;
    if (rc != 0) {
        SLog.printf("[BLEPROTO] link %d: security failed to start: rc=%d\n", link, rc);
        return false;
    }
    return true;
}

// ── GATT discovery: MTU exchange, services, characteristics, descriptors ──
static void disc_end(int li, int status) {
    s_cen->links[li].disc = DISC_IDLE;
    s_cen->links[li].busy = false;
    cen_event(BLE_EV_DISCOVERED, li, status, 0, 0);
}

static int disc_svc_cb(uint16_t conn, const struct ble_gatt_error* err,
                       const struct ble_gatt_svc* svc, void* arg);
static int disc_chr_cb(uint16_t conn, const struct ble_gatt_error* err,
                       const struct ble_gatt_chr* chr, void* arg);
static int disc_dsc_cb(uint16_t conn, const struct ble_gatt_error* err, uint16_t chr_val,
                       const struct ble_gatt_dsc* dsc, void* arg);

static void disc_next_dsc(int li);

// The descriptors of the next characteristic that can have any.
static void disc_next_dsc(int li) {
    CenLink* L = &s_cen->links[li];
    BleGattEntry* t = s_cen->tables[li];
    while (L->disc_idx < L->chr_end) {
        const int j = L->disc_idx;
        const BleGattEntry& c = t[j];
        const BleGattEntry& s = t[c.parent];
        // The characteristic's descriptors lie after its value, up to the
        // next characteristic of the same service or the service's end.
        uint16_t end = s.end_handle;
        if (j + 1 < L->chr_end && t[j + 1].parent == c.parent) end = (uint16_t)(t[j + 1].end_handle - 1);
        if (end > c.handle) {
            const int rc = ble_gattc_disc_all_dscs(L->conn, c.handle, end, disc_dsc_cb,
                                                   (void*)(intptr_t)li);
            if (rc != 0) disc_end(li, rc);
            return;
        }
        L->disc_idx++;
    }
    disc_end(li, 0);
}

// The characteristics of the next service; after the last, the descriptors.
static void disc_next_chr(int li) {
    CenLink* L = &s_cen->links[li];
    BleGattEntry* t = s_cen->tables[li];
    if (L->disc_idx >= L->svc_n) {
        L->chr_end = L->count;
        L->disc = DISC_DSC;
        L->disc_idx = L->svc_n;
        disc_next_dsc(li);
        return;
    }
    const BleGattEntry& s = t[L->disc_idx];
    const int rc = ble_gattc_disc_all_chrs(L->conn, s.handle, s.end_handle, disc_chr_cb,
                                           (void*)(intptr_t)li);
    if (rc != 0) disc_end(li, rc);
}

// Every service, or the next listed one; after the last, the characteristics.
static void disc_next_svc(int li) {
    CenLink* L = &s_cen->links[li];
    int rc = 0;
    if (L->want_n == 0) {
        if (L->disc_idx > 0) goto chars;
        L->disc_idx = 1;
        rc = ble_gattc_disc_all_svcs(L->conn, disc_svc_cb, (void*)(intptr_t)li);
    } else {
        if (L->disc_idx >= L->want_n) goto chars;
        ble_uuid16_t u;
        memset(&u, 0, sizeof(u));
        u.u.type = BLE_UUID_TYPE_16;
        u.value = L->want[L->disc_idx++];
        rc = ble_gattc_disc_svc_by_uuid(L->conn, &u.u, disc_svc_cb, (void*)(intptr_t)li);
    }
    if (rc != 0) disc_end(li, rc);
    return;
chars:
    L->svc_n = L->count;
    L->disc = DISC_CHR;
    L->disc_idx = 0;
    disc_next_chr(li);
}

static int disc_mtu_cb(uint16_t conn, const struct ble_gatt_error* err, uint16_t mtu, void* arg) {
    (void)conn; (void)mtu;
    const int li = (int)(intptr_t)arg;
    if (!s_cen) return 0;
    if (err->status == BLE_HS_ENOTCONN) { disc_end(li, err->status); return 0; }
    // A peer that refuses the exchange keeps the default MTU (23).
    s_cen->links[li].disc = DISC_SVC;
    s_cen->links[li].disc_idx = 0;
    disc_next_svc(li);
    return 0;
}

static int disc_svc_cb(uint16_t conn, const struct ble_gatt_error* err,
                       const struct ble_gatt_svc* svc, void* arg) {
    (void)conn;
    const int li = (int)(intptr_t)arg;
    if (!s_cen) return 0;
    CenLink* L = &s_cen->links[li];
    if (err->status == 0) {
        if (L->count >= BLE_GATT_ENTRIES) { disc_end(li, BLE_HS_ENOMEM); return BLE_HS_ENOMEM; }
        BleGattEntry& e = s_cen->tables[li][L->count++];
        memset(&e, 0, sizeof(e));
        e.kind = BLE_GATT_SVC;
        e.parent = 0xFF;
        uuid_copy(&svc->uuid, &e);
        e.handle = svc->start_handle;
        e.end_handle = svc->end_handle;
        return 0;
    }
    if (err->status == BLE_HS_EDONE) disc_next_svc(li);
    else disc_end(li, err->status);
    return 0;
}

static int disc_chr_cb(uint16_t conn, const struct ble_gatt_error* err,
                       const struct ble_gatt_chr* chr, void* arg) {
    (void)conn;
    const int li = (int)(intptr_t)arg;
    if (!s_cen) return 0;
    CenLink* L = &s_cen->links[li];
    if (err->status == 0) {
        if (L->count >= BLE_GATT_ENTRIES) { disc_end(li, BLE_HS_ENOMEM); return BLE_HS_ENOMEM; }
        BleGattEntry& e = s_cen->tables[li][L->count++];
        memset(&e, 0, sizeof(e));
        e.kind = BLE_GATT_CHR;
        e.parent = (uint8_t)L->disc_idx;
        e.props = chr->properties;
        uuid_copy(&chr->uuid, &e);
        e.handle = chr->val_handle;
        e.end_handle = chr->def_handle;
        return 0;
    }
    if (err->status == BLE_HS_EDONE) {
        L->disc_idx++;
        disc_next_chr(li);
    } else {
        disc_end(li, err->status);
    }
    return 0;
}

static int disc_dsc_cb(uint16_t conn, const struct ble_gatt_error* err, uint16_t chr_val,
                       const struct ble_gatt_dsc* dsc, void* arg) {
    (void)conn; (void)chr_val;
    const int li = (int)(intptr_t)arg;
    if (!s_cen) return 0;
    CenLink* L = &s_cen->links[li];
    if (err->status == 0) {
        if (L->count >= BLE_GATT_ENTRIES) { disc_end(li, BLE_HS_ENOMEM); return BLE_HS_ENOMEM; }
        BleGattEntry& e = s_cen->tables[li][L->count++];
        memset(&e, 0, sizeof(e));
        e.kind = BLE_GATT_DSC;
        e.parent = (uint8_t)L->disc_idx;
        uuid_copy(&dsc->uuid, &e);
        e.handle = dsc->handle;
        return 0;
    }
    if (err->status == BLE_HS_EDONE) {
        L->disc_idx++;
        disc_next_dsc(li);
    } else {
        disc_end(li, err->status);
    }
    return 0;
}

bool ble_transport_gatt_discover(int link, const uint16_t* svc_uuid16s, int n) {
    if (!link_up(link)) {
        SLog.printf("[BLEPROTO] discover refused: link %d is not up\n", link);
        return false;
    }
    CenLink* L = &s_cen->links[link];
    if (L->busy) {
        SLog.printf("[BLEPROTO] discover refused: link %d has a GATT procedure running\n", link);
        return false;
    }
    if (n < 0 || n > DISC_UUIDS_MAX || (n > 0 && !svc_uuid16s)) {
        SLog.printf("[BLEPROTO] discover refused: %d service UUIDs (0 to %d)\n", n, DISC_UUIDS_MAX);
        return false;
    }
    L->busy = true;
    L->count = 0;
    L->svc_n = 0;
    L->chr_end = 0;
    L->want_n = n;
    for (int i = 0; i < n; i++) L->want[i] = svc_uuid16s[i];
    L->disc = DISC_MTU;
    L->disc_idx = 0;
    const int rc = ble_gattc_exchange_mtu(L->conn, disc_mtu_cb, (void*)(intptr_t)link);
    if (rc != 0) {
        L->disc = DISC_IDLE;
        L->busy = false;
        SLog.printf("[BLEPROTO] link %d: discovery failed to start: rc=%d\n", link, rc);
        return false;
    }
    return true;
}

int ble_transport_gatt_table(int link, BleGattEntry* out, int max) {
    if (!s_cen || link < 0 || link >= BLE_LINKS_MAX || !out || max <= 0) return 0;
    const CenLink& L = s_cen->links[link];
    if (L.busy) return 0;
    const int n = L.count < max ? L.count : max;
    memcpy(out, s_cen->tables[link], (size_t)n * sizeof(BleGattEntry));
    return n;
}

// ── Reads and writes ──
static int read_cb(uint16_t conn, const struct ble_gatt_error* err, struct ble_gatt_attr* attr,
                   void* arg) {
    (void)conn;
    const int li = (int)(intptr_t)arg;
    if (!s_cen) return 0;
    CenLink* L = &s_cen->links[li];
    if (err->status == 0 && attr) {
        const int len = OS_MBUF_PKTLEN(attr->om);
        const int room = BLE_GATT_VALUE_MAX - attr->offset;
        const int n = room <= 0 ? 0 : (len < room ? len : room);
        if (n > 0) os_mbuf_copydata(attr->om, 0, n, s_cen->values[li] + attr->offset);
        if (attr->offset + n > L->value_len) L->value_len = attr->offset + n;
        return 0;
    }
    const int status = err->status == BLE_HS_EDONE ? 0 : err->status;
    L->busy = false;
    cen_event(BLE_EV_READ, li, status, L->op_handle, (uint32_t)L->value_len);
    return 0;
}

bool ble_transport_gatt_read(int link, uint16_t handle) {
    if (!link_up(link)) {
        SLog.printf("[BLEPROTO] read refused: link %d is not up\n", link);
        return false;
    }
    CenLink* L = &s_cen->links[link];
    if (L->busy) {
        SLog.printf("[BLEPROTO] read refused: link %d has a GATT procedure running\n", link);
        return false;
    }
    L->busy = true;
    L->value_len = 0;
    L->op_handle = handle;
    const int rc = ble_gattc_read_long(L->conn, handle, 0, read_cb, (void*)(intptr_t)link);
    if (rc != 0) {
        L->busy = false;
        SLog.printf("[BLEPROTO] link %d: read failed to start: rc=%d\n", link, rc);
        return false;
    }
    return true;
}

int ble_transport_gatt_value(int link, uint8_t* buf, int max) {
    if (!s_cen || link < 0 || link >= BLE_LINKS_MAX || !buf || max <= 0) return 0;
    const CenLink& L = s_cen->links[link];
    if (L.busy) return 0;
    const int n = L.value_len < max ? L.value_len : max;
    memcpy(buf, s_cen->values[link], (size_t)n);
    return n;
}

static int write_cb(uint16_t conn, const struct ble_gatt_error* err, struct ble_gatt_attr* attr,
                    void* arg) {
    (void)conn; (void)attr;
    const int li = (int)(intptr_t)arg;
    if (!s_cen) return 0;
    CenLink* L = &s_cen->links[li];
    L->busy = false;
    cen_event(BLE_EV_WRITE, li, err->status, L->op_handle, 0);
    return 0;
}

bool ble_transport_gatt_write(int link, uint16_t handle, const uint8_t* data, int len,
                              bool with_response) {
    if (!link_up(link)) {
        SLog.printf("[BLEPROTO] write refused: link %d is not up\n", link);
        return false;
    }
    CenLink* L = &s_cen->links[link];
    const int room = (int)ble_att_mtu(L->conn) - 3;
    if (len < 0 || (len > 0 && !data) || len > room) {
        SLog.printf("[BLEPROTO] write refused: %d bytes, link %d takes at most %d\n", len, link, room);
        return false;
    }
    if (!with_response) {
        const int rc = ble_gattc_write_no_rsp_flat(L->conn, handle, data, (uint16_t)len);
        if (rc != 0) SLog.printf("[BLEPROTO] link %d: write failed: rc=%d\n", link, rc);
        return rc == 0;
    }
    if (L->busy) {
        SLog.printf("[BLEPROTO] write refused: link %d has a GATT procedure running\n", link);
        return false;
    }
    L->busy = true;
    L->op_handle = handle;
    const int rc = ble_gattc_write_flat(L->conn, handle, data, (uint16_t)len, write_cb,
                                        (void*)(intptr_t)link);
    if (rc != 0) {
        L->busy = false;
        SLog.printf("[BLEPROTO] link %d: write failed to start: rc=%d\n", link, rc);
        return false;
    }
    return true;
}

int ble_transport_event_read(BleEvent* out, int max) {
    if (!out || max <= 0) return 0;
    int n = 0;
    while (n < max) {
        bool got = false;
        portENTER_CRITICAL(&s_cen_mux);
        if (s_cen && s_cen->ev_lost) {
            memset(&out[n], 0, sizeof(out[n]));
            out[n].kind = BLE_EV_OVERFLOW;
            out[n].link = -1;
            out[n].value = s_cen->ev_lost;
            out[n].ms = (uint32_t)millis();
            s_cen->ev_lost = 0;
            got = true;
        } else if (s_cen && s_cen->ev_count > 0) {
            const int oldest = (s_cen->ev_head - s_cen->ev_count + BLE_CEN_RING) % BLE_CEN_RING;
            out[n] = s_cen->ring[oldest];
            s_cen->ev_count--;
            got = true;
            // The event that freed a link is read: the link may be handed
            // out again.
            const BleEvent& e = out[n];
            if ((e.kind == BLE_EV_DISCONNECT || (e.kind == BLE_EV_CONNECT && e.status != 0)) &&
                e.link >= 0 && e.link < BLE_LINKS_MAX)
                s_cen->links[e.link].held = false;
        }
        portEXIT_CRITICAL(&s_cen_mux);
        if (!got) break;
        n++;
    }
    return n;
}

// ── Bonds and their labels ──────────────────────────────────────────────────
// The bond store (NVS) holds addresses and keys only. The labels file keeps,
// per bond, the id of the protocol that held the slot when it was made and a
// label: L:/meshpunk/ble_bonds, one line per bond,
//     AA:BB:CC:DD:EE:FF <type> <owner or -> <label, to the end of the line>
// (addr[5] first). It is read on the loop task (at the first open of the
// stack, or the first ble_transport_tick), changed in RAM by any task
// inside s_lab_mux, and written by ble_transport_tick on the loop task.

#define BOND_LABELS MYNEWT_VAL(BLE_STORE_MAX_BONDS)
#define BOND_FILE   "/meshpunk/ble_bonds"

struct BondLabel {
    bool       used;
    ble_addr_t addr;
    char       owner[24];
    char       label[33];
};

static portMUX_TYPE s_lab_mux = portMUX_INITIALIZER_UNLOCKED;
static BondLabel    s_labels[BOND_LABELS];
static bool         s_labels_loaded = false;
static bool         s_labels_dirty = false;

static const char* slot_owner(void) {
    ProtoSlot* s = ble_slot();
    return s ? proto_slot_active(s) : "";
}

static void addr_text(const ble_addr_t* a, char* out) {
    static const char kDigits[] = "0123456789ABCDEF";
    for (int i = 0; i < 6; i++) {
        const uint8_t b = a->val[5 - i];
        out[3 * i]     = kDigits[b >> 4];
        out[3 * i + 1] = kDigits[b & 0x0F];
        out[3 * i + 2] = (i < 5) ? ':' : '\0';
    }
}

static int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool ble_transport_addr_parse(const char* text, uint8_t out[6]) {
    if (!text || strlen(text) < 17) return false;
    for (int i = 0; i < 6; i++) {
        const int hi = hex_digit(text[3 * i]);
        const int lo = hex_digit(text[3 * i + 1]);
        if (hi < 0 || lo < 0 || (i < 5 && text[3 * i + 2] != ':')) return false;
        out[5 - i] = (uint8_t)(hi * 16 + lo);
    }
    return true;
}

// Text up to 32 characters, control characters dropped.
static void label_copy(char* dst, size_t dst_sz, const char* src) {
    size_t n = 0;
    for (const char* c = src; *c && n + 1 < dst_sz; c++)
        if ((unsigned char)*c >= 0x20 && *c != 0x7F) dst[n++] = *c;
    dst[n] = '\0';
}

static BondLabel* label_find(const ble_addr_t* a) {
    for (int i = 0; i < BOND_LABELS; i++)
        if (s_labels[i].used && ble_addr_cmp(&s_labels[i].addr, a) == 0) return &s_labels[i];
    return nullptr;
}

static void labels_load(void) {
    if (s_labels_loaded) return;
    s_labels_loaded = true;
    File f = LittleFS.open(BOND_FILE, "r");
    if (!f) return;
    char line[96];
    int slot = 0;
    while (f.available() && slot < BOND_LABELS) {
        const size_t n = f.readBytesUntil('\n', line, sizeof(line) - 1);
        line[n] = '\0';
        if (n && line[n - 1] == '\r') line[n - 1] = '\0';
        BondLabel b;
        memset(&b, 0, sizeof(b));
        if (!ble_transport_addr_parse(line, b.addr.val) || line[17] != ' ') continue;
        char* p = line + 18;
        b.addr.type = (uint8_t)strtoul(p, &p, 10);
        if (*p != ' ') continue;
        p++;
        char* sp = strchr(p, ' ');
        if (sp) *sp = '\0';
        if (strcmp(p, "-") != 0) label_copy(b.owner, sizeof(b.owner), p);
        if (sp) label_copy(b.label, sizeof(b.label), sp + 1);
        b.used = true;
        portENTER_CRITICAL(&s_lab_mux);
        if (!label_find(&b.addr)) s_labels[slot++] = b;
        portEXIT_CRITICAL(&s_lab_mux);
    }
    f.close();
}

// owner / label NULL: kept as they are (empty for a new line).
static void labels_note(const ble_addr_t* addr, const char* owner, const char* label) {
    BondLabel b;
    memset(&b, 0, sizeof(b));
    if (owner) label_copy(b.owner, sizeof(b.owner), owner);
    if (label) label_copy(b.label, sizeof(b.label), label);
    bool full = false;
    portENTER_CRITICAL(&s_lab_mux);
    BondLabel* e = label_find(addr);
    if (!e) {
        for (int i = 0; i < BOND_LABELS && !e; i++)
            if (!s_labels[i].used) e = &s_labels[i];
        if (e) {
            memset(e, 0, sizeof(*e));
            e->used = true;
            e->addr = *addr;
            s_labels_dirty = true;
        }
    }
    if (e) {
        // A reconnect notes the same bond again: the file is written only
        // when a line changes.
        if (owner && strcmp(e->owner, b.owner) != 0) {
            memcpy(e->owner, b.owner, sizeof(e->owner));
            s_labels_dirty = true;
        }
        if (label && strcmp(e->label, b.label) != 0) {
            memcpy(e->label, b.label, sizeof(e->label));
            s_labels_dirty = true;
        }
    } else {
        full = true;
    }
    portEXIT_CRITICAL(&s_lab_mux);
    if (full) SLog.println("[BLEPROTO] bond labels: no free line, the label is not kept");
}

void ble_transport_bond_note(const uint8_t* addr, uint8_t addr_type) {
    if (!addr) return;
    ble_addr_t a;
    a.type = addr_type;
    memcpy(a.val, addr, 6);
    labels_note(&a, slot_owner(), nullptr);
}

int ble_transport_bond_list(BleBond* out, int max) {
    if (!BLEDevice::getInitialized()) {
        SLog.println("[BLEPROTO] bond list refused: the Bluetooth stack is down");
        return -1;
    }
    ble_addr_t peers[BOND_LABELS];
    int n = 0;
    const int rc = ble_store_util_bonded_peers(peers, &n, BOND_LABELS);
    if (rc != 0) {
        SLog.printf("[BLEPROTO] bond list failed: rc=%d\n", rc);
        return -1;
    }
    // Lines of bonds the store no longer has go.
    portENTER_CRITICAL(&s_lab_mux);
    for (int i = 0; i < BOND_LABELS; i++) {
        if (!s_labels[i].used) continue;
        bool kept = false;
        for (int k = 0; k < n && !kept; k++) kept = ble_addr_cmp(&s_labels[i].addr, &peers[k]) == 0;
        if (!kept) {
            s_labels[i].used = false;
            s_labels_dirty = true;
        }
    }
    portEXIT_CRITICAL(&s_lab_mux);
    int k = 0;
    for (int i = 0; i < n && out && k < max; i++) {
        BleBond& b = out[k++];
        memset(&b, 0, sizeof(b));
        memcpy(b.addr, peers[i].val, 6);
        b.addr_type = peers[i].type;
        struct ble_gap_conn_desc d;
        b.connected = ble_gap_conn_find_by_addr(&peers[i], &d) == 0;
        portENTER_CRITICAL(&s_lab_mux);
        const BondLabel* e = label_find(&peers[i]);
        if (e) {
            memcpy(b.owner, e->owner, sizeof(b.owner));
            memcpy(b.label, e->label, sizeof(b.label));
        }
        portEXIT_CRITICAL(&s_lab_mux);
    }
    return k;
}

bool ble_transport_bond_label(const uint8_t* addr, uint8_t addr_type, const char* text) {
    if (!addr || !text) return false;
    if (!BLEDevice::getInitialized()) {
        SLog.println("[BLEPROTO] bond label refused: the Bluetooth stack is down");
        return false;
    }
    ble_addr_t a;
    a.type = addr_type;
    memcpy(a.val, addr, 6);
    struct ble_store_key_sec key;
    memset(&key, 0, sizeof(key));
    key.peer_addr = a;
    struct ble_store_value_sec val;
    if (ble_store_read_peer_sec(&key, &val) != 0) {
        SLog.println("[BLEPROTO] bond label refused: no such bond");
        return false;
    }
    labels_note(&a, slot_owner(), text);
    return true;
}

bool ble_transport_bond_delete(const uint8_t* addr, uint8_t addr_type) {
    if (!addr) return false;
    if (!BLEDevice::getInitialized()) {
        SLog.println("[BLEPROTO] bond delete refused: the Bluetooth stack is down");
        return false;
    }
    ble_addr_t a;
    a.type = addr_type;
    memcpy(a.val, addr, 6);
    // Ends a connection to the peer, then deletes its keys.
    const int rc = ble_gap_unpair(&a);
    if (rc != 0) {
        SLog.printf("[BLEPROTO] bond delete failed: rc=%d\n", rc);
        return false;
    }
    portENTER_CRITICAL(&s_lab_mux);
    BondLabel* e = label_find(&a);
    if (e) {
        e->used = false;
        s_labels_dirty = true;
    }
    portEXIT_CRITICAL(&s_lab_mux);
    cen_event(BLE_EV_BONDS, -1, 0, 0, 0);
    return true;
}

int ble_transport_bond_capacity(void) { return MYNEWT_VAL(BLE_STORE_MAX_BONDS); }

void ble_transport_tick(void) {
    labels_load();
    BondLabel copy[BOND_LABELS];
    portENTER_CRITICAL(&s_lab_mux);
    const bool dirty = s_labels_dirty;
    if (dirty) {
        memcpy(copy, s_labels, sizeof(copy));
        s_labels_dirty = false;
    }
    portEXIT_CRITICAL(&s_lab_mux);
    if (!dirty) return;
    // Written whole to a temporary file and renamed over the old one, so a
    // reset mid-write leaves the old file.
    File f = LittleFS.open(BOND_FILE ".tmp", "w");
    if (!f) {
        SLog.println("[BLEPROTO] bond labels NOT saved: the file did not open");
        return;
    }
    bool ok = true;
    for (int i = 0; i < BOND_LABELS && ok; i++) {
        if (!copy[i].used) continue;
        char a[18];
        addr_text(&copy[i].addr, a);
        ok = f.printf("%s %u %s %s\n", a, (unsigned)copy[i].addr.type,
                      copy[i].owner[0] ? copy[i].owner : "-", copy[i].label) > 0;
    }
    f.close();
    if (!ok || !LittleFS.rename(BOND_FILE ".tmp", BOND_FILE)) {
        LittleFS.remove(BOND_FILE ".tmp");
        SLog.println("[BLEPROTO] bond labels NOT saved: the write failed");
    }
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
bool ble_transport_central_open(void) { return false; }
void ble_transport_central_close(void) {}
int  ble_transport_link_connect(const uint8_t*, uint8_t, uint32_t) { return -1; }
void ble_transport_link_disconnect(int) {}
bool ble_transport_link_info(int, BleLinkInfo*) { return false; }
bool ble_transport_link_secure(int) { return false; }
int  ble_transport_bond_list(BleBond*, int) { return -1; }
bool ble_transport_bond_label(const uint8_t*, uint8_t, const char*) { return false; }
bool ble_transport_bond_delete(const uint8_t*, uint8_t) { return false; }
int  ble_transport_bond_capacity(void) { return 0; }
void ble_transport_bond_note(const uint8_t*, uint8_t) {}
bool ble_transport_addr_parse(const char*, uint8_t*) { return false; }
bool ble_transport_gatt_discover(int, const uint16_t*, int) { return false; }
int  ble_transport_gatt_table(int, BleGattEntry*, int) { return 0; }
bool ble_transport_gatt_read(int, uint16_t) { return false; }
int  ble_transport_gatt_value(int, uint8_t*, int) { return 0; }
bool ble_transport_gatt_write(int, uint16_t, const uint8_t*, int, bool) { return false; }
int  ble_transport_event_read(BleEvent*, int) { return 0; }
void ble_transport_tick(void) {}

#endif
