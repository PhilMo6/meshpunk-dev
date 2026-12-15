// radio_chip_sx126x.cpp — RadioChip over RadioLib's SX1262 (contract:
// radio_chip.h): the T-Deck, Heltec V4 and Wio Tracker L2 radio, and the
// T-Display P4's SX1262 SKU. The board module wiring is applied in begin()
// and re-applied by recalibrate(). The SX1262 object itself is main.cpp's
// (RADIO_CLASS radio).

#include "radio_chip.h"

#include <Arduino.h>
#include <RadioLib.h>

#include "../meshpunk_sync.h"   // SLog

class ChipSX126x : public RadioChip {
  SX1262* r;

  // The TCXO on DIO3: Heltec V4 1.8 V; Wio L2 3.0 V, the Meshtastic
  // seeed_wio_tracker_L2 variant's SX126X_DIO3_TCXO_VOLTAGE; the T-Deck and
  // the P4's SX1262 SKU RadioLib's default, 1.6 V. begin() sets it before
  // its complete calibration (SX1261/2 datasheet 9.2.1: with a TCXO, the
  // complete calibration follows SetDIO3AsTcxoCtrl).
#if defined(BOARD_HELTEC_V4)
  static constexpr float kTcxoVolts = 1.8f;
#elif defined(BOARD_WIO_L2)
  static constexpr float kTcxoVolts = 3.0f;
#else
  static constexpr float kTcxoVolts = 1.6f;
#endif

  // The board wiring, applied after begin() and again after recalibrate()'s
  // calibration, where MeshCore's sx126xResetAGC re-applies it ("RX
  // settings that calibration may reset"): on the Heltec V4 and the Wio L2
  // the RF switch (Heltec: the FEM's TX/RX switch) driven from DIO2; on the
  // Heltec V4 register 0x8B5 bit 0, which MeshCore's Heltec V4 variant sets
  // "for improved RX" at begin and after every AGC reset
  // (lib/MeshCore/variants/heltec_v4/platformio.ini SX126X_REGISTER_PATCH;
  // src/helpers/radiolib/CustomSX1262.h, SX126xReset.h). The register is not
  // in the SX1261/2 datasheet. readRegister and writeRegister are below
  // RadioLib's public API (RADIOLIB_GODMODE, lib/RadioLib src/BuildOpt.h).
  int16_t applyBoardWiring() {
    int16_t s = RADIOLIB_ERR_NONE;
#if defined(BOARD_HELTEC_V4) || defined(BOARD_WIO_L2)
    s = r->setDio2AsRfSwitch(true);
    if (s != RADIOLIB_ERR_NONE) return s;
#endif
#if defined(BOARD_HELTEC_V4)
    uint8_t v = 0;
    s = r->readRegister(0x8B5, &v, 1);
    if (s != RADIOLIB_ERR_NONE) return s;
    v |= 0x01;
    s = r->writeRegister(0x8B5, &v, 1);
#endif
    return s;
  }

public:
  explicit ChipSX126x(SX1262* radio) : r(radio) {}
  const char* name() const override { return "SX1262"; }

  // RadioLib's LoRa defaults (434 MHz, 125 kHz, SF9, CR7, private sync word,
  // 10 dBm, 8 symbols) with the board's TCXO voltage; radio_hal_config()
  // programs the protocol's parameters next. Then, on every board, a
  // 140 mA over-current limit: the value SetPaConfig applies for the
  // SX1262's PA (DS Table 12-1), which RadioLib's begin() replaces with
  // 60 mA; +20 dBm draws 84-102 mA (DS Table 3-6). RadioLib's
  // setOutputPower() keeps the limit it finds.
  int16_t begin() override {
    int16_t state = r->begin(434.0f, 125.0f, 9, 7, RADIOLIB_SX126X_SYNC_WORD_PRIVATE, 10, 8,
                             kTcxoVolts);
    SLog.printf("[RADIO] RadioLib begin(TCXO %.1f V) = %d %s\n", kTcxoVolts, (int)state,
                state == RADIOLIB_ERR_NONE ? "OK" : "FAILED");
    if (state != RADIOLIB_ERR_NONE) return state;
    state = r->setCurrentLimit(140);
    SLog.printf("[RADIO] setCurrentLimit(140) = %d %s\n", (int)state,
                state == RADIOLIB_ERR_NONE ? "OK" : "FAILED");
    if (state != RADIOLIB_ERR_NONE) return state;
    state = applyBoardWiring();
    SLog.printf("[RADIO] board wiring = %d %s\n", (int)state,
                state == RADIOLIB_ERR_NONE ? "OK" : "FAILED");
    return state;
  }

  int16_t setFrequency(float mhz) override             { return r->setFrequency(mhz); }
  int16_t retune(float mhz) override                   { return r->setFrequency(mhz); }
  int16_t setBandwidth(float khz) override             { return r->setBandwidth(khz); }
  int16_t setSpreadingFactor(uint8_t sf) override      { return r->setSpreadingFactor(sf); }
  int16_t setCodingRate(uint8_t cr) override           { return r->setCodingRate(cr); }
  int16_t setSyncWord(uint8_t sync_word) override      { return r->setSyncWord(sync_word); }
  int16_t setPreambleLength(uint16_t symbols) override { return r->setPreambleLength(symbols); }
  // LoRa CRC is on/off; 1/0 exactly as the pre-HAL code's setCRC(true).
  int16_t setCRC(bool on) override                     { return r->setCRC(on ? 1 : 0); }
  int16_t setOutputPower(int8_t chip_dbm) override     { return r->setOutputPower(chip_dbm); }
  int16_t setRxBoost(bool on) override                 { return r->setRxBoostedGainMode(on, true); }

  // RadioLib's receive IRQ set (RX_DONE, TIMEOUT, CRC_ERR, HEADER_VALID,
  // HEADER_ERR), with HEADER_VALID routed onto DIO1 beside RX_DONE where
  // DIO1 is a GPIO: the HAL reads the IRQ register only while that line is
  // high (irqGpio(), radio_chip.h), and the CSMA check tests HEADER_VALID.
  // Transmit keeps RadioLib's mapping: TX_DONE on DIO1.
  int16_t startReceive() override {
    RadioLibIrqFlags_t dio1 = RADIOLIB_IRQ_RX_DEFAULT_MASK;
    if (irqGpio() >= 0) dio1 |= (1UL << RADIOLIB_IRQ_HEADER_VALID);
    return r->startReceive(RADIOLIB_SX126X_RX_TIMEOUT_INF, RADIOLIB_IRQ_RX_DEFAULT_FLAGS, dio1, 0);
  }
  uint32_t irqFlags() override                         { return r->getIrqFlags(); }
  int16_t  clearIrq(uint32_t flags) override           { return r->clearIrqFlags(flags); }
  // DIO1, as main.cpp's Module was given it (PIN_LORA_DIO1); RADIOLIB_NC
  // on the T-Display P4's SX1262 SKU, whose DIO1 is an expander input.
  // getMod() is below RadioLib's public API (RADIOLIB_GODMODE, lib/RadioLib
  // src/BuildOpt.h).
  int irqGpio() const override {
    uint32_t pin = r->getMod()->getIrq();
    return pin == RADIOLIB_NC ? -1 : (int)pin;
  }
  size_t   packetLength() override                     { return r->getPacketLength(); }
  int16_t  readData(uint8_t* buf, size_t len) override { return r->readData(buf, len); }
  int16_t  startTransmit(const uint8_t* buf, size_t len) override { return r->startTransmit(buf, len); }
  int16_t  finishTransmit() override                   { return r->finishTransmit(); }
  float    packetRssi() override                       { return r->getRSSI(); }
  float    packetSnr() override                        { return r->getSNR(); }
  float    channelRssi() override                      { return r->getRSSI(false); }
  uint32_t timeOnAirUs(size_t len) override            { return (uint32_t)r->getTimeOnAir(len); }
  int16_t  standby() override                          { return r->standby(); }
  // SetSleep is accepted only in standby (SX1261/2 datasheet 13.1.1), and
  // the chip may be receiving.
  int16_t  sleep() override {
    int16_t s = r->standby();
    if (s != RADIOLIB_ERR_NONE) return s;
    return r->sleep();
  }
  int16_t  keepOscillator(bool on) override            { return r->setStandbyXOSC(on); }

  // MeshCore's sx126xResetAGC: warm sleep (entered from standby, SX1261/2
  // datasheet 13.1.1) powers down the analog front end, Calibrate(ALL)
  // refreshes the ADC/PLL/image calibration, then the image calibration is
  // redone for the operating band (Calibrate defaults it to 902-928 MHz)
  // and the wiring + rx boost come back. Calibrate
  // goes through SX126x::calibrate(), which also empties RadioLib's image
  // calibration record; the BUSY wait reads the Module (RADIOLIB_GODMODE,
  // lib/RadioLib src/BuildOpt.h).
  int16_t recalibrate(float freq_mhz, bool rx_boost) override {
    int16_t first = RADIOLIB_ERR_NONE;
    radio_chip_recovery_step(first, "standby", r->standby());
    radio_chip_recovery_step(first, "warm sleep", r->sleep(true));
    radio_chip_recovery_step(first, "wake to standby", r->standby(RADIOLIB_SX126X_STANDBY_RC, true));
    radio_chip_recovery_step(first, "calibrate", r->calibrate(RADIOLIB_SX126X_CALIBRATE_ALL));
    r->mod->hal->delay(5);
    uint32_t start = millis();
    while (r->mod->hal->digitalRead(r->mod->getGpio())) {
      if (millis() - start > 50) {
        radio_chip_recovery_step(first, "BUSY low after calibrate", RADIOLIB_ERR_SPI_CMD_TIMEOUT);
        break;
      }
      r->mod->hal->yield();
    }
    if (freq_mhz > 0.0f) radio_chip_recovery_step(first, "image calibration", r->calibrateImage(freq_mhz));
    radio_chip_recovery_step(first, "board wiring", applyBoardWiring());
    if (rx_boost) radio_chip_recovery_step(first, "rx boost", r->setRxBoostedGainMode(true, true));
    return first;
  }
};

RadioChip* radio_chip_sx126x(SX1262* radio) { return new ChipSX126x(radio); }
