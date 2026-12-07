// spectrum_nrf24.cpp — the nRF24 slot's spectrum protocol,
// spectrum.nrf24proto.rv32.elf (T-Display P4 keyboard, README.md). It steps
// the receiver over the 126 channels of 2400-2525 MHz and counts, per
// channel, how often the chip's received-power detector was set. The chip
// reports no level, only that bit.
//
// Datasheet: Nordic nRF24L01+ Product Specification v1.0 ("PS"). Commands:
// R_REGISTER 000A AAAA, W_REGISTER 001A AAAA (in power down and standby
// only); the register map is PS Table 28. RPD (register 0x09 bit 0) is set
// while the received power is above -64 dBm and is valid Tstby2a +
// Tdelay_AGC = 130 + 40 us after RX starts (PS 6.4).

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "kbd_proto_abi.h"
#include "spectrum.h"

static const Nrf24HostApi* H = nullptr;

#define NRF_R_REGISTER     0x00
#define NRF_W_REGISTER     0x20
#define NRF_NOP            0xFF
#define NRF_CONFIG         0x00
#define NRF_EN_AA          0x01
#define NRF_RF_CH          0x05
#define NRF_RF_SETUP       0x06
#define NRF_STATUS         0x07
#define NRF_RPD            0x09
#define NRF_CONFIG_RX      0x0B      // EN_CRC, PWR_UP, PRIM_RX: a receiver
#define NRF_RF_SETUP_RX    0x06      // 1 Mbps, RF_PWR 11, no test bits
#define NRF_STATUS_FLAGS   0x70      // RX_DR, TX_DS, MAX_RT: written 1 to clear
#define NRF_CHANNELS       126       // RF_CH 0-125: 2400-2525 MHz (PS 6.3)
// Tpd2stby, power down to standby: 4.5 ms is the table's largest (PS Table
// 16, a crystal of 90 mH); the module's crystal is not known.
#define NRF_TPD2STBY_US    4500
#define NRF_RPD_WAIT_US    170
// Channels measured in one loop() call: 12 take about 2.7 ms (126 took 28 ms
// on the T-Display P4).
#define NRF_PER_LOOP       12
// A window (the time between two reads) counts at most this many passes
// over the channels: a count fits a byte.
#define NRF_PASSES_MAX     255

static bool    s_started = false;        // start() returned true
static bool    s_running = false;        // _spec_nrf24_start to _spec_nrf24_stop
static uint8_t s_ch = 0;                 // the next channel of the running pass
static uint8_t s_cur[NRF_CHANNELS];      // the running pass: 1 where RPD was set
static uint8_t s_passes = 0;             // whole passes in this window
static uint8_t s_hits[NRF_CHANNELS];     // passes of this window with RPD 1, per channel
static uint32_t s_fails = 0;             // transfers that failed since _start

static bool nrf_write(uint8_t reg, uint8_t val) {
    const uint8_t tx[2] = { (uint8_t)(NRF_W_REGISTER | reg), val };
    return H->xfer(tx, nullptr, 2);
}

static bool nrf_read(uint8_t reg, uint8_t* val) {
    const uint8_t tx[2] = { (uint8_t)(NRF_R_REGISTER | reg), NRF_NOP };
    uint8_t rx[2] = { 0, 0 };
    if (!H->xfer(tx, rx, 2)) return false;
    *val = rx[1];
    return true;
}

// One RPD sample on channel ch (PS 6.4): CE low (standby-I, where RF_CH may
// be written), RF_CH, CE high (RX), the 170 us wait, RPD, CE low.
static bool nrf_rpd(uint8_t ch, uint8_t* rpd) {
    H->ce_set(false);
    if (!nrf_write(NRF_RF_CH, ch)) return false;
    H->ce_set(true);
    H->host.delay_us(NRF_RPD_WAIT_US);
    uint8_t v = 0;
    const bool ok = nrf_read(NRF_RPD, &v);
    H->ce_set(false);
    *rpd = (uint8_t)(v & 0x01);
    return ok;
}

// A window holds whole passes only: the running pass is counted into it
// when its last channel has been sampled.
static void window_clear(void) {
    s_passes = 0;
    memset(s_hits, 0, sizeof(s_hits));
}

// ── Bindings ────────────────────────────────────────────────────────────────

// _spec_nrf24_info() -> { id, slot, abi, running, channels = 126, f0 = 2400,
// step = 1 } (MHz).
static int sp_info(void* Lv) {
    lua_State* L = (lua_State*)Lv;
    lua_createtable(L, 0, 7);
    sp_set_str(L, "id", SPECTRUM_ID);
    sp_set_str(L, "slot", "nrf24");
    sp_set_int(L, "abi", NRF24_PROTO_ABI_VERSION);
    sp_set_bool(L, "running", s_running);
    sp_set_int(L, "channels", NRF_CHANNELS);
    sp_set_int(L, "f0", 2400);
    sp_set_int(L, "step", 1);
    return 1;
}

// _spec_nrf24_start() -> true, or nil and a reason. The counts start empty.
static int sp_start(void* Lv) {
    lua_State* L = (lua_State*)Lv;
    if (!s_started) return sp_fail(L, "the chip did not start");
    window_clear();
    s_ch = 0;
    s_fails = 0;
    s_running = true;
    lua_pushboolean(L, 1);
    return 1;
}

// _spec_nrf24_read() -> { running, passes, hits, fails }: passes = the
// passes over the 126 channels that ended since the last read (at most 255;
// the sampling stops there until the next read; 0 when none ended), hits =
// 126 bytes, how many of those passes found RPD set on each channel. The
// read starts a new window; the pass under way goes on and counts in it.
static int sp_read(void* Lv) {
    lua_State* L = (lua_State*)Lv;
    lua_createtable(L, 0, 4);
    sp_set_bool(L, "running", s_running);
    sp_set_int(L, "passes", s_passes);
    sp_set_bytes(L, "hits", s_hits, sizeof(s_hits));
    sp_set_int(L, "fails", (lua_Integer)s_fails);
    window_clear();
    return 1;
}

// _spec_nrf24_stop() -> true. CE is low between samples, so the chip is in
// standby-I from the next loop() on.
static int sp_stop(void* Lv) {
    lua_State* L = (lua_State*)Lv;
    s_running = false;
    lua_pushboolean(L, 1);
    return 1;
}

// ── The protocol ────────────────────────────────────────────────────────────

static bool sp_init(const void* host, const char* dir) {
    (void)dir;
    const Nrf24HostApi* h = (const Nrf24HostApi*)host;
    if (!h || h->host.abi < NRF24_PROTO_ABI_VERSION) return false;
    H = h;
    s_started = false;
    s_running = false;
    return true;
}

// The chip is powered down here and keeps whatever registers the last user
// wrote (kbd_proto_abi.h): every register the sampling relies on is written.
// CE low first (W_REGISTER in power down and standby only); EN_AA 0 (no
// acknowledge transmissions, PS 7.4.1); RF_SETUP 1 Mbps, no test bits; the
// interrupt flags cleared; CONFIG power up as a receiver; then Tpd2stby. CE
// stays low: standby-I.
static bool sp_start_proto(void) {
    H->ce_set(false);
    if (!nrf_write(NRF_EN_AA, 0x00) || !nrf_write(NRF_RF_SETUP, NRF_RF_SETUP_RX) ||
        !nrf_write(NRF_STATUS, NRF_STATUS_FLAGS) || !nrf_write(NRF_CONFIG, NRF_CONFIG_RX)) {
        H->host.log("spectrum: start: register write failed");
        return false;
    }
    sp_wait_us(&H->host, NRF_TPD2STBY_US);
    s_started = true;
    H->host.log("spectrum: started, receiver in standby-I");
    return true;
}

// Up to NRF_PER_LOOP channels a call while a sweep runs and the window is
// not full.
static void sp_loop(void) {
    if (!s_running || s_passes >= NRF_PASSES_MAX) return;
    for (int i = 0; i < NRF_PER_LOOP; i++) {
        uint8_t rpd = 0;
        if (!nrf_rpd(s_ch, &rpd)) {
            s_fails++;
            rpd = 0;
        }
        s_cur[s_ch] = rpd;
        if (++s_ch >= NRF_CHANNELS) {
            s_ch = 0;
            for (int c = 0; c < NRF_CHANNELS; c++) s_hits[c] = (uint8_t)(s_hits[c] + s_cur[c]);
            if (++s_passes >= NRF_PASSES_MAX) return;
        }
    }
}

// CE low: standby-I. The firmware powers the chip down right after stop()
// (kbd_proto_abi.h THE CHIP).
static void sp_stop_proto(void) {
    s_running = false;
    s_started = false;
    H->ce_set(false);
}

static void sp_lua_open(void* L) {
    H->host.lua_bind(L, "_spec_nrf24_info", sp_info);
    H->host.lua_bind(L, "_spec_nrf24_start", sp_start);
    H->host.lua_bind(L, "_spec_nrf24_read", sp_read);
    H->host.lua_bind(L, "_spec_nrf24_stop", sp_stop);
}

extern "C" const Nrf24ProtoOps nrf24proto_ops = {
    NRF24_PROTO_ABI_VERSION,
    SPECTRUM_ID,
    SPECTRUM_NAME,
    nullptr,            // needs: none
    sp_init,
    sp_start_proto,
    sp_loop,
    sp_stop_proto,
    nullptr,            // flush: nothing to persist
    sp_lua_open,
    nullptr,            // lua_close: no reference to a Lua state is kept
    nullptr,            // lua_tick
};
