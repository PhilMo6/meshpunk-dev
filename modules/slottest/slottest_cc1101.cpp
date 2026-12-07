// slottest_cc1101.cpp — the CC1101 slot's test protocol,
// slottest.cc1101proto.rv32.elf (T-Display P4 keyboard, README.md). Its Lua
// binding _slottest_cc1101(cmd, ...) runs one command against the CC1101
// slot's host API (kbd_proto_abi.h: xfer, gdo_read, band_set) and returns
// what it measured. Between commands the chip is in IDLE; stop() leaves it
// there and the firmware's stopped hook puts it in the slot's sleep state.
// loop() only counts.
//
// Datasheet: TI SWRS061I ("DS"); errata TI SWRZ020E ("ER"); design note
// DN505 (SWRA114D). The register and strobe numbers are DS Tables 42-44;
// the header byte is bit 7 read, bit 6 burst, bits 5:0 the address
// (DS 10.2). A status register (0x30-0x3D) is read with the burst bit set;
// with it clear those addresses are command strobes (DS 10.2).

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "kbd_proto_abi.h"
#include "slottest.h"

static const Cc1101HostApi* H = nullptr;
static bool     s_started = false;   // start() returned true
static uint32_t s_loops = 0;         // loop() calls since init()

#define CC_READ            0x80
#define CC_BURST           0x40
// Configuration registers.
#define CC_IOCFG1          0x01      // GDO1 = SO: stays 0x2E, 3-state, on the shared MISO (DS 26)
#define CC_FREQ2           0x0D      // FREQ2, FREQ1, FREQ0: 0x0D-0x0F
#define CC_MCSM0           0x18
// MCSM0 bit 1 PIN_CTRL_EN stays 0: with it set, a CSn falling edge issues
// SPWD, STX, SIDLE or SRX by the levels of SCLK and SI (DS 11.3, Table 24).
#define CC_PIN_CTRL_EN     0x02
#define CC_FSCAL1          0x25
#define CC_FSTEST          0x29      // "Do not write to this register" (DS 29.2)
#define CC_PTEST           0x2A      // back to 0x7F before IDLE is left (DS 11.2, 29.2)
#define CC_AGCTEST         0x2B      // "Do not write to this register" (DS 29.2)
#define CC_TEST0           0x2E
#define CC_CONFIG_LAST     0x2E      // configuration registers 0x00-0x2E (DS 10.2)
#define CC_STATUS_FIRST    0x30      // status registers 0x30-0x3D (DS Table 44)
#define CC_STATUS_LAST     0x3D
// Status registers.
#define CC_RSSI            0x34
#define CC_MARCSTATE       0x35      // bits 4:0 the state (DS 29.3)
#define CC_RXBYTES         0x3B      // bit 7 RXFIFO_OVERFLOW, bits 6:0 bytes in the RX FIFO
// Command strobes (DS Table 42).
#define CC_SCAL            0x33      // calibrate the synthesizer, from IDLE
#define CC_SRX             0x34
#define CC_SIDLE           0x36
#define CC_SFRX            0x3A      // flush the RX FIFO, in IDLE
// MARCSTATE values (DS 29.3).
#define CC_MS_IDLE         0x01
#define CC_MS_RX           0x0D
#define CC_MS_RXFIFO_OVERFLOW 0x11
// TEST0's reset value (DS 29.2: TEST0[7:2] 2, VCO_SEL_CAL_EN 1, TEST0[0] 1).
// TEST0 is not kept in SLEEP and is written again after it (ER p.3; the note
// on DS p.65).
#define CC_TEST0_RESET     0x0B
// After a calibration the PLL is not in lock when FSCAL1 reads 0x3F (DS 22.1;
// ER p.3, workaround 2).
#define CC_FSCAL1_NO_LOCK  0x3F
// RSSI_offset, 74 dB (DS 17.3, Table 31: 433 and 868 MHz at 1.2 to 500 kBaud;
// no figure is given for 315 or 915 MHz).
#define CC_RSSI_OFFSET     74
// The wait from RX to the RSSI read when the command names none. DS 17.3
// leaves the RSSI response time to DN505 5.2, which depends on the filter,
// the data rate and the AGC settings: at the reset values (203 kHz filter,
// 115 kBaud) the first update comes after 166 us and each AGC gain step adds
// at most 80 us (DN505 Eq. 3, 5, 8, computed).
#define CC_RSSI_WAIT_US      1000
#define CC_RSSI_WAIT_MAX_US  20000
// Polls of MARCSTATE: the wait between two reads, and the bounds.
//  - to IDLE after SIDLE: RX to IDLE takes about 0.1 us without
//    calibration, and SIDLE never calibrates (DS Table 34; 19.4);
//  - SCAL: manual calibration takes 735 us (DS Table 34);
//  - IDLE to RX: 75 us without calibration, 799 us with it when
//    MCSM0.FS_AUTOCAL is 01 (DS Table 34).
#define CC_POLL_US         20
#define CC_IDLE_BOUND_US   1000
#define CC_CAL_BOUND_US    3000
#define CC_RX_BOUND_US     3000

// ── Transfers (one xfer = one SPI transaction under the SPI lock) ───────────

static bool cc_strobe(uint8_t strobe) {
    return H->xfer(&strobe, nullptr, 1);
}

// One register read with header hdr.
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
// SLEEP wakes into IDLE at the strobe's CSn low (DS 19.3; xfer waits for SO
// low, CHIP_RDYn, DS 10.1).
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

// The frequency bands (DS Table 3).
static bool cc_in_band(float mhz) {
    return (mhz >= 300.0f && mhz <= 348.0f) || (mhz >= 387.0f && mhz <= 464.0f) ||
           (mhz >= 779.0f && mhz <= 928.0f);
}

// One RSSI reading at the frequency word `word`, the chip in IDLE before and
// after:
//  1. IDLE (frequency registers are changed only in IDLE, DS 21);
//  2. FREQ2-FREQ0 in one burst write (DS 10.2);
//  3. SCAL: a calibration before a new frequency is used (DS 22.1); SCAL
//     works from IDLE whatever MCSM0.FS_AUTOCAL holds (DS Table 42); then
//     the lock check, FSCAL1 not 0x3F (DS 22.1; ER p.3);
//  4. SRX and MARCSTATE = RX;
//  5. wait_us for the RSSI to settle (DS 17.3; DN505 5.2);
//  6. RSSI read until two reads agree (ER p.6);
//  7. IDLE, then SFRX, which empties the RX FIFO of anything received (DS
//     Table 42: SFRX in IDLE).
// NULL when every step worked, else what failed. A failure after SRX sends
// the chip to IDLE.
static const char* cc_measure(uint32_t word, uint32_t wait_us, uint8_t* raw, uint8_t* fscal1) {
    if (!cc_to_idle()) return "IDLE not reached";
    const uint8_t tx[4] = { (uint8_t)(CC_BURST | CC_FREQ2), (uint8_t)(word >> 16),
                            (uint8_t)(word >> 8), (uint8_t)word };
    if (!H->xfer(tx, nullptr, 4)) return "FREQ2-FREQ0 write failed";
    if (!cc_calibrate()) {
        cc_to_idle();
        return "SCAL did not end in IDLE";
    }
    if (!cc_read((uint8_t)(CC_READ | CC_FSCAL1), fscal1)) return "FSCAL1 read failed";
    if (*fscal1 == CC_FSCAL1_NO_LOCK) return "PLL not in lock after SCAL (FSCAL1 0x3F)";
    if (!cc_strobe(CC_SRX) || !cc_wait_state(CC_MS_RX, CC_RX_BOUND_US)) {
        cc_to_idle();
        return "RX not reached";
    }
    st_wait_us(&H->host, wait_us);
    const bool read = cc_read_status(CC_RSSI, raw);
    if (!cc_to_idle()) return "IDLE not reached after the RSSI read";
    if (!read) return "RSSI read failed";
    if (!cc_strobe(CC_SFRX)) return "SFRX failed";
    return nullptr;
}

// One stay in RX at the frequency word `word`: steps 1 to 5 of cc_measure
// without the lock check, then RSSI, MARCSTATE and RXBYTES read as the stay
// left the chip, then IDLE (from RXFIFO_OVERFLOW through SFRX, that state's
// exit, DS Table 42) and SFRX. NULL when every step worked.
static const char* cc_hold(uint32_t word, uint32_t wait_us, uint8_t* raw, uint8_t* state,
                           uint8_t* rxbytes) {
    if (!cc_to_idle()) return "IDLE not reached";
    const uint8_t tx[4] = { (uint8_t)(CC_BURST | CC_FREQ2), (uint8_t)(word >> 16),
                            (uint8_t)(word >> 8), (uint8_t)word };
    if (!H->xfer(tx, nullptr, 4)) return "FREQ2-FREQ0 write failed";
    if (!cc_calibrate()) {
        cc_to_idle();
        return "SCAL did not end in IDLE";
    }
    if (!cc_strobe(CC_SRX) || !cc_wait_state(CC_MS_RX, CC_RX_BOUND_US)) {
        cc_to_idle();
        return "RX not reached";
    }
    st_wait_us(&H->host, wait_us);
    const bool read = cc_read_status(CC_RSSI, raw) && cc_marcstate(state) &&
                      cc_read_status(CC_RXBYTES, rxbytes);
    if (*state == CC_MS_RXFIFO_OVERFLOW) cc_strobe(CC_SFRX);
    if (!cc_to_idle()) return "IDLE not reached after the stay";
    if (!read) return "a status read failed";
    if (!cc_strobe(CC_SFRX)) return "SFRX failed";
    return nullptr;
}

// ── The binding ─────────────────────────────────────────────────────────────
// _slottest_cc1101(cmd, ...):
//  "info", "error"            slottest.h
//  "reg", addr             -> the register's value: configuration register
//                             0x00-0x2E (header 0x80 | addr) or status
//                             register 0x30-0x3D (header 0xC0 | addr, read
//                             until two reads agree)
//  "reg", addr, value      -> the value read back after writing configuration
//                             register addr (0x00-0x2E; not 0x01 IOCFG1,
//                             0x29 FSTEST, 0x2A PTEST, 0x2B AGCTEST, nor
//                             MCSM0 with PIN_CTRL_EN); nil, reason
//  "band", mhz             -> band_set(mhz): true or false
//  "gdo", n                -> gdo_read(n): 0, 1, or -1
//  "rssi", mhz [, wait_us] -> dBm, raw RSSI, FSCAL1: one reading at mhz
//                             (300-348, 387-464 or 779-928) with the 26 MHz
//                             crystal formula f = 26 MHz / 2^16 * FREQ
//                             (DS 21, CHANNR 0), wait_us default 1000, at most
//                             20000; nil, reason. The reading goes through
//                             the filter path "band" set last (start(): 868 /
//                             915): "band", 315 or 434 first for a reading in
//                             those bands
//  "hold", mhz, wait_us    -> dBm, MARCSTATE, RXBYTES: wait_us (at most
//                             20000) in RX at mhz, the three read before RX
//                             is left; nil, reason
static int st_lua(void* Lv) {
    lua_State* L = (lua_State*)Lv;
    const char* cmd = luaL_checklstring(L, 1, nullptr);
    const int common = st_common_cmd(L, cmd, "cc1101", CC1101_PROTO_ABI_VERSION, s_started, s_loops);
    if (common >= 0) return common;

    if (strcmp(cmd, "reg") == 0) {
        const uint8_t addr = (uint8_t)st_int_arg(L, 2, true, 0, 0, CC_STATUS_LAST, "reg: addr");
        // luaL_error's formats have no %X: the texts with an address in hex
        // are made with snprintf.
        char msg[64];
        if (addr > CC_CONFIG_LAST && addr < CC_STATUS_FIRST) {
            snprintf(msg, sizeof(msg), "reg: 0x%02X is no register", (unsigned)addr);
            return luaL_error(L, "%s", msg);
        }
        uint8_t val = 0;
        if (lua_isnoneornil(L, 3)) {
            const bool ok = addr >= CC_STATUS_FIRST ? cc_read_status(addr, &val)
                                                    : cc_read((uint8_t)(CC_READ | addr), &val);
            if (!ok) return st_fail(L, "SO did not go low");
            lua_pushinteger(L, (lua_Integer)val);
            return 1;
        }
        const uint8_t value = (uint8_t)st_int_arg(L, 3, true, 0, 0, 255, "reg: value");
        if (addr >= CC_STATUS_FIRST) return luaL_error(L, "reg: status registers are read only");
        if (addr == CC_IOCFG1) return luaL_error(L, "reg: IOCFG1 stays 0x2E (GDO1 is SO on the shared bus)");
        if (addr == CC_MCSM0 && (value & CC_PIN_CTRL_EN))
            return luaL_error(L, "reg: MCSM0.PIN_CTRL_EN stays 0 (pin control mode, SWRS061 11.3)");
        if (addr == CC_FSTEST || addr == CC_PTEST || addr == CC_AGCTEST) {
            snprintf(msg, sizeof(msg), "reg: 0x%02X is not written (SWRS061 29.2)", (unsigned)addr);
            return luaL_error(L, "%s", msg);
        }
        if (!cc_write(addr, value) || !cc_read((uint8_t)(CC_READ | addr), &val))
            return st_fail(L, "SO did not go low");
        lua_pushinteger(L, (lua_Integer)val);
        return 1;
    }
    if (strcmp(cmd, "band") == 0) {
        const int mhz = (int)luaL_checkinteger(L, 2);
        lua_pushboolean(L, H->band_set(mhz) ? 1 : 0);
        return 1;
    }
    if (strcmp(cmd, "gdo") == 0) {
        const int n = (int)luaL_checkinteger(L, 2);
        lua_pushinteger(L, (lua_Integer)H->gdo_read(n));
        return 1;
    }
    if (strcmp(cmd, "rssi") == 0) {
        const float mhz = (float)luaL_checknumber(L, 2);
        const uint32_t wait_us = (uint32_t)st_int_arg(L, 3, false, CC_RSSI_WAIT_US, 0,
                                                      CC_RSSI_WAIT_MAX_US, "rssi: wait_us");
        if (!cc_in_band(mhz)) return luaL_error(L, "rssi: 300-348, 387-464 or 779-928 MHz expected");
        // FREQ = f * 2^16 / 26 MHz = kHz * 4096 / 1625, rounded; kHz * 4096
        // stays below 2^32 up to 928 MHz.
        const uint32_t khz = (uint32_t)(mhz * 1000.0f + 0.5f);
        const uint32_t word = (khz * 4096u + 812u) / 1625u;
        uint8_t raw = 0, fscal1 = 0;
        const char* failed = cc_measure(word, wait_us, &raw, &fscal1);
        if (failed) {
            char msg[80];
            snprintf(msg, sizeof(msg), "rssi at %u kHz: %s", (unsigned)khz, failed);
            return st_fail(L, msg);
        }
        // DS 17.3: two's complement in 0.5 dB steps, minus RSSI_offset.
        const int dec = raw >= 128 ? (int)raw - 256 : (int)raw;
        lua_pushnumber(L, (lua_Number)((float)dec / 2.0f - (float)CC_RSSI_OFFSET));
        lua_pushinteger(L, (lua_Integer)raw);
        lua_pushinteger(L, (lua_Integer)fscal1);
        return 3;
    }
    if (strcmp(cmd, "hold") == 0) {
        const float mhz = (float)luaL_checknumber(L, 2);
        const uint32_t wait_us = (uint32_t)st_int_arg(L, 3, true, 0, 0, CC_RSSI_WAIT_MAX_US,
                                                      "hold: wait_us");
        if (!cc_in_band(mhz)) return luaL_error(L, "hold: 300-348, 387-464 or 779-928 MHz expected");
        const uint32_t khz = (uint32_t)(mhz * 1000.0f + 0.5f);
        const uint32_t word = (khz * 4096u + 812u) / 1625u;
        uint8_t raw = 0, state = 0, rxbytes = 0;
        const char* failed = cc_hold(word, wait_us, &raw, &state, &rxbytes);
        if (failed) {
            char msg[80];
            snprintf(msg, sizeof(msg), "hold at %u kHz: %s", (unsigned)khz, failed);
            return st_fail(L, msg);
        }
        const int dec = raw >= 128 ? (int)raw - 256 : (int)raw;
        lua_pushnumber(L, (lua_Number)((float)dec / 2.0f - (float)CC_RSSI_OFFSET));
        lua_pushinteger(L, (lua_Integer)state);
        lua_pushinteger(L, (lua_Integer)rxbytes);
        return 3;
    }
    return st_unknown_cmd(L, cmd, "cc1101");
}

// ── The protocol ────────────────────────────────────────────────────────────

static bool st_init(const void* host, const char* dir) {
    (void)dir;
    const Cc1101HostApi* h = (const Cc1101HostApi*)host;
    if (!h || h->host.abi < CC1101_PROTO_ABI_VERSION) return false;
    H = h;
    s_started = false;
    s_loops = 0;
    H->host.log("slottest: init");
    return true;
}

// The chip is asleep or in IDLE here (kbd_proto_abi.h). SIDLE wakes it into
// IDLE; TEST0 gets its reset value back; the filter switch is set for
// 868 / 915 MHz. Of the registers SLEEP loses (0x29-0x2E, DS 29.2), TEST0 is
// the one the datasheet asks to write again (CC_TEST0_RESET); the chip forces
// TEST2 and TEST1 to their wake values itself, and FSTEST, PTEST and AGCTEST
// are never written ("reg" refuses them). The sleep state's MCSM0 (0x08) and
// IOCFG0 / IOCFG2 (0x2F) change nothing the commands use: "rssi" calibrates
// with SCAL, which works whatever FS_AUTOCAL holds (DS Table 42), PO_TIMEOUT
// counts only as the crystal starts on a wake, and "gdo" reads whatever the
// pins output.
static bool st_start(void) {
    if (!cc_to_idle()) {
        H->host.log("slottest: start: IDLE not reached");
        return false;
    }
    if (!cc_write(CC_TEST0, CC_TEST0_RESET)) {
        H->host.log("slottest: start: TEST0 write failed (SO did not go low)");
        return false;
    }
    if (!H->band_set(915)) {
        H->host.log("slottest: start: band_set(915) failed");
        return false;
    }
    s_started = true;
    H->host.log("slottest: started, chip in IDLE, filter switch 868/915");
    return true;
}

static void st_loop(void) {
    s_loops++;
}

// The firmware puts the chip to sleep and returns the filter switch lines to
// inputs right after stop() (kbd_proto_abi.h THE CHIP).
static void st_stop(void) {
    s_started = false;
}

static void st_lua_open(void* L) {
    H->host.lua_bind(L, "_slottest_cc1101", st_lua);
}

extern "C" const Cc1101ProtoOps cc1101proto_ops = {
    CC1101_PROTO_ABI_VERSION,
    SLOTTEST_ID,
    SLOTTEST_NAME,
    nullptr,            // needs: none
    st_init,
    st_start,
    st_loop,
    st_stop,
    nullptr,            // flush: nothing to persist
    st_lua_open,
    nullptr,            // lua_close: no reference to a Lua state is kept
    nullptr,            // lua_tick
};
