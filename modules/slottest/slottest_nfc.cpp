// slottest_nfc.cpp — the NFC slot's test protocol,
// slottest.nfcproto.rv32.elf (T-Display P4 keyboard, README.md). Its Lua
// binding _slottest_nfc(cmd, ...) runs one command against the NFC slot's
// host API (kbd_proto_abi.h: xfer, irq_read) and returns what it measured.
// The chip's own field is on only inside the "own" command, for its three
// direct commands; loop() only counts.
//
// Datasheet: ST DS12484 Rev 8 ("DS"); errata ES0513 Rev 4. SPI frames
// (DS 4.3.3, Table 11): 00 + address = register write, 01 + address =
// register read, both with address auto-increment. Register reads and
// writes work in every operating mode (DS 4.3.3). All registers used here
// are in space A (DS Table 17).

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "kbd_proto_abi.h"
#include "slottest.h"

static const NfcHostApi* H = nullptr;
static bool     s_started = false;   // start() returned true
static uint32_t s_loops = 0;         // loop() calls since init()
static bool     s_fd_on = false;     // "field" turned the external field detector on

#define NFC_READ           0x40
// Registers.
#define NFC_OP_CONTROL     0x02      // 7 en, 6 rx_en, 5 rx_chn, 4 rx_man, 3 tx_en, 2 wu,
                                     // 1:0 en_fd_c (DS Table 21)
#define NFC_IRQ_MAIN       0x1A      // 0x1A-0x1D: main, timer and NFC, error and
                                     // wake-up, passive target interrupts; a read
                                     // clears the register (DS 4.3.1, Tables 62-65)
#define NFC_AUX_DISPLAY    0x31      // 6 efd_o, 1 en_peer (DS Table 98)
#define NFC_IC_IDENTITY    0x3F      // 7:3 ic_type, 2:0 ic_rev (DS Table 117)
// Operation control 0x02: en_fd_c = 10, the external field detector on with
// the peer detection threshold; with the other bits 0 it runs in low power
// mode (DS 4.2.10, Table 21).
#define NFC_OP_FD_PEER     0x02
// Operation control bits that put the chip's own field on the antenna:
// tx_en (bit 3), and wu (bit 2), whose wake-up measurements pulse it (DS
// Table 21, 4.2.5).
#define NFC_OP_DRIVES_ANTENNA 0x0C
// The "own" command. Direct commands (DS Table 13): Measure amplitude and
// Measure phase turn the transmitter on for their conversion (25 us at
// most, DS 4.4.8), Adjust regulators for 5 ms at most (DS 4.4.10). Each ends
// with I_dct, and the chip takes no SPI access before that (DS 4.3.5).
#define NFC_CMD_MEAS_AMPLITUDE 0xD3
#define NFC_CMD_ADJUST_REG     0xD6
#define NFC_CMD_MEAS_PHASE     0xD9
#define NFC_IO_CONF2       0x01      // 7 sup3V, 5 aat_en (DS Table 20)
#define NFC_AD_RESULT      0x25      // the A/D converter output (DS 4.4.8)
#define NFC_REG_CONTROL    0x2C      // 7 reg_s (DS 4.4.10)
#define NFC_IO2_SUP3V      0x80
#define NFC_IO2_AAT_EN     0x20
#define NFC_REG_S          0x80
#define NFC_OP_EN          0x80      // Ready mode: oscillator and regulators on
#define NFC_AUX_OSC_OK     0x10
#define NFC_IRQ_DCT        0x80      // 0x1B bit 7: a direct command ended
// Waits that are not datasheet figures: the oscillator start and the IRQ
// line after a direct command (the longest command takes 5 ms).
#define NFC_OSC_WAIT_US    20000
#define NFC_CMD_WAIT_US    10000
#define NFC_AUX_EFD_O      0x40
// The wait after turning the detector on before efd_o is read. DS12484
// states no time for the detector to follow a field; 2 ms is not a
// datasheet figure.
#define NFC_FD_WAIT_US     2000

static bool nfc_write(uint8_t reg, uint8_t val) {
    const uint8_t tx[2] = { (uint8_t)(reg & 0x3F), val };
    return H->xfer(tx, nullptr, 2);
}

static bool nfc_read(uint8_t reg, uint8_t* val) {
    const uint8_t tx[2] = { (uint8_t)(NFC_READ | (reg & 0x3F)), 0x00 };
    uint8_t rx[2] = { 0, 0 };
    if (!H->xfer(tx, rx, 2)) return false;
    *val = rx[1];
    return true;
}

// The four interrupt registers read in one frame, which clears them, with
// 00h dummy bytes (ES0513 1.2.3). irq: 4 bytes, or NULL.
static bool nfc_irq_read4(uint8_t* irq) {
    const uint8_t tx[5] = { (uint8_t)(NFC_READ | NFC_IRQ_MAIN), 0x00, 0x00, 0x00, 0x00 };
    uint8_t rx[5] = { 0, 0, 0, 0, 0 };
    if (!H->xfer(tx, rx, 5)) return false;
    if (irq) memcpy(irq, rx + 1, 4);
    return true;
}

// One direct command, the wait for the IRQ line (NFC_CMD_WAIT_US at most),
// then the interrupt registers. true: the command ended with I_dct.
static bool nfc_command(uint8_t cmd) {
    const uint8_t c[1] = { cmd };
    if (!H->xfer(c, nullptr, 1)) return false;
    uint32_t waited = 0;
    while (!H->irq_read() && waited < NFC_CMD_WAIT_US) {
        st_wait_us(&H->host, 100);
        waited += 100;
    }
    uint8_t irq[4] = { 0, 0, 0, 0 };
    if (!nfc_irq_read4(irq)) return false;
    return (irq[1] & NFC_IRQ_DCT) != 0;
}

// ── The binding ─────────────────────────────────────────────────────────────
// _slottest_nfc(cmd, ...):
//  "info", "error"   slottest.h
//  "id"           -> IC identity, its type (bits 7:3; 5 = ST25R3916/7) and
//                    revision (bits 2:0)
//  "field"        -> present (efd_o), the auxiliary display register; the
//                    first "field" after start() turns the detector on
//                    (operation control 0x02) and waits 2 ms
//  "irq"          -> { level = irq_read() before, main, timer_nfc,
//                    error_wakeup, passive_target = the interrupt registers
//                    0x1A-0x1D (read in one frame, which clears them),
//                    level_after = irq_read() after }
//  "reg", addr [, n] -> the n (1 to 16, default 1) registers of space A
//                    from addr (0 to 0x3F), one integer each, read in one
//                    frame (a read of 0x1A-0x1D clears those)
//  "wreg", addr, val -> true: one register of space A written. A value for
//                    operation control (0x02) with tx_en (bit 3) or wu
//                    (bit 2) set is refused: either drives the antenna
//  "own" [, aat]  -> { osc_ok, osc_wait_us, reg_done, amp_done, phase_done,
//                    amp, phase }: Ready mode (aat true: the antenna tuning
//                    outputs on too), Adjust regulators, Measure amplitude,
//                    Measure phase, then power-down mode again. amp: 1 LSB
//                    = 13.02 mVpp on an RFI pin (DS 4.4.8); phase: angle =
//                    17 + (1 - phase / 255) x 146 degrees (DS 4.4.11). The
//                    chip's own field is on during the three commands
//  "crash"        -> does not return: a store to address 0 in this module's
//                    code, so the device panics and restarts. For the
//                    firmware's panic record (src/panic_record.h)
static int st_lua(void* Lv) {
    lua_State* L = (lua_State*)Lv;
    const char* cmd = luaL_checklstring(L, 1, nullptr);
    const int common = st_common_cmd(L, cmd, "nfc", NFC_PROTO_ABI_VERSION, s_started, s_loops);
    if (common >= 0) return common;

    if (strcmp(cmd, "id") == 0) {
        uint8_t id = 0;
        if (!nfc_read(NFC_IC_IDENTITY, &id)) return st_fail(L, "transfer failed");
        lua_pushinteger(L, (lua_Integer)id);
        lua_pushinteger(L, (lua_Integer)(id >> 3));
        lua_pushinteger(L, (lua_Integer)(id & 0x07));
        return 3;
    }
    if (strcmp(cmd, "field") == 0) {
        if (!s_fd_on) {
            if (!nfc_write(NFC_OP_CONTROL, NFC_OP_FD_PEER)) return st_fail(L, "transfer failed");
            s_fd_on = true;
            st_wait_us(&H->host, NFC_FD_WAIT_US);
        }
        uint8_t aux = 0;
        if (!nfc_read(NFC_AUX_DISPLAY, &aux)) return st_fail(L, "transfer failed");
        lua_pushboolean(L, (aux & NFC_AUX_EFD_O) ? 1 : 0);
        lua_pushinteger(L, (lua_Integer)aux);
        return 2;
    }
    if (strcmp(cmd, "irq") == 0) {
        // One frame from 0x1A with 00h dummy bytes (MOSI low after the
        // address: ES0513 1.2.3).
        const int level = H->irq_read();
        const uint8_t tx[5] = { (uint8_t)(NFC_READ | NFC_IRQ_MAIN), 0x00, 0x00, 0x00, 0x00 };
        uint8_t rx[5] = { 0, 0, 0, 0, 0 };
        if (!H->xfer(tx, rx, 5)) return st_fail(L, "transfer failed");
        const int after = H->irq_read();
        lua_createtable(L, 0, 6);
        st_set_int(L, "level", (lua_Integer)level);
        st_set_int(L, "main", (lua_Integer)rx[1]);
        st_set_int(L, "timer_nfc", (lua_Integer)rx[2]);
        st_set_int(L, "error_wakeup", (lua_Integer)rx[3]);
        st_set_int(L, "passive_target", (lua_Integer)rx[4]);
        st_set_int(L, "level_after", (lua_Integer)after);
        return 1;
    }
    if (strcmp(cmd, "own") == 0) {
        const bool aat = lua_gettop(L) >= 2 && st_bool_arg(L, 2, "aat");
        uint8_t aux = 0, amp = 0, phase = 0;
        bool ok = nfc_write(NFC_IO_CONF2, (uint8_t)(NFC_IO2_SUP3V | (aat ? NFC_IO2_AAT_EN : 0)));
        ok = ok && nfc_write(NFC_OP_CONTROL, NFC_OP_EN);
        uint32_t waited = 0;
        while (ok) {
            ok = nfc_read(NFC_AUX_DISPLAY, &aux);
            if (!ok || (aux & NFC_AUX_OSC_OK) || waited >= NFC_OSC_WAIT_US) break;
            st_wait_us(&H->host, 500);
            waited += 500;
        }
        const bool osc = ok && (aux & NFC_AUX_OSC_OK) != 0;
        bool reg_done = false, amp_done = false, phase_done = false;
        if (osc) {
            // reg_s set and cleared before Adjust regulators (DS 4.4.10).
            ok = nfc_irq_read4(nullptr) && nfc_write(NFC_REG_CONTROL, NFC_REG_S) &&
                 nfc_write(NFC_REG_CONTROL, 0x00);
            if (ok) reg_done = nfc_command(NFC_CMD_ADJUST_REG);
            if (ok) amp_done = nfc_command(NFC_CMD_MEAS_AMPLITUDE) && nfc_read(NFC_AD_RESULT, &amp);
            if (ok) phase_done = nfc_command(NFC_CMD_MEAS_PHASE) && nfc_read(NFC_AD_RESULT, &phase);
        }
        nfc_write(NFC_OP_CONTROL, 0x00);
        nfc_write(NFC_IO_CONF2, NFC_IO2_SUP3V);
        nfc_irq_read4(nullptr);
        s_fd_on = false;
        if (!ok) return st_fail(L, "transfer failed");
        lua_createtable(L, 0, 7);
        st_set_bool(L, "osc_ok", osc);
        st_set_int(L, "osc_wait_us", (lua_Integer)waited);
        st_set_bool(L, "reg_done", reg_done);
        st_set_bool(L, "amp_done", amp_done);
        st_set_bool(L, "phase_done", phase_done);
        st_set_int(L, "amp", (lua_Integer)amp);
        st_set_int(L, "phase", (lua_Integer)phase);
        return 1;
    }
    if (strcmp(cmd, "crash") == 0) {
        H->host.log("slottest: the crash command: a store to address 0");
        volatile uint32_t* const nowhere = (volatile uint32_t*)0;
        *nowhere = 0x51077E57u;
        return 0;
    }
    if (strcmp(cmd, "reg") == 0) {
        const int addr = (int)st_int_arg(L, 2, true, 0, 0, 0x3F, "addr");
        const int n = (int)st_int_arg(L, 3, false, 1, 1, 16, "n");
        if (addr + n > 0x40) return st_fail(L, "addr + n runs past 0x3F");
        uint8_t tx[17] = { 0 };
        uint8_t rx[17] = { 0 };
        tx[0] = (uint8_t)(NFC_READ | addr);
        if (!H->xfer(tx, rx, (size_t)n + 1)) return st_fail(L, "transfer failed");
        for (int i = 0; i < n; i++) lua_pushinteger(L, (lua_Integer)rx[i + 1]);
        return n;
    }
    if (strcmp(cmd, "wreg") == 0) {
        const int addr = (int)st_int_arg(L, 2, true, 0, 0, 0x3F, "addr");
        const int val = (int)st_int_arg(L, 3, true, 0, 0, 0xFF, "val");
        if (addr == NFC_OP_CONTROL && (val & NFC_OP_DRIVES_ANTENNA)) {
            return st_fail(L, "tx_en or wu set: \"wreg\" does not drive the antenna");
        }
        if (!nfc_write((uint8_t)addr, (uint8_t)val)) return st_fail(L, "transfer failed");
        lua_pushboolean(L, 1);
        return 1;
    }
    return st_unknown_cmd(L, cmd, "nfc");
}

// ── The protocol ────────────────────────────────────────────────────────────

static bool st_init(const void* host, const char* dir) {
    (void)dir;
    const NfcHostApi* h = (const NfcHostApi*)host;
    if (!h || h->host.abi < NFC_PROTO_ABI_VERSION) return false;
    H = h;
    s_started = false;
    s_loops = 0;
    s_fd_on = false;
    H->host.log("slottest: init");
    return true;
}

// Operation control is 0x00, power-down mode, when the boot probe, the
// slot's "none" or the firmware's off state after a stop() left the chip
// (kbd_proto_abi.h); the commands need nothing more.
static bool st_start(void) {
    s_fd_on = false;
    s_started = true;
    H->host.log("slottest: started");
    return true;
}

static void st_loop(void) {
    s_loops++;
}

// The firmware writes the chip's off state right after stop()
// (kbd_proto_abi.h THE CHIP); its operation control 0x00 also ends the field
// detection "field" turned on.
static void st_stop(void) {
    s_started = false;
    s_fd_on = false;
}

static void st_lua_open(void* L) {
    H->host.lua_bind(L, "_slottest_nfc", st_lua);
}

extern "C" const NfcProtoOps nfcproto_ops = {
    NFC_PROTO_ABI_VERSION,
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
