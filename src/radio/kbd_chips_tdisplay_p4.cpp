// kbd_chips_tdisplay_p4.cpp — the T-Display P4 keyboard's radio chips
// (contract: kbd_chips_tdisplay_p4.h).
//
// Bus: the three chips share the LoRa chip's SPI object (SPI, SCLK 2 / MOSI
// 3 / MISO 4). Every transaction on it begins with beginTransaction() and
// that device's own SPISettings: RadioLib's ArduinoHal sets 2 MHz mode 0
// for each LoRa transaction (RADIOLIB_DEFAULT_SPI_SETTINGS), and each
// transaction here sets its chip's clock and mode, so no transaction runs
// in the mode of the one before it. All transactions are made under
// SPI_LOCK. The four chip selects idle high; a keyboard chip select goes low
// only under SPI_LOCK, inside that chip's transaction or the CC1101's reset
// pulse, the CC1101's (GPIO 36, a P4 boot strap) included.
//
// Lines: driven with ESP-IDF gpio_config / gpio_set_level. GPIO 54 is
// registered to Arduino's esp-hosted layer once WiFi or Bluetooth starts
// (sdkconfig: the C6 reset pin), and Arduino's pinMode / digitalWrite do not
// drive a pin registered to another bus.
//
// Datasheets: CC1101 TI SWRS061 and its errata SWRZ020; nRF24L01+ Nordic
// product specification v1.0; ST25R3916 ST DS12484 (ST25R3916B: DS13541).

#include "kbd_chips_tdisplay_p4.h"

#if defined(BOARD_TDISPLAY_P4)

#include <Arduino.h>
#include <SPI.h>
#include "driver/gpio.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"

#include "../boards/board_pins.h"   // PIN_SPI_MISO
#include "../input/input_dev.h"     // input_dev_has_keyboard, input_dev_kbd_rf_switch
#include "../meshpunk_sync.h"       // SPI_LOCK, SPI_UNLOCK, SLog

// ── Lines (LilyGo v1 keyboard_expansion_config.h, keyboard schematic V1.1) ──
#define KBDRF_CS_CC1101    36
#define KBDRF_CS_NRF24     54
#define KBDRF_CS_NFC       27
#define KBDRF_NRF24_CE     53
#define KBDRF_CC1101_GDO0  25
#define KBDRF_CC1101_GDO2  33
#define KBDRF_NRF24_IRQ    32
#define KBDRF_NFC_IRQ      26

// ── CC1101 (SWRS061) ────────────────────────────────────────────────────────
// Header byte (section 10): bit 7 R/W (1 = read), bit 6 burst, bits 5:0 the
// address.
#define CC1101_READ          0x80
#define CC1101_BURST         0x40
// IOCFG2 0x00 and IOCFG0 0x02: the GDO2 and GDO0 output pin configuration;
// reset values 0x29 (CHP_RDYn) and 0x3F (CLK_XOSC/192, a clock on the pin)
// (section 29.1). IOCFG1, GDO1 on the SO pin, is never written: its reset
// value 0x2E keeps SO 3-state while CSn is high, and SO is the MISO line the
// other chips share (section 26).
#define CC1101_IOCFG2        0x00
#define CC1101_IOCFG0        0x02
// GDOx_CFG 47 (0x2F): HW to 0, the pin driven low (Table 41). The SLEEP
// current figure, 0.2 uA typical, is given with all three GDO pins at 0x2F
// (Table 4); GDO1 stays 3-state here, so that figure is not this board's.
#define CC1101_GDO_HW_TO_0   0x2F
// MCSM0 0x18 (p.82): bits 5:4 FS_AUTOCAL, 3:2 PO_TIMEOUT, 1 PIN_CTRL_EN, 0
// XOSC_FORCE_ON. 0x08: no automatic calibration, PO_TIMEOUT 2 (CHIP_RDYn
// about 149-155 us after the crystal is stable; TI recommends 2 or 3 when
// the crystal is off in SLEEP), pin control off, crystal off in SLEEP.
#define CC1101_MCSM0         0x18
#define CC1101_MCSM0_OFF     0x08
// Status registers PARTNUM 0x30 (reset 0x00) and VERSION 0x31 (reset 0x14),
// read one at a time with the burst bit set (section 10.2: with it clear,
// 0x30-0x3D are command strobes).
#define CC1101_PARTNUM       0x30
#define CC1101_VERSION       0x31
// MARCSTATE 0x35: bits 4:0 the main radio control state, 0x01 = IDLE
// (section 29.3).
#define CC1101_MARCSTATE     0x35
#define CC1101_MARC_MASK     0x1F
#define CC1101_MARC_IDLE     0x01
// Command strobes (Table 42): SRES 0x30 resets the chip; SIDLE 0x36 leaves
// RX or TX for IDLE; SPWD 0x39 enters SLEEP when CSn goes high, taken in
// IDLE only (section 19.2).
#define CC1101_SRES          0x30
#define CC1101_SIDLE         0x36
#define CC1101_SPWD          0x39
// IDLE is read from MARCSTATE: the errata calls polling MARCSTATE for IDLE
// safe (SWRZ020 p.6), while the status byte's STATE field also reads 000 in
// some transitional states (Table 23) and can read corrupt (SWRZ020 p.5).
// SIDLE does not calibrate (section 19.4): RX to IDLE takes about 0.1 us;
// TX to IDLE with PA ramping takes 0.25/fbaud + PA_POWER/(8 x fbaud), about
// 1.9 ms at 0.6 kBaud with PA_POWER 7 (Table 34, section 19.6.1). Bound:
// 5 ms.
#define CC1101_IDLE_US       5000
// SCLK 4 MHz: Table 22 allows 9 MHz for single access and 6.5 MHz for burst
// access without inserted delays.
#define CC1101_SPI_HZ        4000000
// After CSn goes low the header byte waits for SO low (CHIP_RDYn, sections 10
// and 10.1): at once unless the chip was in SLEEP or XOFF, where the crystal
// starts first (start-up 150 us typical, crystal dependent, Table 13) and
// MCSM0.PO_TIMEOUT adds its count after it (about 37 us at the reset value
// 01, about 150 us at the 10 the sleep step writes; p.82). Bound: 1 ms.
#define CC1101_SO_LOW_US     1000
// Manual reset (section 19.1.2): CSn low, then high, for at least 40 us from
// pulling it low (10 us + 45 us here), then CSn low, SO low, the SRES strobe.
#define CC1101_RST_LOW_US    10
#define CC1101_RST_HIGH_US   45

// ── nRF24L01+ (product specification v1.0) ──────────────────────────────────
// Commands (section 8.3.1, Table 20): R_REGISTER 000A AAAA, W_REGISTER
// 001A AAAA (executable in power down and standby modes only), NOP 0xFF. The
// STATUS register is shifted out with the command byte.
#define NRF24_R_REGISTER     0x00
#define NRF24_W_REGISTER     0x20
#define NRF24_NOP            0xFF
// CONFIG 0x00: reset value 0x08 (EN_CRC 1, PWR_UP 0 = power down). SETUP_AW
// 0x03: AW in bits 1:0, 01 = 3 bytes, 10 = 4, 11 = 5 (the reset value), 00
// illegal; bits 7:2 only 0.
#define NRF24_CONFIG         0x00
#define NRF24_SETUP_AW       0x03
#define NRF24_CONFIG_PWR_DOWN 0x08
// The longest time in TX mode (section 6.1.5).
#define NRF24_TX_MAX_US      4000
// SCK 8 MHz: Table 22 allows 10 MHz at a 5 pF load, Table 23 8 MHz at 10 pF.
#define NRF24_SPI_HZ         8000000

// ── ST25R3916 (DS12484) ──────────────────────────────────────────────────────
// SPI (section 4.3.3): clock polarity 0, clock phase 1 (SPI mode 1), MSB
// first. First byte (Table 11): 00 + address = register write, 01 + address
// = register read.
#define NFC_READ             0x40
// IC identity 0x3F (Table 117): bits 7:3 the IC type (00101 = ST25R3916/7),
// bits 2:0 the revision code. The probe also takes type 6, the ST25R3916B.
#define NFC_IC_IDENTITY      0x3F
#define NFC_TYPE_ST25R3916   5
#define NFC_TYPE_ST25R3916B  6
// After power-on and after Set default the ST25R3916 takes the frame Test
// access (FCh), then the register write 04h = 10h, so that its overheat
// protection does not trigger below the junction temperature (section 4.1).
// The ST25R3916B's power-on sequence has no such frame (DS13541 4.1).
#define NFC_CMD_TEST_ACCESS  0xFC
#define NFC_TEST_REG_04      0x04
#define NFC_TEST_REG_04_VAL  0x10
// The off state, written in one frame from address 0x00 on (a write frame's
// further data bytes go to the following addresses, Table 11): IO
// configuration 1 = 0x07, out_cl 11 and lf_clk_off 1, no clock on MCU_CLK
// (Table 19); IO configuration 2 = 0x80, sup3V 1, the 3.3 V supply (Table
// 20); operation control 0x02 = 0x00, power-down mode (Table 21, section
// 4.2). The power-down current, 0.8 uA typical, is given with 0x00 = 0x07
// and 0x01 = 0x80 (Table 121 note 3).
#define NFC_IO_CONF1         0x00
#define NFC_IO_CONF1_OFF     0x07
#define NFC_IO_CONF2_OFF     0x80
#define NFC_OP_CONTROL_OFF   0x00
// SCLK 4 MHz: Table 124 covers SCLK up to 5 MHz, Table 125 up to 10 MHz.
#define NFC_SPI_HZ           4000000

// ── State ───────────────────────────────────────────────────────────────────
static bool s_lines  = false;   // the probe took over the lines (keyboard docked)
static bool s_cc1101 = false;   // the probe's answers
static bool s_nrf24  = false;
static bool s_nfc    = false;
static uint8_t s_nfc_type = 0;  // the IC type field the probe read (5 or 6)

bool kbd_cc1101_present(void) { return s_cc1101; }
bool kbd_nrf24_present(void)  { return s_nrf24; }
bool kbd_nfc_present(void)    { return s_nfc; }

// ── Lines ───────────────────────────────────────────────────────────────────

// The output latch is set before the pin becomes an output, so the pin
// starts driving at that level.
static void line_out(int pin, int level) {
    gpio_set_level((gpio_num_t)pin, level);
    gpio_config_t io = {};
    io.pin_bit_mask = 1ULL << pin;
    io.mode = GPIO_MODE_OUTPUT;
    io.pull_up_en = GPIO_PULLUP_DISABLE;
    io.pull_down_en = GPIO_PULLDOWN_DISABLE;
    io.intr_type = GPIO_INTR_DISABLE;
    gpio_config(&io);
}

static void line_in(int pin) {
    gpio_config_t io = {};
    io.pin_bit_mask = 1ULL << pin;
    io.mode = GPIO_MODE_INPUT;
    io.pull_up_en = GPIO_PULLUP_DISABLE;
    io.pull_down_en = GPIO_PULLDOWN_DISABLE;
    io.intr_type = GPIO_INTR_DISABLE;
    gpio_config(&io);
}

static void lines_take(void) {
    line_out(KBDRF_CS_CC1101, 1);
    line_out(KBDRF_CS_NRF24, 1);
    line_out(KBDRF_CS_NFC, 1);
    line_out(KBDRF_NRF24_CE, 0);
    line_in(KBDRF_CC1101_GDO0);
    line_in(KBDRF_CC1101_GDO2);
    line_in(KBDRF_NRF24_IRQ);
    line_in(KBDRF_NFC_IRQ);
    // The light sleep of standby gives every pad its sleep configuration
    // (disabled, floating: CONFIG_ESP_SLEEP_GPIO_RESET_WORKAROUND) except the
    // pads exempted with gpio_sleep_sel_dis: these four keep their levels,
    // so no chip select drops low and wakes its chip while the device sleeps.
    gpio_sleep_sel_dis((gpio_num_t)KBDRF_CS_CC1101);
    gpio_sleep_sel_dis((gpio_num_t)KBDRF_CS_NRF24);
    gpio_sleep_sel_dis((gpio_num_t)KBDRF_CS_NFC);
    gpio_sleep_sel_dis((gpio_num_t)KBDRF_NRF24_CE);
    s_lines = true;
}

// ── Transfers ───────────────────────────────────────────────────────────────

// SO (MISO) low within CC1101_SO_LOW_US of the call.
static bool cc1101_so_low(void) {
    const int64_t t0 = esp_timer_get_time();
    while (gpio_get_level((gpio_num_t)PIN_SPI_MISO) != 0) {
        if (esp_timer_get_time() - t0 >= CC1101_SO_LOW_US) return false;
    }
    return true;
}

// One transaction: the chip's settings, its chip select low, (CC1101) SO
// low, len bytes, its chip select high.
static bool chip_xfer(int cs, uint32_t hz, uint8_t mode, bool so_wait,
                      const uint8_t* tx, uint8_t* rx, size_t len) {
    if (!s_lines || !tx || len == 0) return false;
    SPI_LOCK();
    SPI.beginTransaction(SPISettings(hz, MSBFIRST, mode));
    gpio_set_level((gpio_num_t)cs, 0);
    const bool ready = !so_wait || cc1101_so_low();
    if (ready) {
        for (size_t i = 0; i < len; i++) {
            const uint8_t b = SPI.transfer(tx[i]);
            if (rx) rx[i] = b;
        }
    }
    gpio_set_level((gpio_num_t)cs, 1);
    SPI.endTransaction();
    SPI_UNLOCK();
    return ready;
}

bool kbd_cc1101_xfer(const uint8_t* tx, uint8_t* rx, size_t len) {
    return chip_xfer(KBDRF_CS_CC1101, CC1101_SPI_HZ, SPI_MODE0, true, tx, rx, len);
}

bool kbd_nrf24_xfer(const uint8_t* tx, uint8_t* rx, size_t len) {
    return chip_xfer(KBDRF_CS_NRF24, NRF24_SPI_HZ, SPI_MODE0, false, tx, rx, len);
}

bool kbd_nfc_xfer(const uint8_t* tx, uint8_t* rx, size_t len) {
    return chip_xfer(KBDRF_CS_NFC, NFC_SPI_HZ, SPI_MODE1, false, tx, rx, len);
}

// ── GDO, CE and IRQ lines ───────────────────────────────────────────────────
// Single register accesses (gpio_get_level reads the input register,
// gpio_set_level writes the set or the clear register), so no lock is taken.

int kbd_cc1101_gdo_read(int n) {
    if (!s_lines) return -1;
    if (n == 0) return gpio_get_level((gpio_num_t)KBDRF_CC1101_GDO0);
    if (n == 2) return gpio_get_level((gpio_num_t)KBDRF_CC1101_GDO2);
    return -1;
}

// A rise of CE is followed by 4 us before the return: the next chip select
// fall comes at least Tpece2csn after it (4 us, product specification
// Table 16).
void kbd_nrf24_ce_set(bool on) {
    if (!s_lines) {
        SLog.println("[KBDRF] nrf24: CE not driven (the probe did not take over the lines)");
        return;
    }
    gpio_set_level((gpio_num_t)KBDRF_NRF24_CE, on ? 1 : 0);
    if (on) esp_rom_delay_us(4);
}

int kbd_nrf24_irq_read(void) {
    if (!s_lines) return -1;
    return gpio_get_level((gpio_num_t)KBDRF_NRF24_IRQ);
}

int kbd_nfc_irq_read(void) {
    if (!s_lines) return -1;
    return gpio_get_level((gpio_num_t)KBDRF_NFC_IRQ);
}

// ── CC1101 ──────────────────────────────────────────────────────────────────

static bool cc1101_strobe(uint8_t cmd) {
    return kbd_cc1101_xfer(&cmd, nullptr, 1);
}

static bool cc1101_write(uint8_t addr, uint8_t val) {
    const uint8_t tx[2] = { addr, val };
    return kbd_cc1101_xfer(tx, nullptr, 2);
}

static bool cc1101_read_status(uint8_t addr, uint8_t* val) {
    const uint8_t tx[2] = { (uint8_t)(CC1101_READ | CC1101_BURST | addr), 0x00 };
    uint8_t rx[2] = { 0, 0 };
    if (!kbd_cc1101_xfer(tx, rx, 2)) return false;
    *val = rx[1];
    return true;
}

// The manual reset (section 19.1.2) under one hold of the SPI lock: the CSn
// pulse, then the SRES strobe (its transaction waits for SO low). The next
// transaction's SO wait is the "SO low again" that ends the reset, leaving
// the chip in IDLE. SCLK and SI stay at the bus idle levels, not the SCLK 1 /
// SI 0 of the section's first step: pin control mode (section 11.3) is off
// because MCSM0.PIN_CTRL_EN is 0 after a completed power-on reset or SRES,
// the sleep step writes it 0, and the slot contract forbids a protocol to
// set it (kbd_proto_abi.h).
static bool cc1101_reset(void) {
    SPI_LOCK();
    gpio_set_level((gpio_num_t)KBDRF_CS_CC1101, 0);
    esp_rom_delay_us(CC1101_RST_LOW_US);
    gpio_set_level((gpio_num_t)KBDRF_CS_CC1101, 1);
    esp_rom_delay_us(CC1101_RST_HIGH_US);
    const bool ok = cc1101_strobe(CC1101_SRES);
    SPI_UNLOCK();
    return ok;
}

// In IDLE: GDO2 and GDO0 driven low, MCSM0 = 0x08, then SPWD.
static bool cc1101_sleep_step(void) {
    return cc1101_write(CC1101_IOCFG2, CC1101_GDO_HW_TO_0) &&
           cc1101_write(CC1101_IOCFG0, CC1101_GDO_HW_TO_0) &&
           cc1101_write(CC1101_MCSM0, CC1101_MCSM0_OFF) &&
           cc1101_strobe(CC1101_SPWD);
}

// SIDLE, then MARCSTATE until it reads IDLE, bounded by CC1101_IDLE_US.
static bool cc1101_to_idle(void) {
    if (!cc1101_strobe(CC1101_SIDLE)) return false;
    const uint32_t t0 = micros();
    for (;;) {
        uint8_t marc = 0xFF;
        if (!cc1101_read_status(CC1101_MARCSTATE, &marc)) return false;
        if ((marc & CC1101_MARC_MASK) == CC1101_MARC_IDLE) return true;
        if ((uint32_t)(micros() - t0) >= CC1101_IDLE_US) return false;
        esp_rom_delay_us(50);
    }
}

void kbd_cc1101_sleep(void) {
    if (!s_cc1101) return;
    if (!cc1101_to_idle()) {
        SLog.println("[KBDRF] cc1101: sleep step failed (IDLE not reached)");
        return;
    }
    if (!cc1101_sleep_step()) SLog.println("[KBDRF] cc1101: sleep step failed (SO did not go low)");
}

// Answered: VERSION neither 0x00 nor 0xFF.
static void cc1101_probe(void) {
    uint8_t partnum = 0, version = 0;
    if (!cc1101_reset() || !cc1101_read_status(CC1101_PARTNUM, &partnum) ||
        !cc1101_read_status(CC1101_VERSION, &version)) {
        SLog.println("[KBDRF] cc1101: no answer (SO did not go low)");
        return;
    }
    if (version == 0x00 || version == 0xFF) {
        SLog.printf("[KBDRF] cc1101: no answer (VERSION 0x%02X)\n", version);
        return;
    }
    s_cc1101 = true;
    if (cc1101_sleep_step()) {
        SLog.printf("[KBDRF] cc1101: PARTNUM 0x%02X, VERSION 0x%02X, asleep\n", partnum, version);
    } else {
        SLog.printf("[KBDRF] cc1101: PARTNUM 0x%02X, VERSION 0x%02X, sleep step failed (SO did not go low)\n",
                    partnum, version);
    }
}

// ── nRF24L01+ ───────────────────────────────────────────────────────────────
// Its transactions cannot fail once the lines are taken over (chip_xfer()).

static void nrf24_write(uint8_t reg, uint8_t val) {
    const uint8_t tx[2] = { (uint8_t)(NRF24_W_REGISTER | reg), val };
    kbd_nrf24_xfer(tx, nullptr, 2);
}

static uint8_t nrf24_read(uint8_t reg) {
    const uint8_t tx[2] = { (uint8_t)(NRF24_R_REGISTER | reg), NRF24_NOP };
    uint8_t rx[2] = { 0, 0 };
    kbd_nrf24_xfer(tx, rx, 2);
    return rx[1];
}

// CE low first, then CONFIG = 0x08. CONFIG is written in standby or power
// down only (Table 20); with CE low a chip in TX finishes the packet on the
// air before it returns to standby-I, and TX mode lasts at most 4 ms
// (section 6.1.5): the write waits that out.
static void nrf24_sleep_step(void) {
    gpio_set_level((gpio_num_t)KBDRF_NRF24_CE, 0);
    esp_rom_delay_us(NRF24_TX_MAX_US);
    nrf24_write(NRF24_CONFIG, NRF24_CONFIG_PWR_DOWN);
}

void kbd_nrf24_sleep(void) {
    if (!s_nrf24) return;
    nrf24_sleep_step();
}

// Answered: SETUP_AW reads back 1, 2 and 3 after each is written. The last
// write, 3, is the register's reset value.
static void nrf24_probe(void) {
    uint8_t back[3];
    bool answered = true;
    for (uint8_t aw = 1; aw <= 3; aw++) {
        nrf24_write(NRF24_SETUP_AW, aw);
        back[aw - 1] = nrf24_read(NRF24_SETUP_AW);
        if (back[aw - 1] != aw) answered = false;
    }
    if (!answered) {
        SLog.printf("[KBDRF] nrf24: no answer (SETUP_AW read back 0x%02X 0x%02X 0x%02X for 1 2 3)\n",
                    back[0], back[1], back[2]);
        return;
    }
    s_nrf24 = true;
    nrf24_sleep_step();
    SLog.println("[KBDRF] nrf24: SETUP_AW read back 1 2 3, asleep");
}

// ── ST25R3916 ───────────────────────────────────────────────────────────────
// Its transactions cannot fail once the lines are taken over (chip_xfer()).

// The ST25R3916's power-on frame (type 5 only), then the off state.
static void nfc_sleep_step(void) {
    if (s_nfc_type == NFC_TYPE_ST25R3916) {
        const uint8_t test[3] = { NFC_CMD_TEST_ACCESS, NFC_TEST_REG_04, NFC_TEST_REG_04_VAL };
        kbd_nfc_xfer(test, nullptr, 3);
    }
    const uint8_t tx[4] = { NFC_IO_CONF1, NFC_IO_CONF1_OFF, NFC_IO_CONF2_OFF, NFC_OP_CONTROL_OFF };
    kbd_nfc_xfer(tx, nullptr, 4);
}

void kbd_nfc_sleep(void) {
    if (!s_nfc) return;
    nfc_sleep_step();
}

// Answered: the IC type field is 5 or 6.
static void nfc_probe(void) {
    const uint8_t tx[2] = { (uint8_t)(NFC_READ | NFC_IC_IDENTITY), 0x00 };
    uint8_t rx[2] = { 0, 0 };
    kbd_nfc_xfer(tx, rx, 2);
    const uint8_t id = rx[1];
    const uint8_t type = (uint8_t)(id >> 3);
    if (type != NFC_TYPE_ST25R3916 && type != NFC_TYPE_ST25R3916B) {
        SLog.printf("[KBDRF] nfc: no answer (IC_IDENTITY 0x%02X)\n", id);
        return;
    }
    s_nfc = true;
    s_nfc_type = type;
    nfc_sleep_step();
    SLog.printf("[KBDRF] nfc: IC_IDENTITY 0x%02X (type %u, revision code %u), asleep\n",
                id, (unsigned)type, (unsigned)(id & 0x07));
}

// ── Probe ───────────────────────────────────────────────────────────────────

void kbd_chips_probe(void) {
    if (!input_dev_has_keyboard()) {
        SLog.println("[KBDRF] no keyboard docked");
        return;
    }
    // SPI.end() (RadioLib's Module::term() when neither LoRa chip answered)
    // leaves the bus without a peripheral: nothing would be clocked.
    if (!SPI.bus()) {
        SLog.println("[KBDRF] the radio SPI bus is not up: chips not probed");
        return;
    }
    lines_take();
    s_cc1101 = s_nrf24 = s_nfc = false;
    cc1101_probe();
    nrf24_probe();
    nfc_probe();
}

void kbd_chips_lost(void) {
    s_cc1101 = s_nrf24 = s_nfc = false;
}

// ── CC1101 filter switch ────────────────────────────────────────────────────

bool kbd_cc1101_band(KbdCc1101Band band) {
    switch (band) {
    case KBD_CC1101_BAND_315:     return input_dev_kbd_rf_switch(true, false, true);
    case KBD_CC1101_BAND_434:     return input_dev_kbd_rf_switch(true, true, true);
    case KBD_CC1101_BAND_868_915: return input_dev_kbd_rf_switch(true, true, false);
    case KBD_CC1101_BAND_OFF:     break;
    }
    return input_dev_kbd_rf_switch(false, false, false);
}

#endif // BOARD_TDISPLAY_P4
