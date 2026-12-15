#pragma once

#include <stdint.h>

// ── Radio HAL ────────────────────────────────────────────────────────────────
// The ONE access path to the LoRa chip, whichever LoRa protocol is active:
// bring-up, parameter programming, and the raw polled TX/RX primitives.
// Protocol modules call these through the LoraHostApi table. Every call
// that reaches the chip takes SPI_LOCK (the bus is shared with TFT + SD on
// the T-Deck). The chip itself sits behind a RadioChip adapter
// (radio_chip.h): the SX1262 on the S3 boards and the T-Display P4's SX1262
// SKU, the LR2021 on the P4's other SKU — IRQ snapshots are always in SX126x
// bit positions.
//
// This header is MeshCore-free on purpose: protocol modules compile against
// it (via the LoraHostApi function table), and the record of what the chip
// is programmed with must not depend on MeshCore headers.

class SX1262;   // RadioLib; CustomSX1262 derives from it

struct RadioParams {
  float    freq_mhz;
  float    bw_khz;
  uint8_t  sf;
  uint8_t  cr;
  int8_t   tx_dbm_radiated;  // radiated dBm (UI/prefs unit); boards with a PA
                             // front-end map it to chip dBm inside the HAL
  bool     crc;
  uint8_t  sync_word;        // LoRa sync word byte (0x12 private, 0x2B Meshtastic)
  uint16_t preamble_len;     // preamble symbols
};

// The values the chip ran with before the HAL existed: RadioLib's begin()
// defaults, now programmed explicitly so they are visible and settable.
#define RADIO_HAL_SYNC_WORD_DEFAULT 0x12
#define RADIO_HAL_PREAMBLE_DEFAULT  8

// Bind the HAL to the SX1262 object (constructed in main.cpp). Call once in
// setup() before radio_hal_begin().
void radio_hal_init(SX1262* radio);

// The board's transmit hooks, run by the HAL around every transmission
// whichever protocol sends, both under the SPI lock: before() ahead of the
// chip's transmit; after() once the chip has left transmit (send finished,
// a failed start, or a standby, sleep, receive start, recovery or standby
// oscillator change that ends it). main.cpp hands over its MainBoard's
// onBeforeTransmit / onAfterTransmit: the Heltec V4 switches its front end
// there; on the other boards they do nothing. nullptr = none. Call once in
// setup() before radio_hal_begin().
void radio_hal_set_tx_hooks(void (*before)(void), void (*after)(void));

// Chip bring-up: the adapter's begin() (RadioLib begin() with the board's
// TCXO voltage, then the board's module wiring: the SX1262 boards a 140 mA
// current limit, the Heltec V4 and Wio L2 DIO2 as RF switch, the Heltec V4
// register 0x8B5 bit 0; the LR2021 its RF-switch DIOs). On the T-Display P4
// the LR2021 is tried first and the SX1262 when no LR2021 answers (the two
// SKUs).
// Returns false if begin() failed (logged either way); the chip is then not
// driven at all.
bool radio_hal_begin();

// Program all RF parameters. Logs each RadioLib result; returns true only if
// every call returned RADIOLIB_ERR_NONE. Leaves the chip in standby — the
// caller re-enters RX (MeshCore: the dispatcher's next recvRaw; other
// protocols: radio_hal_start_receive()).
bool radio_hal_config(const RadioParams& p);

// ── Raw ops (every protocol path) ────────────────────────────────────────────
// Polled model: no ISRs. The protocol's loop() (mesh_task, Core 1, 2ms
// cadence) calls poll_irq() and reacts to RX_DONE/TX_DONE flags.
bool     radio_hal_start_receive();
// Chip armed in RX (HAL-tracked; every chip access flows through these raw
// ops, so this is the standby loop's RX check under any protocol).
bool     radio_hal_in_recv();
// SX126x IRQ flag snapshot. On a board whose radio IRQ line is a GPIO
// (radio_chip.h irqGpio()) the register is read only while that line is
// high; while it is low the result is 0 without a bus transaction. The line
// carries TX_DONE, RX_DONE and HEADER_VALID, so the other flags (CRC_ERR,
// HEADER_ERR, TIMEOUT) show only beside one of those.
uint32_t radio_hal_poll_irq();
// Clears the receive flags PREAMBLE_DETECTED, HEADER_VALID and HEADER_ERR
// among `flags` (the positions radio_hal_poll_irq() reports); every other
// bit is ignored, so a pending TX_DONE or RX_DONE is never lost. The chip
// keeps receiving.
void     radio_hal_clear_irq(uint32_t flags);
int      radio_hal_read_packet(uint8_t* buf, int max_len); // after RX_DONE; re-arms RX; -1 on error
bool     radio_hal_start_send(const uint8_t* buf, int len);
void     radio_hal_send_finished();                       // after TX_DONE: finishTransmit + re-enter RX
float    radio_hal_last_rssi();
float    radio_hal_last_snr();
float    radio_hal_current_rssi();       // instantaneous channel RSSI (CSMA / noise floor)
uint32_t radio_hal_time_on_air_ms(int len_bytes);
uint8_t  radio_hal_last_sf();            // as programmed by the last config
bool     radio_hal_standby();
bool     radio_hal_sleep();
void     radio_hal_set_rx_boost(bool en);   // a refusal by the chip is logged
bool     radio_hal_rx_boost();           // last state given to set_rx_boost
bool     radio_hal_set_tx_power(int8_t radiated_dbm);
// Full receiver recovery: warm sleep + Calibrate(ALL) + image recalibration
// for the operating band + board wiring/rx-boost re-apply. Leaves standby —
// the caller re-enters RX. A step that fails is logged ("[RADIO] recovery:
// ... FAILED", then "[RADIO] receiver recovery FAILED (<first code>)").
void     radio_hal_reset_agc();
// The chip's name in lower case ("sx1262", "lr2021": the adapter's name()),
// recorded by a successful radio_hal_begin(); "" before it and after a
// failed one.
const char* radio_hal_chip_id();
// Retune: the adapter's retune(mhz) under SPI_LOCK, no log line (a sweep
// calls it hundreds of times a second). The caller has the chip in
// standby: outside the range the chip's last calibration covers (SX1262:
// the band of its last image calibration; LR2021: 10 MHz either side of its
// last front-end calibration), RadioLib first calibrates for the new
// frequency (SX1262 image calibration, which ends in standby; LR2021
// front-end calibration, which the chip refuses while it receives and
// which fails while a strong signal saturates the receiver: a retune tries
// it once, radio_hal_config() up to 10 times 100 ms apart). A
// successful retune becomes the operating frequency
// that radio_hal_reset_agc() hands to the adapter's recalibrate(). in_recv
// is false afterwards: radio_hal_start_receive() receives on the new
// frequency. True on RADIOLIB_ERR_NONE.
bool     radio_hal_set_frequency(float mhz);

// ── Standby receive ──────────────────────────────────────────────────────────
// Standby oscillator: whether the chip's standby keeps its crystal
// oscillator running (the adapter's keepOscillator: RadioLib's
// setStandbyXOSC). false from boot; a protocol sets it (lora_proto_abi.h
// radio_keep_oscillator). The chip is in standby afterwards (in_recv false).
// A change is logged. True on RADIOLIB_ERR_NONE.
bool     radio_hal_keep_oscillator(bool on);

// Whether the chip keeps receiving through a standby: true at boot and set
// true again each time the LoRa slot takes a protocol, before its init()
// (lora_slot.cpp's selected hook); false when the protocol asked for no
// receive (lora_proto_abi.h radio_standby_rx). main.cpp's standby_run() reads
// it once as a standby begins (standby_no_radio()): when it is false then,
// the standby arms no radio wake, does not wait for receive, and puts the
// chip in standby and then to sleep after the protocol's prepare_sleep. A
// change is logged.
void     radio_hal_set_standby_rx(bool rx);
bool     radio_hal_standby_rx();

// ── Antenna switch (boards with one) ─────────────────────────────────────────
// T-Display P4: SKY13453 VCTL on expander IO1, 1 = the internal antenna, 0 =
// the MMCX connector (LilyGo v1 driver SetSky13453RfSwitch). Boards without
// a switch: antenna_switch() false, antenna_external() false, set_antenna()
// refused. The selection is the firmware pref antenna=internal|external
// (main.cpp): antenna_select() records the loaded pref, radio_hal_begin()
// writes it before the chip comes up, set_antenna() writes a change at once.
bool        radio_hal_antenna_switch();        // the board has a switch
bool        radio_hal_antenna_external();      // current selection
void        radio_hal_antenna_select(bool external);
// Select the antenna now. Returns nullptr when done, otherwise the reason it
// was not: no switch on this board, a transmission still on the air after a
// bounded wait (the PA must not see the switch move), or a failed write.
const char* radio_hal_set_antenna(bool external);
