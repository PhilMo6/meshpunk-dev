// spectrum_lora.cpp — the LoRa slot's spectrum protocol,
// spectrum.loraproto[.rv32].elf (README.md). It sweeps the LoRa chip's
// receiver over a frequency range and keeps the instantaneous RSSI of each
// step. It handles no packet: the mesh is off while it holds the slot.
//
// A step: radio_standby(), radio_set_frequency(), radio_start_receive() and,
// once the settle time has passed, radio_current_rssi() (lora_proto_abi.h: a
// retune is made in standby). A settle time of 1 ms or less is waited out in
// the same loop() call; after a longer one the level is read in a later
// call. Measured on the hardware with the slot's test protocol: the LR2021's
// reading is valid about 1 ms after the receive start; an SX1262 with a TCXO
// needs about 3 ms, because each standby stops the oscillator. While a sweep
// runs the chip's standby keeps its crystal oscillator running
// (radio_keep_oscillator), so a step does not wait for it to start again;
// when the sweep ends, and in stop(), standby goes back to the RC
// oscillator.

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "lora_proto_abi.h"
#include "spectrum.h"

static const LoraHostApi* H = nullptr;

#define SP_MAX_BINS     512
// radio_config() for a sweep: the receive bandwidth is the LoRa bandwidth;
// the other values only complete the call (SF7, coding rate 4/5, 0 dBm, CRC
// on, the private sync word 0x12, 8 preamble symbols).
#define SP_SF           7
#define SP_CR           5
#define SP_TX_DBM       0
#define SP_SYNC_WORD    0x12
#define SP_PREAMBLE     8
#define SP_SETTLE_MAX_MS 100
// The longest settle time loop() waits out inside one call.
#define SP_INLINE_SETTLE_MS 1

// What RadioLib takes per chip, in kHz (lora_proto_abi.h radio_set_frequency).
struct Range { int32_t lo, hi; };
static const Range kSx1262[] = { { 150000, 960000 } };
static const Range kLr2021[] = { { 150000, 960000 }, { 1900000, 2200000 }, { 2400000, 2500000 } };

enum Phase { PH_CONFIG, PH_TUNE, PH_WAIT };

static bool     s_started = false;       // start() returned true
static bool     s_running = false;       // a sweep repeats
static Phase    s_phase = PH_CONFIG;
static int32_t  s_f0_khz = 0, s_step_khz = 0;
static int      s_n = 0;                 // bins of a sweep
static int      s_bw_khz = 125;
static uint32_t s_settle_ms = 1;
static int      s_pos = 0;               // bins done in the running sweep
static uint32_t s_t_tune = 0;            // millis32 at the receive start of bin s_pos
static uint32_t s_t_sweep = 0;           // millis32 when the running sweep began
static uint32_t s_seq = 0;               // completed sweeps since _start
static uint32_t s_ms = 0;                // the last completed sweep's time
static uint32_t s_fails_cur = 0, s_fails = 0;   // bins without a reading: running / last sweep
static const char* s_error = nullptr;    // why the sweep stopped by itself
static uint8_t  s_cur[SP_MAX_BINS];      // the running sweep
static uint8_t  s_done[SP_MAX_BINS];     // the last completed sweep

static const Range* chip_ranges(int* count) {
    const char* chip = H->radio_chip();
    if (strcmp(chip, "sx1262") == 0) { *count = 1; return kSx1262; }
    if (strcmp(chip, "lr2021") == 0) { *count = 3; return kLr2021; }
    *count = 0;
    return nullptr;
}

static float bin_mhz(int i) {
    return sp_mhz(s_f0_khz + s_step_khz * i);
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
    s_phase = PH_TUNE;
}

// The receiving chip's level into the running bin. The lr2021 reads -255
// before its first valid sample.
static void read_bin(void) {
    const float dbm = H->radio_current_rssi();
    bin_done(dbm < -200.0f ? (uint8_t)SP_NO_READING : sp_level(dbm));
}

// ── Bindings ────────────────────────────────────────────────────────────────

// _spec_lora_info() -> { id, slot, abi, chip, running, max_bins, ranges = {
// { lo, hi }, ... } } (MHz): the ranges the chip's driver takes.
static int sp_info(void* Lv) {
    lua_State* L = (lua_State*)Lv;
    lua_createtable(L, 0, 7);
    sp_set_str(L, "id", SPECTRUM_ID);
    sp_set_str(L, "slot", "lora");
    sp_set_int(L, "abi", LORA_PROTO_ABI_VERSION);
    sp_set_str(L, "chip", H->radio_chip());
    sp_set_bool(L, "running", s_running);
    sp_set_int(L, "max_bins", SP_MAX_BINS);
    int count = 0;
    const Range* r = chip_ranges(&count);
    lua_createtable(L, count, 0);
    for (int i = 0; i < count; i++) {
        lua_createtable(L, 0, 2);
        sp_set_num(L, "lo", sp_mhz(r[i].lo));
        sp_set_num(L, "hi", sp_mhz(r[i].hi));
        lua_rawseti(L, -2, i + 1);
    }
    lua_setfield(L, -2, "ranges");
    return 1;
}

// _spec_lora_start{ f0, f1, step, bw, settle_ms } -> true, or nil and a
// reason. f0, f1 and step in MHz (taken to the kHz); bw 125, 250 or 500 kHz
// (default 125); settle_ms 0 to 100 (default: 1 on the lr2021, 3 on the
// sx1262). At most 512 bins, all inside one of the chip's ranges. The sweep
// repeats until _spec_lora_stop().
static int sp_start(void* Lv) {
    lua_State* L = (lua_State*)Lv;
    const bool have = sp_opts(L, "_spec_lora_start");
    if (!s_started) return sp_fail(L, "the protocol did not start");
    int count = 0;
    const Range* ranges = chip_ranges(&count);
    if (!count) return sp_fail(L, "no LoRa chip");
    const float f0 = sp_opt_num(L, have, "f0", 0.0f);
    const float f1 = sp_opt_num(L, have, "f1", 0.0f);
    const float step = sp_opt_num(L, have, "step", 0.0f);
    const float bwf = sp_opt_num(L, have, "bw", 125.0f);
    const bool lr = strcmp(H->radio_chip(), "lr2021") == 0;
    const float settle = sp_opt_num(L, have, "settle_ms", lr ? 1.0f : 3.0f);
    if (!(f0 >= 1.0f && f0 <= 3000.0f) || !(f1 >= f0 && f1 <= 3000.0f))
        return sp_fail(L, "f0 and f1: 1 to 3000 MHz, f0 not above f1");
    if (!(step >= 0.001f && step <= 3000.0f)) return sp_fail(L, "step: 0.001 MHz or more");
    if (!(bwf == 125.0f || bwf == 250.0f || bwf == 500.0f)) return sp_fail(L, "bw: 125, 250 or 500");
    const int bw = (int)bwf;
    if (!(settle >= 0.0f && settle <= (float)SP_SETTLE_MAX_MS)) return sp_fail(L, "settle_ms: 0 to 100");
    const int32_t f0k = (int32_t)(f0 * 1000.0f + 0.5f);
    const int32_t f1k = (int32_t)(f1 * 1000.0f + 0.5f);
    const int32_t stepk = (int32_t)(step * 1000.0f + 0.5f);
    const int32_t n = (f1k - f0k) / stepk + 1;
    if (n > SP_MAX_BINS) return sp_fail(L, "more than 512 bins");
    const int32_t lastk = f0k + stepk * (n - 1);
    bool inside = false;
    for (int i = 0; i < count; i++) {
        if (f0k >= ranges[i].lo && lastk <= ranges[i].hi) inside = true;
    }
    if (!inside) return sp_fail(L, "the sweep is not inside one range of this chip");
    s_f0_khz = f0k;
    s_step_khz = stepk;
    s_n = (int)n;
    s_bw_khz = bw;
    s_settle_ms = (uint32_t)(settle + 0.5f);
    s_pos = 0;
    s_seq = 0;
    s_ms = 0;
    s_fails = 0;
    s_fails_cur = 0;
    s_error = nullptr;
    s_phase = PH_CONFIG;
    s_running = true;
    lua_pushboolean(L, 1);
    return 1;
}

// _spec_lora_read() -> { running, seq, f0, step, n, bw, pos, fails, ms,
// data [, error] }: seq = sweeps completed since _start; data = the last
// completed sweep, n level bytes (spectrum.h), "" before the first; pos =
// bins done in the running sweep; fails = bins of the last sweep without a
// reading; ms = its duration; error = why the sweep stopped by itself.
static int sp_read(void* Lv) {
    lua_State* L = (lua_State*)Lv;
    lua_createtable(L, 0, 11);
    sp_set_bool(L, "running", s_running);
    sp_set_int(L, "seq", (lua_Integer)s_seq);
    sp_set_num(L, "f0", sp_mhz(s_f0_khz));
    sp_set_num(L, "step", sp_mhz(s_step_khz));
    sp_set_int(L, "n", s_n);
    sp_set_int(L, "bw", s_bw_khz);
    sp_set_int(L, "pos", s_pos);
    sp_set_int(L, "fails", (lua_Integer)s_fails);
    sp_set_int(L, "ms", (lua_Integer)s_ms);
    sp_set_bytes(L, "data", s_done, s_seq ? (size_t)s_n : 0);
    if (s_error) sp_set_str(L, "error", s_error);
    return 1;
}

// _spec_lora_stop() -> true. loop() puts the chip in standby.
static int sp_stop(void* Lv) {
    lua_State* L = (lua_State*)Lv;
    if (s_running) {
        s_running = false;
        s_phase = PH_CONFIG;
    }
    lua_pushboolean(L, 1);
    return 1;
}

// ── The protocol ────────────────────────────────────────────────────────────

static bool s_parked = true;   // the radio_standby() that follows a sweep has been called
static bool s_asleep = false;  // between prepare_sleep and note_wake: the firmware has
                               // put the chip to sleep and loop() leaves the radio alone

static bool sp_init(const void* host, const char* dir) {
    (void)dir;
    const LoraHostApi* h = (const LoraHostApi*)host;
    if (!h || h->host.abi < LORA_PROTO_ABI_VERSION) return false;
    H = h;
    s_started = false;
    s_running = false;
    s_asleep = false;
    return true;
}

// Around a standby (lora_proto_abi.h): this protocol asked for no receive,
// so the firmware puts the chip to sleep after prepare_sleep. After the
// standby a running sweep starts over with radio_standby(), which wakes the
// chip, and radio_config().
static void sp_prepare_sleep(void) {
    s_asleep = true;
}

static void sp_note_wake(void) {
    s_asleep = false;
    if (s_running) {
        s_pos = 0;
        s_fails_cur = 0;
        s_phase = PH_CONFIG;
    }
}

// The standby receive flag first: the slot set it true before init(), and
// this protocol receives nothing through a standby.
static bool sp_start_proto(void) {
    H->radio_standby_rx(false);
    if (!H->radio_standby()) {
        H->host.log("spectrum: radio_standby failed (chip '%s')", H->radio_chip());
        return false;
    }
    s_parked = true;
    s_started = true;
    H->host.log("spectrum: started, chip '%s' in standby", H->radio_chip());
    return true;
}

static void sp_loop(void) {
    if (s_asleep) return;
    if (!s_running) {
        if (!s_parked) {
            if (!H->radio_keep_oscillator(false)) H->host.log("spectrum: radio_keep_oscillator(false) failed after the sweep");
            if (!H->radio_standby()) H->host.log("spectrum: radio_standby failed after the sweep");
            s_parked = true;
        }
        return;
    }
    s_parked = false;
    if (s_phase == PH_CONFIG) {
        // radio_standby() first: it wakes a chip a standby left asleep, and
        // radio_config() is not taken by a sleeping chip.
        if (!H->radio_standby() ||
            !H->radio_config(bin_mhz(0), (float)s_bw_khz, SP_SF, SP_CR, SP_TX_DBM, true,
                             SP_SYNC_WORD, SP_PREAMBLE)) {
            s_error = "radio_config failed";
            s_running = false;
            return;
        }
        if (!H->radio_keep_oscillator(true)) {
            s_error = "radio_keep_oscillator failed";
            s_running = false;
            return;
        }
        s_t_sweep = H->host.millis32();
        s_phase = PH_TUNE;
        return;
    }
    if (s_phase == PH_TUNE) {
        if (!H->radio_standby() || !H->radio_set_frequency(bin_mhz(s_pos)) ||
            !H->radio_start_receive()) {
            bin_done(SP_NO_READING);
            return;
        }
        // A settle time of SP_INLINE_SETTLE_MS or less is waited out here,
        // so the bin is done in this call; a longer one ends in a later
        // call.
        if (s_settle_ms <= SP_INLINE_SETTLE_MS) {
            sp_wait_us(&H->host, s_settle_ms * 1000u);
            read_bin();
            return;
        }
        s_t_tune = H->host.millis32();
        s_phase = PH_WAIT;
        return;
    }
    // PH_WAIT: millis32 counts whole milliseconds, so one more than
    // settle_ms has to pass for settle_ms to be over.
    if ((uint32_t)(H->host.millis32() - s_t_tune) <= s_settle_ms) return;
    read_bin();
}

// proto_abi.h: stop() leaves the chip idle.
static void sp_stop_proto(void) {
    s_running = false;
    s_started = false;
    if (!H->radio_keep_oscillator(false)) H->host.log("spectrum: stop: radio_keep_oscillator(false) failed");
    if (!H->radio_standby()) H->host.log("spectrum: stop: radio_standby failed");
    s_parked = true;
}

static void sp_lua_open(void* L) {
    H->host.lua_bind(L, "_spec_lora_info", sp_info);
    H->host.lua_bind(L, "_spec_lora_start", sp_start);
    H->host.lua_bind(L, "_spec_lora_read", sp_read);
    H->host.lua_bind(L, "_spec_lora_stop", sp_stop);
}

// The heap this protocol allocates through host.mem_alloc, in KB
// (lora_proto_abi.h): none, its state is static.
extern "C" const uint32_t proto_heap_kb = 0;

extern "C" const LoraProtoOps loraproto_ops = {
    {
        LORA_PROTO_ABI_VERSION,
        SPECTRUM_ID,
        SPECTRUM_NAME,
        nullptr,        // needs
        sp_init,
        sp_start_proto,
        sp_loop,
        sp_stop_proto,
        nullptr,        // flush: nothing to persist
        sp_lua_open,
        nullptr,        // lua_close: no reference to a Lua state is kept
        nullptr,        // lua_tick
    },
    nullptr,            // send_channel_text
    nullptr,            // send_text
    nullptr,            // get_peers
    nullptr,            // get_config
    nullptr,            // set_config
    sp_prepare_sleep,
    sp_note_wake,
};
