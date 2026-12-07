// spectrum_nfc.cpp — the NFC slot's spectrum protocol,
// spectrum.nfcproto.rv32.elf (T-Display P4 keyboard, README.md). It
// measures how strong a 13.56 MHz field from outside (a reader, a phone) is
// at the chip's receive pin, with the ST25R3916's external field detector.
// The chip's own field stays off: nothing here transmits.
//
// Datasheet: ST DS12484 Rev 8 ("DS"). SPI frames (DS 4.3.3, Table 11): 00 +
// address = register write, 01 + address = register read. The detector
// compares the level on RFI1 with a threshold and shows the result in efd_o
// (DS 4.2.10). With operation control en_fd_c = 10 it uses the peer
// detection threshold and runs with the rest of the chip off (DS Table 21).
// That threshold has eight values (DS Table 87); activation and
// deactivation are set to the same one (DS Tables 83, 86), and efd_o then
// says whether the field is above it. A reading steps through the eight
// values. The datasheet gives no time for efd_o to follow a new threshold:
// the wait is an option.

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "kbd_proto_abi.h"
#include "spectrum.h"

static const NfcHostApi* H = nullptr;

#define NFC_READ            0x40
#define NFC_OP_CONTROL      0x02     // 1:0 en_fd_c (DS Table 21)
#define NFC_IRQ_MAIN        0x1A     // 0x1A-0x1D: a read clears them (DS 4.3.1)
#define NFC_EFD_ACT         0x2A     // 6:4 trg_l, 3:0 rfe_t (DS Table 83)
#define NFC_EFD_DEACT       0x2B     // 6:4 trg_ld, 3:0 rfe_td (DS Table 86)
#define NFC_AUX_DISPLAY     0x31     // 6 efd_o, 1 en_peer (DS Table 98)
#define NFC_IC_IDENTITY     0x3F     // 7:3 ic_type, 2:0 ic_rev (DS Table 117)
#define NFC_OP_OFF          0x00     // power-down mode
#define NFC_OP_FD_PEER      0x02     // en_fd_c = 10
#define NFC_AUX_EFD_O       0x40
#define NFC_AUX_EN_PEER     0x02
#define NFC_IC_TYPE_3916    5        // DS Table 117
// Both threshold registers reset to 0x33: code 3, 205 mVpp, for the peer
// detection threshold (bits 6:4) and for the collision avoidance threshold
// (bits 3:0). Every write here sets the collision avoidance threshold to
// that value.
#define NFC_EFD_RESET_CODE  3
#define NFC_EFD_RFE         0x03
#define NFC_LEVELS          8
// The wait after the detector is turned on. The datasheet gives none.
#define NFC_ON_WAIT_MS      2
#define SP_SETTLE_MS        4
#define SP_SETTLE_MAX_MS    50
#define SP_HIST             64

// The peer detection thresholds in mVpp at RFI1, code 0 to 7 (DS Table 87).
static const uint16_t kMvpp[NFC_LEVELS] = { 75, 105, 150, 205, 290, 400, 560, 800 };

enum Phase { PH_ON, PH_ON_WAIT, PH_SET, PH_READ };

static bool     s_started = false;   // start() returned true
static bool     s_running = false;   // _spec_nfc_start to _spec_nfc_stop
static bool     s_on = false;        // the detector is on
static Phase    s_phase = PH_ON;
static uint8_t  s_identity = 0;
static uint32_t s_settle_ms = SP_SETTLE_MS;
static uint32_t s_t = 0;             // millis32 of the last write
static int      s_act = NFC_EFD_RESET_CODE;   // the activation threshold's code in the chip
static int      s_k = 0;             // the code being measured
static uint8_t  s_mask_cur = 0;      // the running reading: bit n = above threshold n
static uint8_t  s_mask = 0;          // the last completed reading
static uint8_t  s_level = 0;         // thresholds the last reading was above, 0 to 8
static uint32_t s_seq = 0;           // completed readings since _start
static uint32_t s_fails = 0;         // failed transfers since _start
static const char* s_error = nullptr;
static uint8_t  s_hist[SP_HIST];     // the last levels, a ring
static uint8_t  s_hist_n = 0, s_hist_at = 0;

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

// Both thresholds to code (0 to 7). The deactivation threshold is never
// above the activation threshold (DS 4.2.10): on the way up the activation
// register is written first, on the way down the deactivation register.
// s_act follows every write of the activation register.
static bool efd_set(int code) {
    const uint8_t val = (uint8_t)((code << 4) | NFC_EFD_RFE);
    if (code >= s_act) {
        if (!nfc_write(NFC_EFD_ACT, val)) return false;
        s_act = code;
        return nfc_write(NFC_EFD_DEACT, val);
    }
    if (!nfc_write(NFC_EFD_DEACT, val) || !nfc_write(NFC_EFD_ACT, val)) return false;
    s_act = code;
    return true;
}

// The detector off, the thresholds at their reset value and the interrupt
// registers read (the detector's on and off events set I_eon and I_eof,
// and a read clears them: DS Table 63).
static void efd_off(void) {
    if (!s_on) return;
    nfc_write(NFC_OP_CONTROL, NFC_OP_OFF);
    efd_set(NFC_EFD_RESET_CODE);
    const uint8_t tx[5] = { (uint8_t)(NFC_READ | NFC_IRQ_MAIN), 0x00, 0x00, 0x00, 0x00 };
    H->xfer(tx, nullptr, 5);
    s_on = false;
}

// ── Bindings ────────────────────────────────────────────────────────────────

// _spec_nfc_info() -> { id, slot, abi, running, identity, levels = { 75,
// 105, 150, 205, 290, 400, 560, 800 } }: identity = the chip's IC identity
// register; levels = the thresholds in mVpp at the chip's receive pin.
static int sp_info(void* Lv) {
    lua_State* L = (lua_State*)Lv;
    lua_createtable(L, 0, 6);
    sp_set_str(L, "id", SPECTRUM_ID);
    sp_set_str(L, "slot", "nfc");
    sp_set_int(L, "abi", NFC_PROTO_ABI_VERSION);
    sp_set_bool(L, "running", s_running);
    sp_set_int(L, "identity", s_identity);
    lua_createtable(L, NFC_LEVELS, 0);
    for (int i = 0; i < NFC_LEVELS; i++) {
        lua_pushinteger(L, kMvpp[i]);
        lua_rawseti(L, -2, i + 1);
    }
    lua_setfield(L, -2, "levels");
    return 1;
}

// _spec_nfc_start{ settle_ms } -> true, or nil and a reason. settle_ms 1 to
// 50 (default 4): the wait between a new threshold and the reading. The
// readings repeat until _spec_nfc_stop().
static int sp_start(void* Lv) {
    lua_State* L = (lua_State*)Lv;
    const bool have = sp_opts(L, "_spec_nfc_start");
    if (!s_started) return sp_fail(L, "the chip did not start");
    const float settle = sp_opt_num(L, have, "settle_ms", (float)SP_SETTLE_MS);
    if (!(settle >= 1.0f && settle <= (float)SP_SETTLE_MAX_MS)) return sp_fail(L, "settle_ms: 1 to 50");
    s_settle_ms = (uint32_t)settle;
    s_seq = 0;
    s_fails = 0;
    s_mask = 0;
    s_level = 0;
    s_hist_n = 0;
    s_hist_at = 0;
    s_error = nullptr;
    s_phase = s_on ? PH_SET : PH_ON;
    s_k = 0;
    s_mask_cur = 0;
    s_running = true;
    lua_pushboolean(L, 1);
    return 1;
}

// _spec_nfc_read() -> { running, seq, level, mask, mv, fails, hist [,
// error] }: seq = readings completed since _start; level = how many of the
// eight thresholds the field was above in the last reading (0 = below 75
// mVpp, 8 = above 800); mask = bit n set when it was above threshold n (a
// steady field sets the low bits only); mv = the highest threshold it was
// above, 0 for none; hist = the last levels, at most 64, oldest first, one
// byte each; fails = failed transfers; error = why the readings stopped by
// themselves.
static int sp_read(void* Lv) {
    lua_State* L = (lua_State*)Lv;
    uint8_t hist[SP_HIST];
    const uint8_t first = s_hist_n < SP_HIST ? 0 : s_hist_at;
    for (uint8_t i = 0; i < s_hist_n; i++) hist[i] = s_hist[(first + i) % SP_HIST];
    int top = -1;
    for (int i = 0; i < NFC_LEVELS; i++) {
        if (s_mask & (1u << i)) top = i;
    }
    lua_createtable(L, 0, 8);
    sp_set_bool(L, "running", s_running);
    sp_set_int(L, "seq", (lua_Integer)s_seq);
    sp_set_int(L, "level", s_level);
    sp_set_int(L, "mask", s_mask);
    sp_set_int(L, "mv", top < 0 ? 0 : kMvpp[top]);
    sp_set_int(L, "fails", (lua_Integer)s_fails);
    sp_set_bytes(L, "hist", hist, s_hist_n);
    if (s_error) sp_set_str(L, "error", s_error);
    return 1;
}

// _spec_nfc_stop() -> true. loop() turns the detector off.
static int sp_stop(void* Lv) {
    lua_State* L = (lua_State*)Lv;
    s_running = false;
    lua_pushboolean(L, 1);
    return 1;
}

// ── The protocol ────────────────────────────────────────────────────────────

static bool sp_init(const void* host, const char* dir) {
    (void)dir;
    const NfcHostApi* h = (const NfcHostApi*)host;
    if (!h || h->host.abi < NFC_PROTO_ABI_VERSION) return false;
    H = h;
    s_started = false;
    s_running = false;
    s_on = false;
    s_act = NFC_EFD_RESET_CODE;
    return true;
}

// The chip is in power-down mode here with the 3.3 V supply setting made,
// and its other registers hold what their last user wrote
// (kbd_proto_abi.h): the activation threshold is read, so that the first
// write of the thresholds is made in the right order. The thresholds of DS
// Table 87 are the ST25R3916's: another IC type is refused.
static bool sp_start_proto(void) {
    uint8_t act = 0;
    if (!nfc_read(NFC_IC_IDENTITY, &s_identity) || !nfc_read(NFC_EFD_ACT, &act)) {
        H->host.log("spectrum: start: a register read failed");
        return false;
    }
    s_act = (act >> 4) & 0x07;
    if ((s_identity >> 3) != NFC_IC_TYPE_3916) {
        H->host.log("spectrum: start: IC identity 0x%02X is not an ST25R3916", (unsigned)s_identity);
        return false;
    }
    s_started = true;
    H->host.log("spectrum: started, IC identity 0x%02X, chip in power-down", (unsigned)s_identity);
    return true;
}

static void reading_done(void) {
    uint8_t level = 0;
    for (int i = 0; i < NFC_LEVELS; i++) {
        if (s_mask_cur & (1u << i)) level++;
    }
    s_mask = s_mask_cur;
    s_level = level;
    s_seq++;
    s_hist[s_hist_at] = level;
    s_hist_at = (uint8_t)((s_hist_at + 1) % SP_HIST);
    if (s_hist_n < SP_HIST) s_hist_n++;
    s_mask_cur = 0;
    s_k = 0;
}

// One step a call: the detector on, then per threshold a write and, once
// the wait has passed, the reading of efd_o. millis32 counts whole
// milliseconds, so one more than the wait has to pass for it to be over.
static void sp_loop(void) {
    if (!s_running) {
        efd_off();
        return;
    }
    const uint32_t now = H->host.millis32();
    if (s_phase == PH_ON) {
        if (!efd_set(0) || !nfc_write(NFC_OP_CONTROL, NFC_OP_FD_PEER)) {
            s_error = "the detector did not turn on";
            s_running = false;
            return;
        }
        s_on = true;
        s_t = now;
        s_phase = PH_ON_WAIT;
        return;
    }
    if (s_phase == PH_ON_WAIT) {
        if ((uint32_t)(now - s_t) <= NFC_ON_WAIT_MS) return;
        uint8_t aux = 0;
        if (!nfc_read(NFC_AUX_DISPLAY, &aux) || !(aux & NFC_AUX_EN_PEER)) {
            s_error = "the detector did not turn on";
            s_running = false;
            return;
        }
        s_phase = PH_SET;
        return;
    }
    if (s_phase == PH_SET) {
        if (!efd_set(s_k)) s_fails++;
        s_t = now;
        s_phase = PH_READ;
        return;
    }
    if ((uint32_t)(now - s_t) <= s_settle_ms) return;
    uint8_t aux = 0;
    if (!nfc_read(NFC_AUX_DISPLAY, &aux)) s_fails++;
    else if (aux & NFC_AUX_EFD_O) s_mask_cur |= (uint8_t)(1u << s_k);
    if (++s_k >= NFC_LEVELS) reading_done();
    s_phase = PH_SET;
}

// The detector off and the thresholds back at their reset value; the
// firmware writes the chip's off state right after stop() (kbd_proto_abi.h
// THE CHIP).
static void sp_stop_proto(void) {
    s_running = false;
    s_started = false;
    efd_off();
}

static void sp_lua_open(void* L) {
    H->host.lua_bind(L, "_spec_nfc_info", sp_info);
    H->host.lua_bind(L, "_spec_nfc_start", sp_start);
    H->host.lua_bind(L, "_spec_nfc_read", sp_read);
    H->host.lua_bind(L, "_spec_nfc_stop", sp_stop);
}

extern "C" const NfcProtoOps nfcproto_ops = {
    NFC_PROTO_ABI_VERSION,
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
