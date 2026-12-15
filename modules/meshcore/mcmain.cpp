// meshcore.loraproto.elf — the MeshCore protocol package.
//
// lib/MeshCore core + Crypto compile and link against the host classes below
// (radio/clock/RNG/board over the LoraHostApi); punkmesh.cpp supplies the
// Mesh subclass (the_mesh) and mclua.cpp its Lua surface.
//
// Host classes:
//   McPolledRadio  mesh::Radio over the polled host radio ops — the package
//                  counterpart of src/radio/punk_polled_radio.h (R-1's
//                  hw-proven state machine, H->radio_* instead of radio_hal_*)
//   McClock        MillisecondClock over H->host.millis32
//   McRTC          RTCClock: reads the host clock; setCurrentTime routes to
//                  clock_suggest (the host authority decides — tier PHONE)
//   McRNG          mesh::RNG over the host TRNG
//   McBoard        MainBoard: battery via H->batt_mv; the transmit hooks are
//                  MainBoard's empty defaults (the host HAL runs the board's
//                  own hooks around every transmission: the Heltec V4's
//                  front-end switching); reboot is refused loudly — a
//                  protocol module must not restart the device.

#include "lora_proto_abi.h"
#include "mc_internal.h"
#include "boards/board_pins.h"   // MESHPUNK_BOARD_LABEL (shim)

#include <Mesh.h>

// SX126x IRQ register bits (the host's poll_irq returns the chip register,
// or 0 while none of TX_DONE / RX_DONE / HEADER_VALID is latched — see
// lora_proto_abi.h; values match RadioLib's RADIOLIB_SX126X_IRQ_*).
#define MC_IRQ_TX_DONE   0x0001u
#define MC_IRQ_RX_DONE   0x0002u
#define MC_IRQ_PREAMBLE  0x0004u
#define MC_IRQ_HDR_VALID 0x0010u
#define MC_IRQ_HDR_ERR   0x0020u

// ── mesh::Radio over the polled host ops ────────────────────────────────────
class McPolledRadio : public mesh::Radio {
    static const uint16_t NUM_FLOOR_SAMPLES = 64;   // RadioLibWrapper's values
    static const int      FLOOR_SAMPLING_THRESHOLD = 14;

    bool     _tx_wait = false;
    bool     _in_recv = false;   // module-tracked: it drives every transition
    uint32_t n_recv = 0, n_sent = 0, n_recv_errors = 0;
    int16_t  _noise_floor = 0;
    int16_t  _threshold = 0;
    uint16_t _num_floor_samples = 0;
    int32_t  _floor_sample_sum = 0;
    uint8_t  _sf = 10;              // as configured (packetScore)

    // Receive flags that stay set with no packet following them (MeshCore
    // 1.17.0's CustomSX1262::isReceiving(), over the polled host ops): a
    // PREAMBLE_DETECTED with no HEADER_VALID after the preamble's airtime,
    // or a HEADER_VALID with no RX_DONE after the longest payload's, is
    // cleared and the channel counts as free again; a HEADER_ERR clears the
    // three at once. The deadlines are upstream's defaults until applied().
    uint32_t _preamble_ms = 66;
    uint32_t _max_payload_ms = 3934;
    uint32_t _activity_at = 0;
    bool     _header_seen = false;
    // Clears by deadline, for one console line at most every 10 s.
    uint16_t _cleared_preamble = 0;
    uint16_t _cleared_header = 0;
    uint32_t _cleared_logged_at = 0;

    void noteCleared(bool header, uint32_t now) {
        if (header) _cleared_header++;
        else        _cleared_preamble++;
        if (_cleared_logged_at != 0 && now - _cleared_logged_at < 10000) return;
        MCH->host.log("meshcore package: receive flags cleared with no packet following: "
                      "preamble %u, header %u (since the last such line)",
                      (unsigned)_cleared_preamble, (unsigned)_cleared_header);
        _cleared_preamble = 0;
        _cleared_header = 0;
        _cleared_logged_at = now;
    }

    // Out of line on purpose: meshcore_hot.ld lists it for .iram.text, and
    // the IDF 5 toolchain (GCC 14.2.0) inlined it into its callers, leaving
    // no function for that list to place (GCC 8.4.0 emitted it out of line).
    // On a board whose radio IRQ line is a GPIO the host reports flags only
    // beside TX_DONE, RX_DONE or HEADER_VALID (lora_proto_abi.h), and the
    // SX1262 boards do not enable PREAMBLE_DETECTED: there the header
    // deadline is the one that acts.
    __attribute__((noinline)) bool isReceivingPacket() {
        const uint32_t irq = MCH->radio_poll_irq();
        const bool preamble = irq & MC_IRQ_PREAMBLE;
        const bool header   = irq & MC_IRQ_HDR_VALID;
        const uint32_t now  = MCH->host.millis32();
        if (irq & MC_IRQ_HDR_ERR) {
            MCH->radio_clear_irq(MC_IRQ_PREAMBLE | MC_IRQ_HDR_VALID | MC_IRQ_HDR_ERR);
            _activity_at = 0;
            _header_seen = false;
            return false;
        }
        if (!header && _header_seen) {
            // The header flag went (a receive was armed again).
            _activity_at = 0;
            _header_seen = false;
            return false;
        }
        if (header) {
            if (!_header_seen) {
                _header_seen = true;
                _activity_at = now;
            }
            if (now - _activity_at > _max_payload_ms) {
                MCH->radio_clear_irq(MC_IRQ_PREAMBLE | MC_IRQ_HDR_VALID | MC_IRQ_HDR_ERR);
                _activity_at = 0;
                _header_seen = false;
                noteCleared(true, now);
                return false;
            }
            return true;
        }
        if (preamble) {
            if (_activity_at == 0) _activity_at = now;
            if (now - _activity_at > _preamble_ms) {
                MCH->radio_clear_irq(MC_IRQ_PREAMBLE);
                _activity_at = 0;
                noteCleared(false, now);
                return false;
            }
            return true;
        }
        _activity_at = 0;
        _header_seen = false;
        return false;
    }

public:
    // The settings the host has just programmed (radio_config): the
    // spreading factor (packetScore) and the receive-flag deadlines,
    // MeshCore's RadioLibWrapper::calcMaxPacketMillis at the preamble this
    // package sends: the preamble deadline is the airtime of the preamble,
    // sync word, start of frame and header; the payload deadline the
    // airtime of the largest packet less that, scaled to coding rate 4/8.
    void applied(uint8_t sf, float bw_khz, uint8_t cr, uint16_t preamble_symbols) {
        _sf = sf;
        const uint32_t tsym_us = (uint32_t)((float)((uint32_t)10000 << sf) / (bw_khz * 10.0f));
        const uint32_t coeff_x4 = (sf == 5 || sf == 6) ? 25 : 17;
        const uint32_t preamble_us = (((uint32_t)preamble_symbols + 8) * 4 + coeff_x4) * tsym_us / 4;
        const uint32_t total_us = MCH->radio_time_on_air_ms(MAX_TRANS_UNIT) * 1000;
        // 4 s when the largest packet's airtime is not above the preamble's
        // (no real setting).
        uint32_t payload_us = total_us > preamble_us ? total_us - preamble_us : 4000000;
        if (cr >= 5 && cr < 8) payload_us = payload_us * 8 / cr;
        _preamble_ms = (preamble_us + 999) / 1000;
        _max_payload_ms = (payload_us + 999) / 1000;
        _activity_at = 0;
        _header_seen = false;
        MCH->host.log("meshcore package: receive flag deadlines: preamble %u ms, payload %u ms",
                      (unsigned)_preamble_ms, (unsigned)_max_payload_ms);
    }

    // The chip was put in standby outside the transitions below
    // (mc_apply_radio_params): the next recvRaw() restarts receive.
    void onStandby() { _in_recv = false; }

    void begin() override {
        _noise_floor = 0;
        _threshold = 0;
        _num_floor_samples = 0;
        _floor_sample_sum = 0;
    }

    int recvRaw(uint8_t* bytes, int sz) override {
        if (_tx_wait) return 0;
        int len = 0;
        if (MCH->radio_poll_irq() & MC_IRQ_RX_DONE) {
            int r = MCH->radio_read_packet(bytes, sz);   // re-arms RX either way
            _in_recv = true;
            if (r > 0) { n_recv++; len = r; }
            else       { n_recv_errors++; }
        } else if (!_in_recv) {
            _in_recv = MCH->radio_start_receive();
        }
        return len;
    }

    bool startSendRaw(const uint8_t* bytes, int len) override {
        if (MCH->radio_start_send(bytes, len)) {
            _tx_wait = true;
            _in_recv = false;
            return true;
        }
        _in_recv = MCH->radio_start_receive();
        return false;
    }

    bool isSendComplete() override {
        if (!_tx_wait) return false;
        if (MCH->radio_poll_irq() & MC_IRQ_TX_DONE) {
            n_sent++;
            return true;
        }
        return false;
    }

    void onSendFinished() override {
        _tx_wait = false;
        MCH->radio_send_finished();   // finishTransmit (clears IRQ) + re-enter RX
        _in_recv = true;
    }

    bool isInRecvMode() const override { return _in_recv && !_tx_wait; }

    bool isReceiving() override {
        if (isReceivingPacket()) return true;
        return _threshold != 0 &&
               MCH->radio_current_rssi() > _noise_floor + _threshold;
    }

    uint32_t getEstAirtimeFor(int len_bytes) override {
        return MCH->radio_time_on_air_ms(len_bytes);
    }

    float packetScore(float snr, int packet_len) override {
        static const float snr_threshold[] = { -7.5f, -10.0f, -12.5f,
                                               -15.0f, -17.5f, -20.0f };
        if (_sf < 7 || _sf > 12) return 0.0f;
        if (snr < snr_threshold[_sf - 7]) return 0.0f;
        float success = (snr - snr_threshold[_sf - 7]) / 10.0f;
        float collision_penalty = 1.0f - (packet_len / 256.0f);
        float score = success * collision_penalty;
        if (score < 0.0f) score = 0.0f;
        if (score > 1.0f) score = 1.0f;
        return score;
    }

    void loop() override {
        if (!_tx_wait && _num_floor_samples < NUM_FLOOR_SAMPLES) {
            if (!isReceivingPacket()) {
                int rssi = (int)MCH->radio_current_rssi();
                if (rssi < _noise_floor + FLOOR_SAMPLING_THRESHOLD) {
                    _num_floor_samples++;
                    _floor_sample_sum += rssi;
                }
            }
        } else if (_num_floor_samples >= NUM_FLOOR_SAMPLES &&
                   _floor_sample_sum != 0) {
            _noise_floor = (int16_t)(_floor_sample_sum / NUM_FLOOR_SAMPLES);
            if (_noise_floor < -120) _noise_floor = -120;
            _floor_sample_sum = 0;
        }
    }

    int getNoiseFloor() const override { return _noise_floor; }

    void triggerNoiseFloorCalibrate(int threshold) override {
        _threshold = (int16_t)threshold;
        if (_num_floor_samples >= NUM_FLOOR_SAMPLES) {
            _num_floor_samples = 0;
            _floor_sample_sum = 0;
        }
    }

    void resetAGC() override {
        uint32_t irq = MCH->radio_poll_irq();
        if (irq & (MC_IRQ_RX_DONE | MC_IRQ_TX_DONE |
                   MC_IRQ_PREAMBLE | MC_IRQ_HDR_VALID)) return;
        MCH->radio_reset_agc();
        _noise_floor = 0;
        _num_floor_samples = 0;
        _floor_sample_sum = 0;
        _in_recv = MCH->radio_start_receive();
    }

    float getLastRSSI() const override { return MCH->radio_last_rssi(); }
    float getLastSNR() const override { return MCH->radio_last_snr(); }
};

// ── Clock / RNG / board over the host ───────────────────────────────────────
class McRTC : public mesh::RTCClock {
public:
    uint32_t getCurrentTime() override { return MCH->host.clock_now(); }
    void setCurrentTime(uint32_t t) override {
        // Companion/CLI time-set path; the host clock authority arbitrates
        // (tier 2 = phone-grade, GPS and manual outrank).
        MCH->clock_suggest(t, 2);
    }
};

class McBoard : public mesh::MainBoard {
public:
    uint16_t getBattMilliVolts() override { return MCH->batt_mv(); }
    const char* getManufacturerName() const override { return "Meshpunk"; }
    void reboot() override { MCH->host.log("REFUSED: protocol module reboot request"); }
    uint8_t getStartupReason() const override { return BD_STARTUP_NORMAL; }
};

static McPolledRadio s_radio;
static McRTC         s_rtc;
static McBoard       s_board;

// ── PunkMesh — the protocol itself ──────────────────────────────────────────
#include "punkmesh.h"
#include "shim/meshpunk_sync.h"   // RxEvent + the module-owned queue

// punkmesh.cpp's extern (main.cpp's global in the firmware): defined HERE —
// the package owns its protocol object. Allocated from the pool at init
// (operator new → mem_alloc).
PunkMesh* the_mesh = nullptr;

// Set by mc_start, whose begin() loads the saved prefs.
static bool s_started = false;

// The companion dispatch point (ble_companion.h iface): owned by THIS elf so
// PunkMesh's RX pushes never import the optional companion elf — that elf
// imports this global and sets it while attached.
class BleCompanionIface;
BleCompanionIface* ble_companion = nullptr;

// Unseeded ON PURPOSE: StdRNG wraps ::random(), which is the host TRNG via
// the shim; seeding would switch it to a PRNG (the firmware-side lesson).
static StdRNG          fast_rng;
static SimpleMeshTables tables;

// The MeshCore wire contract, programmed by the host HAL. Sync word 0x12
// (RadioLib's private-network value). Preamble: MeshCore sends 32 symbols at
// SF 8 and below and 16 above (lib/MeshCore helpers/radiolib
// RadioLibWrappers.h preambleLengthForSF; its releases before v1.16.0 sent
// 16 at every SF). The LR20xx datasheet (rev 2.2 section 9.2.1) asks for the
// same preamble on both sides: with 8 programmed the T-Display P4's LR2021
// decoded 1 of 163 frames sent with 16, with 16 127 of 130. At SF 7 that
// LR2021 decodes frames sent with 32 while 16 is programmed, and frames sent
// with 16 while 32 is programmed
// (dev_docs/measurements/2026-12-15_lr2021_preamble_16_vs_32.md).
#define MC_SYNC_WORD    0x12
static uint16_t mc_preamble_len(uint8_t sf) { return sf <= 8 ? 32 : 16; }

// ── LoraProtoOps ────────────────────────────────────────────────────────────
// host: the firmware's const LoraHostApi*; dir: this module's install folder
// (unused).
static bool mc_init(const void* host, const char* dir) {
    (void)dir;
    const LoraHostApi* api = (const LoraHostApi*)host;
    if (!api || api->host.abi < LORA_PROTO_ABI_VERSION) return false;
    MCH = api;

    // RX→UI events (drained by lua_tick), passed task to task only. A static
    // queue: its storage, 32 x sizeof(RxEvent), and FreeRTOS's control block
    // both come from the host's mem_alloc, so the queue lies inside this
    // module's memory block. mc_stop deletes it.
    uint8_t* q_storage = (uint8_t*)MCH->host.mem_alloc(32 * sizeof(RxEvent));
    void*    q_ctrl    = MCH->host.mem_alloc(proto_queue_ctrl_bytes());
    if (!q_storage || !q_ctrl) return false;
    rx_event_queue = xQueueGenericCreateStatic(32, sizeof(RxEvent), q_storage, q_ctrl,
                                               queueQUEUE_TYPE_BASE);
    if (!rx_event_queue) return false;

    // MeshCore's data lives at the MESH-STORAGE ROOT (zero migration: the
    // package finds everything the built-in wrote). The LoRa slot hands the
    // root as host.data_dir() for this package; stripping a "/meshcore" tail
    // is a belt for a host that hands the generic per-id dir.
    static char root[128];
    snprintf(root, sizeof(root), "%s", MCH->host.data_dir());
    size_t rl = strlen(root);
    const char* tail = "/meshcore";
    size_t tl = strlen(tail);
    if (rl > tl && strcmp(root + rl - tl, tail) == 0) root[rl - tl] = '\0';

    the_mesh = new PunkMesh(s_radio, fast_rng, s_rtc, tables);
    the_mesh->setStorage(strncmp(root, "/sd", 3) == 0 ? &SD : &LittleFS, root);
    MCH->host.log("meshcore package: init (data root %s)", root);
    return true;
}

static bool mc_start(void) {
    // The firmware MESHCORE INIT sequence, over the host ops: prefs load in
    // begin() FIRST (radio params come from _prefs — configuring earlier
    // programs constructor defaults), then params, boost, RX.
    s_started = true;
    the_mesh->begin();
    the_mesh->showWelcome();

    uint8_t sf = the_mesh->getSpreadingFactorPref();
    bool ok = MCH->radio_config(the_mesh->getFreqPref(),
                                the_mesh->getBandwidthPref(),
                                sf,
                                the_mesh->getCodingRatePref(),
                                (int8_t)the_mesh->getTxPowerPref(),
                                true, MC_SYNC_WORD, mc_preamble_len(sf));
    s_radio.applied(sf, the_mesh->getBandwidthPref(), the_mesh->getCodingRatePref(),
                    mc_preamble_len(sf));
    if (the_mesh->_prefs.rx_boost) MCH->radio_set_rx_boost(true);
    bool rx = MCH->radio_start_receive();
    MCH->host.log("meshcore package: start config=%d rx=%d node='%s'",
                  (int)ok, (int)rx, the_mesh->_prefs.node_name);
    return ok && rx;
}

static void mc_loop(void) {
    if (the_mesh) the_mesh->loop();
}

// The end of this load's run (lora_proto_abi.h): what is not on the drive
// yet is saved, the chip is left in standby and the RX event queue, the one
// kernel object this module makes, is deleted. Events still in the queue are
// dropped (their messages are in the store already). MeshCore's objects have
// no destructors: they, and everything else this module allocated, lie in
// the module's memory block, which the firmware returns after the unload.
static void mc_stop(void) {
    if (!the_mesh) return;
    the_mesh->flushForShutdown();
    MCH->radio_standby();
    if (ble_companion) {
        MCH->host.log("meshcore package: stopped with the companion still attached");
    }
    if (rx_event_queue) {
        vQueueDelete(rx_event_queue);
        rx_event_queue = nullptr;
    }
    the_mesh = nullptr;
    s_started = false;
}

static void mc_flush(void) {
    if (the_mesh) the_mesh->flushForShutdown();
}

// Generic name-keyed send/peer surface — same logic the deleted built-in
// vtable had, the_mesh being module-local here.
static bool mc_send_channel_text(const char* channel, const char* text) {
    if (!the_mesh || !channel || !text) return false;
    int idx = -1;
    for (int i = 0; i < MAX_GROUP_CHANNELS; i++) {
        ChannelDetails cd;
        if (the_mesh->getChannel(i, cd) && strcmp(cd.name, channel) == 0) { idx = i; break; }
    }
    if (idx < 0) return false;
    uint32_t ts = the_mesh->getRTCClock()->getCurrentTime();
    return the_mesh->sendAndPersistChannelMsg(idx, ts, text, strlen(text));
}

static bool mc_send_text(const char* peer, const char* text) {
    if (!the_mesh || !peer || !text) return false;
    ContactInfo* recipient = the_mesh->searchContactsByPrefix(peer);
    if (!recipient) return false;
    uint32_t ts = the_mesh->getRTCClock()->getCurrentTime();
    auto r = the_mesh->sendAndPersistDM(*recipient, ts, 0, text);
    return r.code != MSG_SEND_FAILED;
}

static int mc_get_peers(LoraProtoPeer* out, int max) {
    if (!the_mesh || !out || max <= 0) return 0;
    int n = the_mesh->getNumContacts();
    int filled = 0;
    for (int i = 0; i < n && filled < max; i++) {
        ContactInfo c;
        if (!the_mesh->liveContactAt(i, c)) continue;
        LoraProtoPeer& p = out[filled++];
        memset(&p, 0, sizeof(p));
        static const char* HEXC = "0123456789ABCDEF";
        for (int b = 0; b < 6; b++) {
            p.id[b * 2]     = HEXC[c.id.pub_key[b] >> 4];
            p.id[b * 2 + 1] = HEXC[c.id.pub_key[b] & 0x0F];
        }
        p.id[12] = '\0';
        strncpy(p.name, c.name, sizeof(p.name) - 1);
        p.last_heard = c.lastmod;   // our clock (last_advert_timestamp is theirs)
        p.snr = 0; p.rssi = 0;
    }
    return filled;
}

// Live radio reconfiguration for the settings bindings (mclua.cpp's
// radio_apply_* divergences call these). mesh_lock blocks the dispatcher
// (its loop runs under the mesh mutex) across the standby+config pair —
// the atomicity the firmware version got from holding SPI_LOCK. radio_config()
// leaves the chip in standby; onStandby() clears the wrapper's receive state,
// so the dispatcher's next recvRaw re-arms RX with the new params. A
// transmission the standby cut off ends through the dispatcher's send timeout
// (onSendFinished() re-enters RX).
void mc_apply_radio_params(float freq, float bw, uint8_t sf, uint8_t cr,
                           int8_t tx_dbm) {
    mesh_lock();
    MCH->radio_standby();
    MCH->radio_config(freq, bw, sf, cr, tx_dbm, true,
                      MC_SYNC_WORD, mc_preamble_len(sf));
    s_radio.applied(sf, bw, cr, mc_preamble_len(sf));
    s_radio.onStandby();
    mesh_unlock();
}

// The package Lua surface (mclua.cpp): every _mesh_* binding + the RX drain.
extern void mc_lua_register(lua_State* L);
extern void mc_drain_rx_events(lua_State* L);

static void mc_lua_open(void* L) {
    mc_lua_register((lua_State*)L);
    MCH->host.log("meshcore package: %s", "_mesh_ bindings registered");
}

static void mc_lua_tick(void* L) {
    mc_drain_rx_events((lua_State*)L);
}

static int mc_get_config(const char* key, char* out, int out_sz) {
    (void)key; (void)out; (void)out_sz;
    return 0;   // rich config flows through the lua_open bindings (5d)
}

// Radiated TX-power cap, forwarded by the host at boot ("max_tx_dbm" —
// per-board build flag, 20 tdeck / 22 heltec). The baked MAX_LORA_TX_POWER
// is only the fallback under a firmware that predates the key. Consumed by
// ble_companion.cpp (DEVICE_INFO cap byte + the set-power clamp).
int8_t mc_max_tx_dbm = MAX_LORA_TX_POWER;

// Board label (the firmware's board_pins.h, per board), forwarded by the
// host BEFORE start ("board_label"): names the default node ("Meshpunk
// <label>") and the BLE companion's model name. The shim label stands under
// a firmware that predates the key.
char mc_board_label[24] = MESHPUNK_BOARD_LABEL;

static bool mc_set_config(const char* key, const char* val) {
    if (!key || !val) return false;
    // Refused after start: begin() has loaded the saved node name by then,
    // and the label only ever sets the default.
    if (strcmp(key, "board_label") == 0) {
        if (!the_mesh || s_started || !val[0]) return false;
        snprintf(mc_board_label, sizeof(mc_board_label), "%s", val);
        snprintf(the_mesh->_prefs.node_name, sizeof(the_mesh->_prefs.node_name),
                 "Meshpunk %s", mc_board_label);
        return true;
    }
    // BLE companion sync backlog cap (0 = serve whole files). The host
    // forwards its persisted pref here at boot and on Settings change —
    // the config seam is the only way into a protocol module.
    if (strcmp(key, "ble_sync_max") == 0) {
        if (!the_mesh) return false;
        unsigned long v = strtoul(val, nullptr, 10);
        if (v > 5000) v = 5000;
        the_mesh->_ble_sync_max_per_channel = (uint16_t)v;
        return true;
    }
    if (strcmp(key, "max_tx_dbm") == 0) {
        long v = strtol(val, nullptr, 10);
        if (v < 1 || v > 30) return false;   // implausible cap: refuse loudly
        mc_max_tx_dbm = (int8_t)v;
        return true;
    }
    // SD card wear protection: the host's flush time in seconds while its
    // write queue runs, 0 otherwise. Contact saves follow it
    // (PunkMesh::setSdWearSecs). The host sends it at boot and on every change.
    if (strcmp(key, "sd_wear") == 0) {
        if (!the_mesh) return false;
        unsigned long v = strtoul(val, nullptr, 10);
        if (v > 3600) return false;   // the host clamps to 60..3600
        the_mesh->setSdWearSecs((uint32_t)v);
        return true;
    }
    return false;
}

// The build this module is (proto_abi.h): build.ps1 passes MC_PAIR_ID, made
// from the package's sources, to this elf and to the companion elf. The
// firmware links the companion against this module only when the companion's
// proto_needs names this string.
#define MC_STR2(x) #x
#define MC_STR(x)  MC_STR2(x)
extern "C" const char proto_pair[] = MC_STR(MC_PAIR_ID);

// The heap this protocol allocates through host.mem_alloc, in KB
// (lora_proto_abi.h). Measured with MAX_CONTACTS 500 on the Wio Tracker L2:
// 374 KB in init() (the mesh object, the packet pool, the 192 KB archive
// index, the RX queue), 80 KB more once the phone companion has started (its
// handler and sync buffers come through this module's allocator), 456 KB at
// the most in use.
extern "C" const uint32_t proto_heap_kb = 512;

extern "C" const LoraProtoOps loraproto_ops = {
    {
        LORA_PROTO_ABI_VERSION,
        "meshcore",
        "MeshCore",
        nullptr,                 // needs: depends on no other protocol
        mc_init,
        mc_start,
        mc_loop,
        mc_stop,
        mc_flush,
        mc_lua_open,
        nullptr,                 // lua_close: no lua_State held (drain gets L
                                 // per tick; queued events wait for rebuild,
                                 // the firmware's exact ELF-run behavior)
        mc_lua_tick,
    },
    mc_send_channel_text,
    mc_send_text,
    mc_get_peers,
    mc_get_config,
    mc_set_config,
    nullptr, nullptr,            // prepare_sleep, note_wake (polled model)
};
