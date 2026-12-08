// slottest_lora.cpp — the LoRa slot's test protocol,
// slottest.loraproto[.rv32].elf (README.md). Its Lua binding
// _slottest_lora(cmd, ...) runs one command against the LoRa slot's host API
// (lora_proto_abi.h) and returns what the calls gave. loop() only counts.
// The protocol receives no packets: start() tells the slot that the chip
// needs no receive through a standby (radio_standby_rx(false)).

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "lora_proto_abi.h"
#include "slottest.h"

static const LoraHostApi* H = nullptr;
static bool     s_started = false;   // start() returned true
static uint32_t s_loops = 0;         // loop() calls since init()

// The radio parameters start() programs (radio_config): 915.0 MHz, 125 kHz,
// SF7, coding rate 4/5, 0 dBm radiated, CRC on, sync word 0x12 (the private
// one, radio_hal.h), 8 preamble symbols.
#define ST_FREQ_MHZ   915.0f
#define ST_BW_KHZ     125.0f
#define ST_SF         7
#define ST_CR         5
#define ST_TX_DBM     0
#define ST_SYNC_WORD  0x12
#define ST_PREAMBLE   8

// The commands take 1 to 3000 MHz; RadioLib refuses what its chip does not
// cover (radio_set_frequency returns false).
#define ST_MHZ_MIN    1.0f
#define ST_MHZ_MAX    3000.0f
// The wait from radio_start_receive() to radio_current_rssi() when a command
// names none. The LR2021's instantaneous RSSI reads -255 until about 0.9 ms
// after receive starts at SF7 and SF9, 125 kHz (measured on the T-Display
// P4); at SF10 and SF11 it still reads -255 after 1 ms and is valid after
// 5 ms, at SF12 it still reads -255 after 5 ms and is valid after 20 ms. The
// SX1262 datasheet gives that delay for GFSK only (DS.SX1261-2 Table 13-82),
// none for LoRa.
#define ST_SETTLE_US      1000
#define ST_SETTLE_MAX_US  100000
// TX_DONE in radio_poll_irq()'s snapshot: the SX126x IRQ register bit
// (RadioLib's RADIOLIB_SX126X_IRQ_TX_DONE; the LR2021 adapter maps its flags
// onto the SX126x positions, radio_chip.h).
#define ST_IRQ_TX_DONE    0x0001u
// A sweep takes at most this many steps.
#define ST_SWEEP_MAX      256
// A sweep that has run this long stops: a binding busy-waits on the Lua task
// (core 0) with the mesh lock held, and the task watchdog fires when core
// 0's idle task has not run for 5 s (CONFIG_ESP_TASK_WDT_TIMEOUT_S).
#define ST_SWEEP_BUDGET_MS 3000

static float s_sweep[ST_SWEEP_MAX];   // one sweep's readings, dBm

// mhz in kHz, rounded, for the texts (mhz is checked to lie in range).
static int st_khz(float mhz) {
    return (int)(mhz * 1000.0f + 0.5f);
}

// Argument arg as a frequency in MHz, ST_MHZ_MIN to ST_MHZ_MAX.
static float st_mhz_arg(lua_State* L, int arg, const char* what) {
    const float mhz = (float)luaL_checknumber(L, arg);
    if (!(mhz >= ST_MHZ_MIN && mhz <= ST_MHZ_MAX)) luaL_error(L, "%s: 1 to 3000 MHz expected", what);
    return mhz;
}

// The chip receiving on mhz: radio_standby(), radio_set_frequency(mhz),
// radio_start_receive(). lora_proto_abi.h: a retune is made in standby, and
// radio_start_receive() then receives on the new frequency. NULL when every
// call returned true, else the name of the call that returned false.
static const char* st_receive_on(float mhz) {
    if (!H->radio_standby()) return "radio_standby";
    if (!H->radio_set_frequency(mhz)) return "radio_set_frequency";
    if (!H->radio_start_receive()) return "radio_start_receive";
    return nullptr;
}

// nil and "<call> failed at <kHz> kHz". Returns 2.
static int st_fail_at(lua_State* L, const char* call, float mhz) {
    char msg[72];
    snprintf(msg, sizeof(msg), "%s failed at %d kHz", call, st_khz(mhz));
    return st_fail(L, msg);
}

// ── The binding ─────────────────────────────────────────────────────────────
// _slottest_lora(cmd, ...):
//  "info", "error"                   slottest.h
//  "chip"                         -> radio_chip(): "sx1262", "lr2021" or ""
//  "tune", mhz                    -> true: the chip receives on mhz
//                                    (radio_standby, radio_set_frequency,
//                                    radio_start_receive); nil, reason
//  "rssi", mhz [, settle_us]      -> dBm: tune as above, wait settle_us
//                                    (default 1000, at most 100000), then
//                                    radio_current_rssi(); nil, reason
//  "sweep", f0, f1, step [, settle_us]
//                                 -> { dBm, ... }, ms: one "rssi" step at each
//                                    f0 + i * step up to f1, none above it,
//                                    at most 256 steps; step above 0 and at
//                                    most 3000 MHz; ms = the sweep's time;
//                                    nil, reason when a step failed or the
//                                    sweep ran over 3000 ms
//  "standby_rx", on               -> on, after radio_standby_rx(on)
//  "tx", mhz, dbm, len [, sf [, bw_khz]]
//                                 -> ms: radio_standby(), radio_config(mhz,
//                                    bw_khz (default 125), sf (default 12),
//                                    coding rate 4/5, dbm radiated, CRC on,
//                                    sync word 0x12, 8 preamble symbols),
//                                    radio_start_send() of len bytes (1 to
//                                    255, each 0x55); ms = the packet's air
//                                    time (radio_time_on_air_ms). The
//                                    transmission goes on after the call:
//                                    "txend" ends it. nil, reason
//  "txend" [, wait_ms]            -> the IRQ flags last read: radio_poll_irq()
//                                    until TX_DONE, at most wait_ms (default
//                                    and most 3000), then radio_send_finished()
//                                    (the chip receives again)
//  "reset_agc"                    -> ms: radio_reset_agc() (the receiver
//                                    recovery), timed, then
//                                    radio_start_receive(); nil, reason
static int st_lua(void* Lv) {
    lua_State* L = (lua_State*)Lv;
    const char* cmd = luaL_checklstring(L, 1, nullptr);
    const int common = st_common_cmd(L, cmd, "lora", LORA_PROTO_ABI_VERSION, s_started, s_loops);
    if (common >= 0) return common;

    if (strcmp(cmd, "chip") == 0) {
        lua_pushstring(L, H->radio_chip());
        return 1;
    }
    if (strcmp(cmd, "tune") == 0) {
        const float mhz = st_mhz_arg(L, 2, "tune: mhz");
        const char* failed = st_receive_on(mhz);
        if (failed) return st_fail_at(L, failed, mhz);
        lua_pushboolean(L, 1);
        return 1;
    }
    if (strcmp(cmd, "rssi") == 0) {
        const float mhz = st_mhz_arg(L, 2, "rssi: mhz");
        const uint32_t settle = (uint32_t)st_int_arg(L, 3, false, ST_SETTLE_US, 0, ST_SETTLE_MAX_US,
                                                     "rssi: settle_us");
        const char* failed = st_receive_on(mhz);
        if (failed) return st_fail_at(L, failed, mhz);
        st_wait_us(&H->host, settle);
        lua_pushnumber(L, (lua_Number)H->radio_current_rssi());
        return 1;
    }
    if (strcmp(cmd, "sweep") == 0) {
        const float f0 = st_mhz_arg(L, 2, "sweep: f0");
        const float f1 = st_mhz_arg(L, 3, "sweep: f1");
        const float step = (float)luaL_checknumber(L, 4);
        const uint32_t settle = (uint32_t)st_int_arg(L, 5, false, ST_SETTLE_US, 0, ST_SETTLE_MAX_US,
                                                     "sweep: settle_us");
        if (!(step > 0.0f && step <= ST_MHZ_MAX) || f1 < f0)
            return luaL_error(L, "sweep: f0 <= f1 and a step above 0 and at most 3000 MHz expected");
        // span, the steps after the first, carries the rounding of the floats
        // f0, f1 and step: up to about 1.5 float spacings at f1 (a spacing is
        // at most 1.2e-7 * f1) over step, so 902.0 to 902.3 in 0.01 MHz steps
        // gives 29.99878, not 30. tol (2.4e-7 * f1 / step + 0.001) counts a
        // step that the rounding put just short of f1; that step can come out
        // just above f1 and is then made at f1, so no step goes above it. A
        // tol of 0.5 or more (a step under about 4.8e-7 * f1) is refused: the
        // count would be uncertain by a step. n itself is checked against
        // ST_SWEEP_MAX as well: with tol just under 0.5, a span of 255.5 plus
        // tol rounds to 256.0 in float (f0 826.868103, f1 826.969727, step
        // 0.000397743774 gives 257).
        const float tol = 0.001f + 2.4e-7f * f1 / step;
        if (!(tol < 0.5f)) return luaL_error(L, "sweep: step too fine for the float resolution at f1");
        const float span = (f1 - f0) / step;
        if (!(span <= (float)(ST_SWEEP_MAX - 1) + tol))
            return luaL_error(L, "sweep: at most %d steps", ST_SWEEP_MAX);
        const int n = (int)(span + tol) + 1;
        if (n > ST_SWEEP_MAX) return luaL_error(L, "sweep: at most %d steps", ST_SWEEP_MAX);
        const uint32_t t0 = H->host.millis32();
        for (int i = 0; i < n; i++) {
            float f = f0 + step * (float)i;
            if (f > f1) f = f1;
            const char* failed = st_receive_on(f);
            if (failed) return st_fail_at(L, failed, f);
            st_wait_us(&H->host, settle);
            s_sweep[i] = H->radio_current_rssi();
            if (H->host.millis32() - t0 > ST_SWEEP_BUDGET_MS && i + 1 < n) {
                char msg[80];
                snprintf(msg, sizeof(msg), "sweep stopped after %d of %d steps (over %d ms)",
                         i + 1, n, ST_SWEEP_BUDGET_MS);
                return st_fail(L, msg);
            }
        }
        const uint32_t ms = H->host.millis32() - t0;
        lua_createtable(L, n, 0);
        for (int i = 0; i < n; i++) {
            lua_pushnumber(L, (lua_Number)s_sweep[i]);
            lua_rawseti(L, -2, i + 1);
        }
        lua_pushinteger(L, (lua_Integer)ms);
        return 2;
    }
    if (strcmp(cmd, "standby_rx") == 0) {
        const bool on = st_bool_arg(L, 2, "standby_rx: on");
        H->radio_standby_rx(on);
        lua_pushboolean(L, on ? 1 : 0);
        return 1;
    }
    if (strcmp(cmd, "tx") == 0) {
        const float mhz = st_mhz_arg(L, 2, "tx: mhz");
        const int dbm = (int)st_int_arg(L, 3, true, 0, -20, 22, "tx: dbm");
        const int len = (int)st_int_arg(L, 4, true, 0, 1, 255, "tx: len");
        const int sf = (int)st_int_arg(L, 5, false, 12, 5, 12, "tx: sf");
        const int bw = (int)st_int_arg(L, 6, false, 125, 62, 500, "tx: bw_khz");
        static uint8_t buf[255];
        memset(buf, 0x55, (size_t)len);
        if (!H->radio_standby()) return st_fail(L, "radio_standby failed");
        if (!H->radio_config(mhz, (float)bw, (uint8_t)sf, ST_CR, (int8_t)dbm, true,
                             ST_SYNC_WORD, ST_PREAMBLE)) {
            return st_fail_at(L, "radio_config", mhz);
        }
        if (!H->radio_start_send(buf, len)) return st_fail_at(L, "radio_start_send", mhz);
        lua_pushinteger(L, (lua_Integer)H->radio_time_on_air_ms(len));
        return 1;
    }
    if (strcmp(cmd, "txend") == 0) {
        const uint32_t wait_ms = (uint32_t)st_int_arg(L, 2, false, 3000, 1, 3000, "txend: wait_ms");
        const uint32_t t0 = H->host.millis32();
        uint32_t flags = 0;
        for (;;) {
            flags = H->radio_poll_irq();
            if ((flags & ST_IRQ_TX_DONE) || H->host.millis32() - t0 >= wait_ms) break;
            st_wait_us(&H->host, 1000);
        }
        H->radio_send_finished();
        lua_pushinteger(L, (lua_Integer)flags);
        return 1;
    }
    if (strcmp(cmd, "reset_agc") == 0) {
        const uint32_t t0 = H->host.millis32();
        H->radio_reset_agc();
        const uint32_t ms = H->host.millis32() - t0;
        if (!H->radio_start_receive()) return st_fail(L, "radio_start_receive failed");
        lua_pushinteger(L, (lua_Integer)ms);
        return 1;
    }
    return st_unknown_cmd(L, cmd, "lora");
}

// ── The protocol ────────────────────────────────────────────────────────────

static bool st_init(const void* host, const char* dir) {
    (void)dir;
    const LoraHostApi* h = (const LoraHostApi*)host;
    if (!h || h->host.abi < LORA_PROTO_ABI_VERSION) return false;
    H = h;
    s_started = false;
    s_loops = 0;
    H->host.log("slottest: init");
    return true;
}

// The standby receive flag first: the slot set it true before init(), and
// this protocol handles no packet.
static bool st_start(void) {
    H->radio_standby_rx(false);
    if (!H->radio_config(ST_FREQ_MHZ, ST_BW_KHZ, ST_SF, ST_CR, ST_TX_DBM, true,
                         ST_SYNC_WORD, ST_PREAMBLE)) {
        H->host.log("slottest: radio_config failed (chip '%s')", H->radio_chip());
        return false;
    }
    if (!H->radio_start_receive()) {
        H->host.log("slottest: radio_start_receive failed (chip '%s')", H->radio_chip());
        return false;
    }
    s_started = true;
    H->host.log("slottest: started, chip '%s' receiving at 915 MHz", H->radio_chip());
    return true;
}

static void st_loop(void) {
    s_loops++;
}

// proto_abi.h: stop() leaves the chip idle.
static void st_stop(void) {
    s_started = false;
    H->radio_standby();
}

static void st_lua_open(void* L) {
    H->host.lua_bind(L, "_slottest_lora", st_lua);
}

extern "C" const LoraProtoOps loraproto_ops = {
    {
        LORA_PROTO_ABI_VERSION,
        SLOTTEST_ID,
        SLOTTEST_NAME,
        nullptr,        // needs
        st_init,
        st_start,
        st_loop,
        st_stop,
        nullptr,        // flush: nothing to persist
        st_lua_open,
        nullptr,        // lua_close: no reference to a Lua state is kept
        nullptr,        // lua_tick
    },
    nullptr,            // send_channel_text
    nullptr,            // send_text
    nullptr,            // get_peers
    nullptr,            // get_config
    nullptr,            // set_config
    nullptr,            // prepare_sleep
    nullptr,            // note_wake
};
