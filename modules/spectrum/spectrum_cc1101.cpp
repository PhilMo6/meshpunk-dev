// spectrum_cc1101.cpp — the CC1101 slot's spectrum protocol,
// spectrum.cc1101proto.rv32.elf (T-Display P4 keyboard, README.md). It
// sweeps the CC1101's receiver over a range inside one of its three bands
// and keeps the RSSI of each step.
//
// Datasheet: TI SWRS061I ("DS"); errata TI SWRZ020E ("ER"); design note
// DN505 (SWRA114D). The register and strobe numbers are DS Tables 42-44;
// the header byte is bit 7 read, bit 6 burst, bits 5:0 the address
// (DS 10.2). A status register (0x30-0x3D) is read with the burst bit set.
// The receiver runs at the chip's reset configuration (203 kHz filter,
// 2-FSK, 115 kBaud, IF 381 kHz; DS p.75-77) except for the registers start()
// writes.

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "kbd_proto_abi.h"
#include "spectrum.h"

static const Cc1101HostApi* H = nullptr;

#define CC_READ            0x80
#define CC_BURST           0x40
#define CC_IOCFG2          0x00
#define CC_IOCFG0          0x02
#define CC_PKTCTRL0        0x08
#define CC_FREQ2           0x0D      // FREQ2, FREQ1, FREQ0: 0x0D-0x0F
#define CC_MDMCFG2         0x12
#define CC_FSCAL1          0x25
#define CC_RSSI            0x34
#define CC_MARCSTATE       0x35      // bits 4:0 the state (DS 29.3)
#define CC_SRES            0x30      // reset the chip
#define CC_SCAL            0x33      // calibrate the synthesizer, from IDLE
#define CC_SRX             0x34
#define CC_SIDLE           0x36
#define CC_MS_IDLE         0x01
#define CC_MS_RX           0x0D
// A GDO pin held low: "HW to 0" (DS Table 41).
#define CC_GDO_LOW         0x2F
// PKTCTRL0: asynchronous serial mode (PKT_FORMAT 3), no whitening, no CRC,
// infinite packet length (DS p.74).
#define CC_PKTCTRL0_ASYNC  0x32
// MDMCFG2: 2-FSK, no preamble / sync word search (SYNC_MODE 000, DS p.77).
#define CC_MDMCFG2_NO_SYNC 0x00
// After a calibration the PLL is not in lock when FSCAL1 reads 0x3F (DS
// 22.1; ER p.3, workaround 2).
#define CC_FSCAL1_NO_LOCK  0x3F
// RSSI_offset, 74 dB (DS 17.3, Table 31: 433 and 868 MHz; no figure is
// given for 315 or 915 MHz).
#define CC_RSSI_OFFSET     74
// The wait from RX to the RSSI read: DN505 5.2 gives the first update after
// 166 us at the reset values (203 kHz filter) and at most 80 us more per AGC
// gain step. The longest wait a sweep may ask for is held to 2 ms, because
// it is spent inside loop().
#define CC_RSSI_WAIT_US      1000
#define CC_RSSI_WAIT_MAX_US  2000
// Polls of MARCSTATE: the wait between two reads, and the bounds (DS Table
// 34: SIDLE does not calibrate; SCAL takes 735 us; IDLE to RX 75 us).
#define CC_POLL_US         20
#define CC_IDLE_BOUND_US   1000
#define CC_CAL_BOUND_US    3000
#define CC_RX_BOUND_US     3000

#define SP_MAX_BINS        512

// The frequency bands in kHz (DS Table 3) and the filter switch setting of
// each (kbd_proto_abi.h band_set).
struct Band { int32_t lo, hi; int band; };
static const Band kBands[] = {
    { 300000, 348000, 315 },
    { 387000, 464000, 434 },
    { 779000, 928000, 915 },
};

enum Phase { PH_BAND, PH_STEP };

static bool     s_started = false;       // start() returned true
static bool     s_running = false;       // a sweep repeats
static Phase    s_phase = PH_BAND;
static int32_t  s_f0_khz = 0, s_step_khz = 0;
static int      s_n = 0;
static int      s_band = 0;              // band_set() value of the sweep's band
static uint32_t s_wait_us = CC_RSSI_WAIT_US;
static int      s_pos = 0;
static uint32_t s_t_sweep = 0;
static uint32_t s_seq = 0;
static uint32_t s_ms = 0;
static uint32_t s_fails_cur = 0, s_fails = 0;
static const char* s_error = nullptr;
static uint8_t  s_cur[SP_MAX_BINS];
static uint8_t  s_done[SP_MAX_BINS];

// ── Transfers (one xfer = one SPI transaction under the SPI lock) ───────────

static bool cc_strobe(uint8_t strobe) {
    return H->xfer(&strobe, nullptr, 1);
}

static bool cc_read(uint8_t hdr, uint8_t* val) {
    const uint8_t tx[2] = { hdr, 0x00 };
    uint8_t rx[2] = { 0, 0 };
    if (!H->xfer(tx, rx, 2)) return false;
    *val = rx[1];
    return true;
}

static bool cc_write(uint8_t addr, uint8_t val) {
    const uint8_t tx[2] = { addr, val };
    return H->xfer(tx, nullptr, 2);
}

// A configuration register written and read back: false when a transfer
// failed or the chip returns another value.
static bool cc_set(uint8_t addr, uint8_t val) {
    uint8_t got = 0;
    return cc_write(addr, val) && cc_read((uint8_t)(CC_READ | addr), &got) && got == val;
}

// A status register that changes while it is read (RSSI in RX, MARCSTATE
// outside IDLE, ER p.5): read until two reads in a row agree, at most four
// reads (ER p.6); the last read when none agreed.
static bool cc_read_status(uint8_t addr, uint8_t* val) {
    const uint8_t hdr = (uint8_t)(CC_READ | CC_BURST | addr);
    uint8_t prev = 0;
    if (!cc_read(hdr, &prev)) return false;
    for (int i = 1; i < 4; i++) {
        uint8_t v = 0;
        if (!cc_read(hdr, &v)) return false;
        if (v == prev) break;
        prev = v;
    }
    *val = prev;
    return true;
}

static bool cc_marcstate(uint8_t* state) {
    uint8_t v = 0;
    if (!cc_read_status(CC_MARCSTATE, &v)) return false;
    *state = (uint8_t)(v & 0x1F);
    return true;
}

// MARCSTATE polled until it reads want; false after bound_us of waits.
static bool cc_wait_state(uint8_t want, uint32_t bound_us) {
    for (uint32_t waited = 0; ; waited += CC_POLL_US) {
        uint8_t state = 0;
        if (!cc_marcstate(&state)) return false;
        if (state == want) return true;
        if (waited >= bound_us) return false;
        H->host.delay_us(CC_POLL_US);
    }
}

// SIDLE, then MARCSTATE = IDLE (polling for IDLE is safe, ER p.6). A chip in
// SLEEP wakes into IDLE at the strobe's CSn low (DS 19.3).
static bool cc_to_idle(void) {
    return cc_strobe(CC_SIDLE) && cc_wait_state(CC_MS_IDLE, CC_IDLE_BOUND_US);
}

// SCAL in IDLE; true once MARCSTATE has left IDLE and come back to it.
static bool cc_calibrate(void) {
    if (!cc_strobe(CC_SCAL)) return false;
    bool left = false;
    for (uint32_t waited = 0; waited <= CC_CAL_BOUND_US; waited += CC_POLL_US) {
        uint8_t state = 0;
        if (!cc_marcstate(&state)) return false;
        if (state != CC_MS_IDLE) left = true;
        else if (left) return true;
        H->host.delay_us(CC_POLL_US);
    }
    return false;
}

// One RSSI reading at khz, the chip in IDLE before and after: IDLE (the
// frequency registers change only in IDLE, DS 21); FREQ2-FREQ0 in one burst
// write, FREQ = f * 2^16 / 26 MHz (DS 21, a 26 MHz crystal); SCAL, a
// calibration before a new frequency is used (DS 22.1), and the lock check;
// SRX; the wait; RSSI; IDLE. false: a transfer failed or the PLL did not
// lock, and the chip is sent to IDLE.
static bool cc_measure(int32_t khz, uint8_t* raw) {
    const uint32_t word = ((uint32_t)khz * 4096u + 812u) / 1625u;
    if (!cc_to_idle()) return false;
    const uint8_t tx[4] = { (uint8_t)(CC_BURST | CC_FREQ2), (uint8_t)(word >> 16),
                            (uint8_t)(word >> 8), (uint8_t)word };
    if (!H->xfer(tx, nullptr, 4)) return false;
    if (!cc_calibrate()) {
        cc_to_idle();
        return false;
    }
    uint8_t fscal1 = 0;
    if (!cc_read((uint8_t)(CC_READ | CC_FSCAL1), &fscal1) || fscal1 == CC_FSCAL1_NO_LOCK) return false;
    if (!cc_strobe(CC_SRX) || !cc_wait_state(CC_MS_RX, CC_RX_BOUND_US)) {
        cc_to_idle();
        return false;
    }
    sp_wait_us(&H->host, s_wait_us);
    const bool read = cc_read_status(CC_RSSI, raw);
    return cc_to_idle() && read;
}

static void bin_done(uint8_t level) {
    s_cur[s_pos] = level;
    if (level == SP_NO_READING) s_fails_cur++;
    if (++s_pos >= s_n) {
        const uint32_t now = H->host.millis32();
        memcpy(s_done, s_cur, (size_t)s_n);
        s_seq++;
        s_ms = now - s_t_sweep;
        s_fails = s_fails_cur;
        s_fails_cur = 0;
        s_pos = 0;
        s_t_sweep = now;
    }
}

// ── Bindings ────────────────────────────────────────────────────────────────

// _spec_cc1101_info() -> { id, slot, abi, running, max_bins, ranges = { {
// lo, hi }, ... } } (MHz): the chip's three bands.
static int sp_info(void* Lv) {
    lua_State* L = (lua_State*)Lv;
    lua_createtable(L, 0, 6);
    sp_set_str(L, "id", SPECTRUM_ID);
    sp_set_str(L, "slot", "cc1101");
    sp_set_int(L, "abi", CC1101_PROTO_ABI_VERSION);
    sp_set_bool(L, "running", s_running);
    sp_set_int(L, "max_bins", SP_MAX_BINS);
    const int count = (int)(sizeof(kBands) / sizeof(kBands[0]));
    lua_createtable(L, count, 0);
    for (int i = 0; i < count; i++) {
        lua_createtable(L, 0, 2);
        sp_set_num(L, "lo", sp_mhz(kBands[i].lo));
        sp_set_num(L, "hi", sp_mhz(kBands[i].hi));
        lua_rawseti(L, -2, i + 1);
    }
    lua_setfield(L, -2, "ranges");
    return 1;
}

// _spec_cc1101_start{ f0, f1, step, wait_us } -> true, or nil and a reason.
// f0, f1 and step in MHz (taken to the kHz); wait_us 0 to 2000 (default
// 1000), the time in RX before the RSSI is read. At most 512 bins, all
// inside one band. The sweep repeats until _spec_cc1101_stop().
static int sp_start(void* Lv) {
    lua_State* L = (lua_State*)Lv;
    const bool have = sp_opts(L, "_spec_cc1101_start");
    if (!s_started) return sp_fail(L, "the chip did not start");
    const float f0 = sp_opt_num(L, have, "f0", 0.0f);
    const float f1 = sp_opt_num(L, have, "f1", 0.0f);
    const float step = sp_opt_num(L, have, "step", 0.0f);
    const float wait = sp_opt_num(L, have, "wait_us", (float)CC_RSSI_WAIT_US);
    if (!(f0 >= 1.0f && f0 <= 1000.0f) || !(f1 >= f0 && f1 <= 1000.0f))
        return sp_fail(L, "f0 and f1: inside one band, f0 not above f1");
    if (!(step >= 0.001f && step <= 1000.0f)) return sp_fail(L, "step: 0.001 MHz or more");
    if (!(wait >= 0.0f && wait <= (float)CC_RSSI_WAIT_MAX_US)) return sp_fail(L, "wait_us: 0 to 2000");
    const int32_t f0k = (int32_t)(f0 * 1000.0f + 0.5f);
    const int32_t f1k = (int32_t)(f1 * 1000.0f + 0.5f);
    const int32_t stepk = (int32_t)(step * 1000.0f + 0.5f);
    const int32_t n = (f1k - f0k) / stepk + 1;
    if (n > SP_MAX_BINS) return sp_fail(L, "more than 512 bins");
    const int32_t lastk = f0k + stepk * (n - 1);
    int band = 0;
    for (const Band& b : kBands) {
        if (f0k >= b.lo && lastk <= b.hi) band = b.band;
    }
    if (!band) return sp_fail(L, "the sweep is not inside one band (300-348, 387-464, 779-928 MHz)");
    s_f0_khz = f0k;
    s_step_khz = stepk;
    s_n = (int)n;
    s_band = band;
    s_wait_us = (uint32_t)(wait + 0.5f);
    s_pos = 0;
    s_seq = 0;
    s_ms = 0;
    s_fails = 0;
    s_fails_cur = 0;
    s_error = nullptr;
    s_phase = PH_BAND;
    s_running = true;
    lua_pushboolean(L, 1);
    return 1;
}

// _spec_cc1101_read() -> { running, seq, f0, step, n, pos, fails, ms, data
// [, error] }: as _spec_lora_read (spectrum_lora.cpp); a level byte is
// RSSI_dec / 2 - 74 dBm (DS 17.3); fails = bins of the last sweep whose PLL
// did not lock or whose transfer failed.
static int sp_read(void* Lv) {
    lua_State* L = (lua_State*)Lv;
    lua_createtable(L, 0, 10);
    sp_set_bool(L, "running", s_running);
    sp_set_int(L, "seq", (lua_Integer)s_seq);
    sp_set_num(L, "f0", sp_mhz(s_f0_khz));
    sp_set_num(L, "step", sp_mhz(s_step_khz));
    sp_set_int(L, "n", s_n);
    sp_set_int(L, "pos", s_pos);
    sp_set_int(L, "fails", (lua_Integer)s_fails);
    sp_set_int(L, "ms", (lua_Integer)s_ms);
    sp_set_bytes(L, "data", s_done, s_seq ? (size_t)s_n : 0);
    if (s_error) sp_set_str(L, "error", s_error);
    return 1;
}

// _spec_cc1101_stop() -> true. The chip is in IDLE between steps.
static int sp_stop(void* Lv) {
    lua_State* L = (lua_State*)Lv;
    s_running = false;
    lua_pushboolean(L, 1);
    return 1;
}

// ── The protocol ────────────────────────────────────────────────────────────

static bool sp_init(const void* host, const char* dir) {
    (void)dir;
    const Cc1101HostApi* h = (const Cc1101HostApi*)host;
    if (!h || h->host.abi < CC1101_PROTO_ABI_VERSION) return false;
    H = h;
    s_started = false;
    s_running = false;
    return true;
}

// The chip is asleep here with the configuration registers its last user
// left (kbd_proto_abi.h). SIDLE wakes it into IDLE. SRES puts every register
// at its reset value; the next transfer's wait for SO low is the end of the
// reset (DS 10.4, Figure 16), and the chip is in IDLE after it (DS 19.1.2).
// The reset MCSM0 has no automatic calibration: the sweep calibrates with
// SCAL at every step. Written away from the reset values:
//  - IOCFG2 and IOCFG0: both GDO pins low. The reset IOCFG0 puts
//    CLK_XOSC/192 on GDO0, which the datasheet says to turn off (DS p.71);
//  - MDMCFG2: no sync word search. A sync word freezes the RSSI register
//    until RX is entered again (DS 17.3);
//  - PKTCTRL0: asynchronous serial mode, in which the packet handling and
//    the FIFO are off (DS 27.1), so RX lasts until the IDLE strobe. Measured
//    on the hardware: 20 ms in RX end in RX with an empty FIFO; with the
//    FIFO in use and no sync word search, 5 ms in RX end in RXFIFO_OVERFLOW.
static bool sp_start_proto(void) {
    if (!cc_to_idle() || !cc_strobe(CC_SRES)) {
        H->host.log("spectrum: start: the chip did not reach IDLE");
        return false;
    }
    uint8_t state = 0;
    if (!cc_set(CC_IOCFG2, CC_GDO_LOW) || !cc_set(CC_IOCFG0, CC_GDO_LOW) ||
        !cc_set(CC_MDMCFG2, CC_MDMCFG2_NO_SYNC) || !cc_set(CC_PKTCTRL0, CC_PKTCTRL0_ASYNC) ||
        !cc_marcstate(&state) || state != CC_MS_IDLE) {
        H->host.log("spectrum: start: a register did not take its value after the reset");
        return false;
    }
    s_started = true;
    H->host.log("spectrum: started, chip in IDLE");
    return true;
}

// One step a call: the filter switch once at a sweep's start, then a bin.
static void sp_loop(void) {
    if (!s_running) return;
    if (s_phase == PH_BAND) {
        if (!H->band_set(s_band)) {
            s_error = "band_set failed";
            s_running = false;
            return;
        }
        s_t_sweep = H->host.millis32();
        s_phase = PH_STEP;
        return;
    }
    uint8_t raw = 0;
    if (!cc_measure(s_f0_khz + s_step_khz * s_pos, &raw)) {
        bin_done(SP_NO_READING);
        return;
    }
    // RSSI_dec is a two's complement number in 0.5 dB steps (DS 17.3).
    const int dec = raw >= 128 ? (int)raw - 256 : (int)raw;
    bin_done(sp_level((float)dec * 0.5f - (float)CC_RSSI_OFFSET));
}

// The chip is in IDLE between steps; the firmware puts it to sleep and
// returns the filter switch lines to inputs right after stop()
// (kbd_proto_abi.h THE CHIP).
static void sp_stop_proto(void) {
    s_running = false;
    s_started = false;
}

static void sp_lua_open(void* L) {
    H->host.lua_bind(L, "_spec_cc1101_info", sp_info);
    H->host.lua_bind(L, "_spec_cc1101_start", sp_start);
    H->host.lua_bind(L, "_spec_cc1101_read", sp_read);
    H->host.lua_bind(L, "_spec_cc1101_stop", sp_stop);
}

extern "C" const Cc1101ProtoOps cc1101proto_ops = {
    CC1101_PROTO_ABI_VERSION,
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
