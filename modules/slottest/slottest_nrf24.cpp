// slottest_nrf24.cpp — the nRF24 slot's test protocol,
// slottest.nrf24proto.rv32.elf (T-Display P4 keyboard, README.md). start()
// powers the chip up as a receiver (CE low, standby-I); stop() ends the
// carrier (CE low, RF_SETUP 0x06) and the firmware's stopped hook powers the
// chip down (the slot's sleep state). Its Lua binding _slottest_nrf24(cmd, ...)
// runs one command against the nRF24 slot's host API (kbd_proto_abi.h:
// xfer, ce_set, irq_read) and returns what it measured. loop() only counts.
//
// Datasheet: Nordic nRF24L01+ Product Specification v1.0 ("PS"). Commands:
// R_REGISTER 000A AAAA, W_REGISTER 001A AAAA (in power down and standby
// only), FLUSH_TX 1110 0001, NOP 1111 1111; STATUS comes out with the
// command byte (PS 8.3.1, Table 20). The register map is PS Table 28.

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "kbd_proto_abi.h"
#include "slottest.h"

static const Nrf24HostApi* H = nullptr;
static bool     s_started = false;   // start() returned true
static uint32_t s_loops = 0;         // loop() calls since init()
static bool     s_carrier = false;   // CONFIG holds the carrier test's PRIM_RX 0 ("carrier"
                                     // until "carrier_off")

#define NRF_R_REGISTER     0x00
#define NRF_W_REGISTER     0x20
#define NRF_FLUSH_TX       0xE1
#define NRF_NOP            0xFF
// Registers.
#define NRF_CONFIG         0x00
#define NRF_EN_AA          0x01
#define NRF_RF_CH          0x05
#define NRF_RF_SETUP       0x06
#define NRF_STATUS         0x07
#define NRF_RPD            0x09      // bit 0: received power above -64 dBm (PS 6.4)
// CONFIG: bit 3 EN_CRC, 1 PWR_UP, 0 PRIM_RX; bits 6:4 0 = RX_DR, TX_DS and
// MAX_RT reflected on the IRQ pin (active low).
#define NRF_CONFIG_RX      0x0B      // PWR_UP, PRIM_RX: a receiver
#define NRF_CONFIG_TX      0x0A      // PWR_UP, PRIM_RX 0: the carrier test (PS Appendix C)
// RF_SETUP: bit 7 CONT_WAVE, 4 PLL_LOCK (test only), 5 / 3 RF_DR_LOW /
// RF_DR_HIGH (00 = 1 Mbps), 2:1 RF_PWR (00 -18, 01 -12, 10 -6, 11 0 dBm).
#define NRF_RF_SETUP_RX    0x06      // 1 Mbps, RF_PWR 11, no test bits
#define NRF_CONT_WAVE      0x80
#define NRF_PLL_LOCK       0x10
// STATUS bits 6:4 RX_DR, TX_DS, MAX_RT: written 1 to clear.
#define NRF_STATUS_FLAGS   0x70
#define NRF_CHANNELS       126       // RF_CH 0-125: 2400-2525 MHz (PS 6.3, Table 6)
// Waits (PS Table 16; 6.4; Appendix C).
//  - Tpd2stby, power down to standby: 1.5 ms for a crystal Ls under 30 mH,
//    4.5 ms at 90 mH, the table's largest; the module's crystal is not known.
//  - Appendix C step 2: 1.5 ms after PWR_UP before the carrier.
//  - RPD valid after RX starts: Tstby2a + Tdelay_AGC = 130 + 40 us.
//  - Tstby2a, standby to TX: 130 us; it also covers Tpece2csn, 4 us from a CE
//    rising edge to the next CSN low.
#define NRF_TPD2STBY_US    4500
#define NRF_CARRIER_PWR_US 1500
#define NRF_RPD_WAIT_US    170
#define NRF_TSTBY2A_US     130

// ── Transfers (one xfer = one SPI transaction under the SPI lock) ───────────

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

static bool nrf_status(uint8_t* status) {
    const uint8_t nop = NRF_NOP;
    return H->xfer(&nop, status, 1);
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

// RF_SETUP and CONFIG read back; pushed as two integers. Returns 2, or the
// failure's 2.
static int nrf_push_setup(lua_State* L) {
    uint8_t setup = 0, config = 0;
    if (!nrf_read(NRF_RF_SETUP, &setup) || !nrf_read(NRF_CONFIG, &config))
        return st_fail(L, "register read failed");
    lua_pushinteger(L, (lua_Integer)setup);
    lua_pushinteger(L, (lua_Integer)config);
    return 2;
}

// ── The binding ─────────────────────────────────────────────────────────────
// _slottest_nrf24(cmd, ...):
//  "info", "error"                slottest.h
//  "rpd", channel              -> RPD (0 or 1) on channel 0-125
//  "sweep"                     -> { RPD, ... } for channels 0-125 (index 1
//                                 = channel 0)
//  "carrier", channel [, pwr]  -> RF_SETUP, CONFIG read back after the
//                                 constant carrier was turned on at 2400 +
//                                 channel MHz; pwr = RF_PWR 0-3, default 3
//                                 (0 dBm)
//  "carrier_off"               -> RF_SETUP, CONFIG read back after the
//                                 carrier was turned off (the receiver
//                                 settings of start() again)
//  "irq"                       -> irq_read() (0, 1, or -1), STATUS
// "rpd" and "sweep" raise a Lua error while the carrier is on (with PRIM_RX
// 0, CE high would transmit).
static int st_lua(void* Lv) {
    lua_State* L = (lua_State*)Lv;
    const char* cmd = luaL_checklstring(L, 1, nullptr);
    const int common = st_common_cmd(L, cmd, "nrf24", NRF24_PROTO_ABI_VERSION, s_started, s_loops);
    if (common >= 0) return common;

    if (strcmp(cmd, "rpd") == 0) {
        const uint8_t ch = (uint8_t)st_int_arg(L, 2, true, 0, 0, NRF_CHANNELS - 1, "rpd: channel");
        if (s_carrier) return luaL_error(L, "rpd: the carrier is on (carrier_off first)");
        uint8_t rpd = 0;
        if (!nrf_rpd(ch, &rpd)) return st_fail(L, "transfer failed");
        lua_pushinteger(L, (lua_Integer)rpd);
        return 1;
    }
    if (strcmp(cmd, "sweep") == 0) {
        if (s_carrier) return luaL_error(L, "sweep: the carrier is on (carrier_off first)");
        uint8_t hits[NRF_CHANNELS];
        for (int ch = 0; ch < NRF_CHANNELS; ch++) {
            if (!nrf_rpd((uint8_t)ch, &hits[ch])) return st_fail(L, "transfer failed");
        }
        lua_createtable(L, NRF_CHANNELS, 0);
        for (int ch = 0; ch < NRF_CHANNELS; ch++) {
            lua_pushinteger(L, (lua_Integer)hits[ch]);
            lua_rawseti(L, -2, ch + 1);
        }
        return 1;
    }
    if (strcmp(cmd, "carrier") == 0) {
        const uint8_t ch = (uint8_t)st_int_arg(L, 2, true, 0, 0, NRF_CHANNELS - 1, "carrier: channel");
        const uint8_t pwr = (uint8_t)st_int_arg(L, 3, false, 3, 0, 3, "carrier: pwr");
        // PS Appendix C: PWR_UP 1 and PRIM_RX 0; 1.5 ms; RF_SETUP CONT_WAVE,
        // PLL_LOCK and RF_PWR; RF_CH; CE high for as long as the carrier is
        // wanted. W_REGISTER needs standby: CE low first. FLUSH_TX ends a TX
        // payload reuse (PS Table 20), which Appendix C forbids together
        // with CONT_WAVE (CE low would then not stop the transmission).
        H->ce_set(false);
        const uint8_t flush = NRF_FLUSH_TX;
        if (!nrf_write(NRF_CONFIG, NRF_CONFIG_TX)) return st_fail(L, "CONFIG write failed");
        s_carrier = true;
        st_wait_us(&H->host, NRF_CARRIER_PWR_US);
        if (!H->xfer(&flush, nullptr, 1)) return st_fail(L, "FLUSH_TX failed");
        if (!nrf_write(NRF_RF_SETUP, (uint8_t)(NRF_CONT_WAVE | NRF_PLL_LOCK | (pwr << 1))))
            return st_fail(L, "RF_SETUP write failed");
        if (!nrf_write(NRF_RF_CH, ch)) return st_fail(L, "RF_CH write failed");
        H->ce_set(true);
        H->host.delay_us(NRF_TSTBY2A_US);
        return nrf_push_setup(L);
    }
    if (strcmp(cmd, "carrier_off") == 0) {
        // CE low ends the carrier (Appendix C keeps it on while CE is high);
        // then the receiver settings in standby-I.
        H->ce_set(false);
        if (!nrf_write(NRF_RF_SETUP, NRF_RF_SETUP_RX) || !nrf_write(NRF_CONFIG, NRF_CONFIG_RX))
            return st_fail(L, "register write failed");
        s_carrier = false;
        return nrf_push_setup(L);
    }
    if (strcmp(cmd, "irq") == 0) {
        const int level = H->irq_read();
        uint8_t status = 0;
        if (!nrf_status(&status)) return st_fail(L, "transfer failed");
        lua_pushinteger(L, (lua_Integer)level);
        lua_pushinteger(L, (lua_Integer)status);
        return 2;
    }
    return st_unknown_cmd(L, cmd, "nrf24");
}

// ── The protocol ────────────────────────────────────────────────────────────

static bool st_init(const void* host, const char* dir) {
    (void)dir;
    const Nrf24HostApi* h = (const Nrf24HostApi*)host;
    if (!h || h->host.abi < NRF24_PROTO_ABI_VERSION) return false;
    H = h;
    s_started = false;
    s_loops = 0;
    s_carrier = false;
    H->host.log("slottest: init");
    return true;
}

// The chip is powered down or in standby here (kbd_proto_abi.h), and keeps
// whatever registers the last user wrote, also across a restart of the P4:
// every register the commands rely on is written. CE low first (W_REGISTER
// in power down and standby only); EN_AA 0 (no acknowledge transmissions,
// PS 7.4.1); RF_SETUP 1 Mbps, no test bits; the interrupt flags cleared;
// CONFIG power up as a receiver; then Tpd2stby. CE stays low: standby-I.
static bool st_start(void) {
    H->ce_set(false);
    if (!nrf_write(NRF_EN_AA, 0x00) || !nrf_write(NRF_RF_SETUP, NRF_RF_SETUP_RX) ||
        !nrf_write(NRF_STATUS, NRF_STATUS_FLAGS) || !nrf_write(NRF_CONFIG, NRF_CONFIG_RX)) {
        H->host.log("slottest: start: register write failed");
        return false;
    }
    st_wait_us(&H->host, NRF_TPD2STBY_US);
    s_carrier = false;
    s_started = true;
    H->host.log("slottest: started, receiver in standby-I");
    return true;
}

static void st_loop(void) {
    s_loops++;
}

// CE low (the carrier off; standby-I, where W_REGISTER is taken, PS Table
// 20), then RF_SETUP 0x06, so the chip keeps no test bit. The firmware powers
// the chip down right after stop() (kbd_proto_abi.h THE CHIP); start()
// writes CONFIG again and waits Tpd2stby.
static void st_stop(void) {
    s_started = false;
    H->ce_set(false);
    s_carrier = false;
    if (!nrf_write(NRF_RF_SETUP, NRF_RF_SETUP_RX)) H->host.log("slottest: stop: register write failed");
}

static void st_lua_open(void* L) {
    H->host.lua_bind(L, "_slottest_nrf24", st_lua);
}

extern "C" const Nrf24ProtoOps nrf24proto_ops = {
    NRF24_PROTO_ABI_VERSION,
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
