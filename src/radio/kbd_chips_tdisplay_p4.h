#pragma once

#if defined(BOARD_TDISPLAY_P4)

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// ── The keyboard's radio chips (T-Display P4) ───────────────────────────────
// The keyboard dock's T-MixRF module carries three radio chips on the bus
// the LoRa chip uses (SCLK GPIO 2, MOSI GPIO 3, MISO GPIO 4): a CC1101
// (chip select GPIO 36, GDO0 GPIO 25, GDO2 GPIO 33), an nRF24L01 (chip
// select GPIO 54, CE GPIO 53, IRQ GPIO 32) and an ST25R3916 NFC reader (chip
// select GPIO 27, IRQ GPIO 26). The module is powered by the keyboard's
// expander (IO0, input_tdisplay_p4.cpp kbd_init), and input_dev_preinit
// drives the three chip selects high at the start of setup(), before the
// LoRa chip's first transfer. This seam (kbd_chips_tdisplay_p4.cpp) is the
// only code that talks to the three chips. The protocol slots of the three
// chips are kbd_slots_tdisplay_p4.h's.

// Boot probe. Call once in setup(), after input_dev_init() (the keyboard
// probe) and radio_hal_begin() (the LoRa chip on the bus). Without a docked
// keyboard, or with the SPI bus ended (neither LoRa chip answered): one
// console line and no bus traffic. Otherwise the chip selects and CE are
// taken over (ESP-IDF gpio_*, outputs: chip selects high, CE low), the IRQ
// and GDO lines become inputs, and each chip's identity is read; a chip
// that answers is put to sleep (its _sleep() step below). One "[KBDRF]"
// console line per chip, whether it answered or not. It runs again each
// time a keyboard has been set up after boot (kbd_slots_dock_sync,
// kbd_slots_tdisplay_p4.h): its chips start from power-on then.
void kbd_chips_probe(void);

// The keyboard left: the three chips are not present until the next probe.
void kbd_chips_lost(void);

// The probe's answers; false before the probe ran and without a keyboard.
bool kbd_cc1101_present(void);
bool kbd_nrf24_present(void);
bool kbd_nfc_present(void);

// One SPI transaction with one chip: len bytes of tx clocked out, the bytes
// clocked in stored in rx (rx may be NULL). Each runs under SPI_LOCK on the
// LoRa chip's SPI object with its chip's settings: CC1101 4 MHz mode 0 (the
// transaction waits, at most 1 ms, for SO to go low after its chip select
// goes low, and clocks nothing when it does not), nRF24L01 8 MHz mode 0,
// ST25R3916 4 MHz mode 1. false: the probe did not take over the lines (no
// keyboard, the bus ended, or the probe has not run), tx is NULL or len is
// 0, or (CC1101) SO stayed high; nothing was clocked then.
bool kbd_cc1101_xfer(const uint8_t* tx, uint8_t* rx, size_t len);
bool kbd_nrf24_xfer(const uint8_t* tx, uint8_t* rx, size_t len);
bool kbd_nfc_xfer(const uint8_t* tx, uint8_t* rx, size_t len);

// The chips' other lines, read and driven with ESP-IDF gpio_get_level /
// gpio_set_level (one register access each; no lock is taken). The probe
// made GDO0, GDO2 and the two IRQ lines inputs without pulls and CE an
// output; before it did (no keyboard, the bus ended, or the probe has not
// run) a read returns -1, and a CE write drives nothing and gets one
// console line.
//  - kbd_cc1101_gdo_read: GDO0 (n = 0, GPIO 25) or GDO2 (n = 2, GPIO 33),
//    0 or 1; -1 for another n.
//  - kbd_nrf24_ce_set: CE (GPIO 53) high (on) or low; after a rise it
//    returns 4 us later (Tpece2csn, nRF24L01+ product specification
//    Table 16).
//  - kbd_nrf24_irq_read: the nRF24L01's IRQ (GPIO 32), 0 or 1; active low.
//  - kbd_nfc_irq_read: the ST25R3916's IRQ (GPIO 26), 0 or 1; active high.
int  kbd_cc1101_gdo_read(int n);
void kbd_nrf24_ce_set(bool on);
int  kbd_nrf24_irq_read(void);
int  kbd_nfc_irq_read(void);

// The slot's off state, which the slot rows run when a slot is left with
// "none" and right after every stop() of its protocol
// (kbd_slots_tdisplay_p4.cpp). Nothing is done for a chip that did not
// answer the probe.
//  - CC1101: SIDLE, then MARCSTATE until it reads IDLE (at most 5 ms; SPWD
//    is taken in IDLE only, SWRS061 19.2), then the probe's sleep step:
//    IOCFG2 = IOCFG0 = 0x2F (GDO2 and GDO0 driven low), MCSM0 = 0x08
//    (PO_TIMEOUT 2, pin control off) and the SPWD strobe. IDLE not reached
//    or a transfer whose SO did not go low gets one console line.
//  - nRF24L01: CE low, then CONFIG = 0x08 (PWR_UP 0: power down).
//  - ST25R3916: (IC type 5) the power-on frame FCh 04h 10h, then IO
//    configuration 1 = 0x07 (no clock on MCU_CLK), IO configuration 2 =
//    0x80 (sup3V: the 3.3 V supply) and operation control = 0x00
//    (power-down mode) (DS12484 4.1, Tables 19-21).
void kbd_cc1101_sleep(void);
void kbd_nrf24_sleep(void);
void kbd_nfc_sleep(void);

// The CC1101's filter switch on the keyboard expander's IO1 / IO2, changed
// through the input driver (input_dev_kbd_rf_switch). OFF makes both lines
// inputs (the state kbd_init leaves them in): the XL9555's input pull-ups
// then hold both high, the 434 MHz combination (XL9555 datasheet Table 2
// note 1, section 9.4). The others drive them: 315 MHz IO1 0 / IO2 1,
// 434 MHz 1 / 1, 868 / 915 MHz 1 / 0. false: no keyboard, or an expander
// write failed.
enum KbdCc1101Band {
    KBD_CC1101_BAND_OFF,
    KBD_CC1101_BAND_315,
    KBD_CC1101_BAND_434,
    KBD_CC1101_BAND_868_915,
};
bool kbd_cc1101_band(KbdCc1101Band band);

#endif // BOARD_TDISPLAY_P4
