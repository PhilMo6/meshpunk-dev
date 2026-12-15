// radio_chip_lr2021.cpp — RadioChip over RadioLib's LR2021 (contract:
// radio_chip.h): the T-Display P4's LR2021 SKU. Facts from the bring-up
// rungs (p4/main/rung5_radio.c, rung6_lora_rx.cpp) and LilyGo's v1 board
// driver:
//  - Module(cs 24, irq NC, rst NC, busy 6): RESET is XL9535 IO16, pulsed
//    here before begin() (RadioLib's reset() skips an NC pin); the board's
//    DIO1 line, LR2021 DIO11 (LilyGo's v1 InitLr2021 sets DIO11 to the IRQ
//    function), is XL9535 IO17, so there is no interrupt GPIO and the HAL
//    polls the IRQ register. begin() selects DIO11 as RadioLib's IRQ pin;
//    the standby wake reads it through the expander (power_tdisplay_p4.cpp).
//  - The chip setup of LilyGo's v1 driver (lilygo_device_driver driver.cpp,
//    InitLr2021): TCXO mode at 3.0 V with a start time of 32768 periods of
//    32 MHz (RadioLib's setTCXO default, MESHPUNK-converted), the DC-DC
//    regulator, the RF-switch DIOs (setRfSwitch below) and DIO11 as the IRQ
//    pin. The supply is 3.3 V and the TCXO voltage must stay 200 mV below it
//    (LR2021 datasheet rev 2.2 Table 3-25). RadioLib's begin() also loads
//    Semtech's patch RAM after the reset (DS 22.3.1; MESHPUNK
//    LR2021::loadPram()), which LilyGo's driver does not.
//  - IRQ flags: RADIOLIB_LR2021_IRQ_* bits translated to the SX126x
//    positions the HAL reports. A CRC-errored receive keeps its flags
//    latched until they are cleared (rung 6: startReceive() alone does
//    not clear them); readData() clears them, so CRC_ERROR is reported
//    together with RX_DONE and the HAL's read path runs, fails the read
//    and re-arms RX.

#if defined(BOARD_TDISPLAY_P4)

#include "radio_chip.h"

#include <Arduino.h>
#include <RadioLib.h>

#include "../boards/tdisplay_p4_board.h"
#include "../meshpunk_sync.h"   // SLog

class ChipLR2021 : public RadioChip {
  LR2021* r;


  // The RF-switch DIOs, LilyGo's v1 driver's table: DIO6 drives the AT2401C
  // 2.4 GHz front end's RXEN and DIO7 its TXEN (LilyGo's LR2021 module
  // schematic: KG2 = RXEN from DIO6, KG1 = TXEN from DIO7), so DIO6 is high
  // in receive and DIO7 in transmit above 1500 MHz and both are low in every
  // other mode, the AT2401C's shut-down state (AT2401C datasheet 3.4); DIO8
  // is high in receive and transmit below 1500 MHz, DIO10 in receive and
  // transmit above it. A config byte's bits (DS 6.8.2 Table 6-45): 0 standby,
  // 1 rx_lf, 2 tx_lf, 3 rx_hf, 4 tx_hf. Each DIO is pulled down in sleep.
  // SetDioFunction is accepted in STDBY_RC only (DS 5.1.1). setDioFunction
  // and setDioRfSwitchConfig are below RadioLib's public API
  // (RADIOLIB_GODMODE, lib/RadioLib src/BuildOpt.h).
  int16_t setRfSwitch() {
    static const struct { uint8_t dio; uint8_t modes; } kRfSwitch[] = {
      { 6, 0x08 }, { 7, 0x10 }, { 8, 0x06 }, { 10, 0x18 },
    };
    int16_t state = r->standby(RADIOLIB_LR2021_STANDBY_RC);
    if (state != RADIOLIB_ERR_NONE) return state;
    for (const auto& s : kRfSwitch) {
      state = r->setDioFunction(s.dio, RADIOLIB_LR2021_DIO_FUNCTION_RF_SWITCH,
                                RADIOLIB_LR2021_DIO_SLEEP_PULL_DOWN);
      if (state == RADIOLIB_ERR_NONE) state = r->setDioRfSwitchConfig(s.dio, s.modes);
      if (state != RADIOLIB_ERR_NONE) {
        SLog.printf("[RADIO] LR2021 RF switch DIO%u = %d FAILED\n", (unsigned)s.dio, (int)state);
        return state;
      }
    }
    return RADIOLIB_ERR_NONE;
  }

  static uint32_t to_sx126x(uint32_t raw) {
    uint32_t f = 0;
    if (raw & RADIOLIB_LR2021_IRQ_TX_DONE)            f |= RADIOLIB_SX126X_IRQ_TX_DONE;
    if (raw & RADIOLIB_LR2021_IRQ_RX_DONE)            f |= RADIOLIB_SX126X_IRQ_RX_DONE;
    if (raw & RADIOLIB_LR2021_IRQ_PREAMBLE_DETECTED)  f |= RADIOLIB_SX126X_IRQ_PREAMBLE_DETECTED;
    if (raw & RADIOLIB_LR2021_IRQ_LORA_HEADER_VALID)  f |= RADIOLIB_SX126X_IRQ_HEADER_VALID;
    if (raw & RADIOLIB_LR2021_IRQ_LORA_HDR_CRC_ERROR) f |= RADIOLIB_SX126X_IRQ_HEADER_ERR;
    if (raw & RADIOLIB_LR2021_IRQ_CRC_ERROR)          f |= RADIOLIB_SX126X_IRQ_CRC_ERR | RADIOLIB_SX126X_IRQ_RX_DONE;
    if (raw & RADIOLIB_LR2021_IRQ_TIMEOUT)            f |= RADIOLIB_SX126X_IRQ_TIMEOUT;
    if (raw & RADIOLIB_LR2021_IRQ_CAD_DONE)           f |= RADIOLIB_SX126X_IRQ_CAD_DONE;
    if (raw & RADIOLIB_LR2021_IRQ_CAD_DETECTED)       f |= RADIOLIB_SX126X_IRQ_CAD_DETECTED;
    return f;
  }

public:
  explicit ChipLR2021(LR2021* radio) : r(radio) {}
  const char* name() const override { return "LR2021"; }

  int16_t begin() override {
    // Reset pulse through the expander (rung 6: 10 ms low, 20 ms settle).
    if (!tdp4_exp_set(TDP4_IO_RADIO_RST, false)) return RADIOLIB_ERR_UNKNOWN;
    delay(10);
    if (!tdp4_exp_set(TDP4_IO_RADIO_RST, true)) return RADIOLIB_ERR_UNKNOWN;
    delay(20);
    // IRQ output on DIO11, the pin wired to IO17; RadioLib's default is
    // DIO5, and its config() programs irqDioNum during begin().
    r->irqDioNum = 11;
    r->regulatorDCDC = true;
    // RadioLib's LoRa defaults (434 MHz, 125 kHz, SF9, CR7, private sync
    // word, 10 dBm, 8 symbols) with TCXO mode at 3.0 V; radio_hal_config()
    // programs the protocol's parameters next.
    int16_t state = r->begin(434.0f, 125.0f, 9, 7, RADIOLIB_LR2021_LORA_SYNC_WORD_PRIVATE, 10, 8, 3.0f);
    if (state != RADIOLIB_ERR_NONE) return state;
    uint16_t pram = 0;
    state = r->getPramVersion(&pram);
    SLog.printf("[RADIO] LR2021 patch RAM version 0x%04X (read = %d)\n", (unsigned)pram, (int)state);
    return setRfSwitch();
  }

  int16_t setFrequency(float mhz) override             { return r->setFrequency(mhz); }
  int16_t retune(float mhz) override                   { return r->setFrequency(mhz, false, 1); }
  int16_t setBandwidth(float khz) override             { return r->setBandwidth(khz); }
  int16_t setSpreadingFactor(uint8_t sf) override      { return r->setSpreadingFactor(sf); }
  int16_t setCodingRate(uint8_t cr) override           { return r->setCodingRate(cr); }
  int16_t setSyncWord(uint8_t sync_word) override      { return r->setSyncWord(sync_word); }
  // One length for transmit and receive. The LR2021 receiver needs the
  // length the transmitters use (LR20xx datasheet rev 2.2 section 9.2.1:
  // "identical preamble length on both the transmitter and receiver sides
  // ... In cases where the preamble length is not known or can vary, it is
  // advisable to program the maximum preamble length on the receiver
  // side"); the protocol supplies its wire value (meshcore: 32 at SF 8 and
  // below, 16 above; mtlite: 16).
  int16_t setPreambleLength(uint16_t symbols) override { return r->setPreambleLength(symbols); }
  // LoRa CRC on the LR2021 is on/off: setCRC(len) with len > 0 enables it.
  int16_t setCRC(bool on) override                     { return r->setCRC(on ? 1 : 0); }
  int16_t setOutputPower(int8_t chip_dbm) override     { return r->setOutputPower(chip_dbm); }
  // RadioLib's setRxBoostedGainMode(level): "0 (disabled) to 7 (maximum
  // boost)". On = the maximum.
  int16_t setRxBoost(bool on) override                 { return r->setRxBoostedGainMode(on ? 7 : 0); }

  // RadioLib's LR2021 startReceive() (SetRxPath, SetRfFrequency,
  // SetLoraPacketParams, SetRx) is rejected by the chip while it is already
  // receiving: -706 / -707 on every re-arm after a packet read in build 32
  // (RadioLib's readData() leaves the chip in RX), and 500 times a second
  // after boot in builds 32-33, where the protocol's start and the
  // dispatcher's first recv both start receive. From standby — the state
  // finishTransmit() leaves — the same sequence never failed. Standby first
  // makes receive start from any state.
  int16_t  startReceive() override {
    r->standby();
    return r->startReceive();
  }
  uint32_t irqFlags() override                         { return to_sx126x(r->getIrqFlags()); }
  // The receive flags a caller clears while the chip keeps receiving
  // (radio_hal_clear_irq), from their SX126x positions to this chip's.
  int16_t  clearIrq(uint32_t flags) override {
    uint32_t raw = 0;
    if (flags & RADIOLIB_SX126X_IRQ_PREAMBLE_DETECTED) raw |= RADIOLIB_LR2021_IRQ_PREAMBLE_DETECTED;
    if (flags & RADIOLIB_SX126X_IRQ_HEADER_VALID)      raw |= RADIOLIB_LR2021_IRQ_LORA_HEADER_VALID;
    if (flags & RADIOLIB_SX126X_IRQ_HEADER_ERR)        raw |= RADIOLIB_LR2021_IRQ_LORA_HDR_CRC_ERROR;
    return raw ? r->clearIrqFlags(raw) : RADIOLIB_ERR_NONE;
  }
  // DIO11 reaches the host through the expander (IO17), not a GPIO.
  int irqGpio() const override                         { return -1; }
  size_t   packetLength() override                     { return r->getPacketLength(); }
  int16_t  readData(uint8_t* buf, size_t len) override { return r->readData(buf, len); }
  int16_t  startTransmit(const uint8_t* buf, size_t len) override { return r->startTransmit(buf, len); }
  int16_t  finishTransmit() override                   { return r->finishTransmit(); }
  float    packetRssi() override                       { return r->getRSSI(); }
  float    packetSnr() override                        { return r->getSNR(); }
  // skipReceive: the HAL asks while the receiver is armed; without it
  // RadioLib's getRSSI(false) wraps the read in its own startReceive() and
  // standby().
  float    channelRssi() override                      { return r->getRSSI(false, true); }
  uint32_t timeOnAirUs(size_t len) override            { return (uint32_t)r->getTimeOnAir(len); }
  int16_t  standby() override                          { return r->standby(); }
  int16_t  sleep() override                            { return r->sleep(); }
  // RadioLib's LR2021 setStandbyXOSC is a MESHPUNK addition (the SX126x
  // driver's, for this chip).
  int16_t  keepOscillator(bool on) override            { return r->setStandbyXOSC(on); }

  // Receiver recovery: Calibrate(ALL) in standby — the command RadioLib's
  // config() runs at begin() — then the front-end calibration for the
  // operating frequency (recalibration advised after a large temperature
  // change, DS 6.4): Calibrate(ALL) holds no front-end block, and
  // setFrequency() runs CalibFE only away from the frequency of RadioLib's
  // record of the last one, so the record is cleared first. The rx boost
  // comes back last.
  // Calibrate, calFeMHz and getMod() (the BUSY wait) are below RadioLib's
  // public API (RADIOLIB_GODMODE, lib/RadioLib src/BuildOpt.h).
  int16_t recalibrate(float freq_mhz, bool rx_boost) override {
    int16_t first = RADIOLIB_ERR_NONE;
    radio_chip_recovery_step(first, "standby", r->standby());
    radio_chip_recovery_step(first, "calibrate", r->calibrate(RADIOLIB_LR2021_CALIBRATE_ALL));
    Module* m = r->getMod();
    m->hal->delay(5);
    uint32_t start = millis();
    while (m->hal->digitalRead(m->getGpio())) {
      if (millis() - start > 50) {
        radio_chip_recovery_step(first, "BUSY low after calibrate", RADIOLIB_ERR_SPI_CMD_TIMEOUT);
        break;
      }
      m->hal->yield();
    }
    r->calFeMHz = 0;
    if (freq_mhz > 0.0f) {
      radio_chip_recovery_step(first, "front-end calibration and frequency", r->setFrequency(freq_mhz));
    }
    if (rx_boost) radio_chip_recovery_step(first, "rx boost", r->setRxBoostedGainMode(7));
    return first;
  }
};

RadioChip* radio_chip_lr2021(LR2021* radio) { return new ChipLR2021(radio); }

#endif // BOARD_TDISPLAY_P4
