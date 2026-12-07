// slottest_nfc.cpp — the NFC slot's test protocol,
// slottest.nfcproto.rv32.elf (T-Display P4 keyboard, README.md). Its Lua
// binding _slottest_nfc(cmd, ...) runs one command against the NFC slot's
// host API (kbd_proto_abi.h: xfer, irq_read) and returns what it measured.
// The protocol never turns the chip's own field on; loop() only counts.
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
