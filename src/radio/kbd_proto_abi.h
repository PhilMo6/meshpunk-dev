#pragma once

// ── Meshpunk keyboard-radio protocol-slot ABIs ──────────────────────────────
// The T-Display P4 keyboard's T-MixRF module has three radio chips, each with
// its own protocol slot: "cc1101" (the CC1101, sub-GHz), "nrf24" (the
// nRF24L01, 2.4 GHz) and "nfc" (the ST25R3916, NFC).
// `cc1101_protocol=`, `nrf24_protocol=` and `nfc_protocol=` in the settings
// file pick their protocols ("none" = the slot holds nothing). The three
// slots are independent of each other and of the other slots. A slot whose
// chip did not answer the firmware's boot probe runs no protocol.
//
// Plain C. The function tables and the shared host services are
// proto_abi.h's; this header adds what each slot's host API carries after
// them: its chip's SPI transfer and the chip's other lines. The versioning
// rule is proto_abi.h's: each slot counts its own version.
//
// THE CHIP. A protocol's init() and start() find its chip asleep: the
// firmware puts it to sleep at the boot probe, when the slot is left with
// "none", right after every stop() of a protocol (a switch, a standby, a
// module run, power-off), and after a start() that failed. The sleep
// states:
//  - CC1101: IOCFG2 = IOCFG0 = 0x2F, MCSM0 = 0x08 (no automatic
//    calibration, PO_TIMEOUT 2, pin control off), then SLEEP (SPWD). Woken
//    from SLEEP it has kept its configuration registers 0x00-0x28 and lost
//    0x29-0x2E (TI SWRS061 29.1, 29.2), its PATABLE except the first byte
//    (10.6) and its FIFOs (10.5).
//  - nRF24L01: power down (CONFIG = 0x08), CE low.
//  - ST25R3916: on IC type 5 the power-on frame FCh 04h 10h (ST DS12484 4.1;
//    the ST25R3916B, type 6, has none: DS13541 4.1), then on both types IO
//    configuration 1 = 0x07, IO configuration 2 = 0x80 (sup3V, the 3.3 V
//    supply) and operation control 0x00 (power-down mode). A protocol that
//    sends Set default sends sup3V again, and on type 5 the frame.
// With "none" and after a stop() the firmware also returns the CC1101's
// filter switch lines to inputs. Only the CC1101 is reset at boot (SRES):
// the nRF24L01 and the ST25R3916 keep their other registers from whatever
// wrote them last, so a protocol writes every register it relies on.
//
// CALLS. A protocol runs only in a slot whose chip answered the boot probe,
// which also took over the chip's lines. Every host function below may be
// called from any of a protocol's functions, with or without the mesh lock.
// xfer holds the SPI lock (the bus is the LoRa chip's) for its one
// transaction only: a protocol that calls it from loop() and from lua_tick
// keeps its own sequences of transactions apart (proto_abi.h). The line
// functions take no lock.

#include "proto_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

// Version 1: the first version of each slot.
#define CC1101_PROTO_ABI_VERSION 1
#define NRF24_PROTO_ABI_VERSION  1
#define NFC_PROTO_ABI_VERSION    1

// The CC1101 slot's host API (TI SWRS061).
typedef struct Cc1101HostApi {
    ProtoHost host;                  // shared services (proto_abi.h)

    // One SPI transaction with the chip: len bytes of tx clocked out, the
    // bytes clocked in stored in rx (rx may be NULL), 4 MHz, mode 0. After
    // the chip select goes low it waits at most 1 ms for SO to go low
    // (CHIP_RDYn, 10.1; a chip in SLEEP starts its crystal first) and clocks
    // nothing when SO stays high. false: SO stayed high, or tx is NULL or
    // len is 0.
    bool (*xfer)(const uint8_t* tx, uint8_t* rx, size_t len);
    // The level of GDO0 (n = 0) or GDO2 (n = 2), 0 or 1; -1 for another n.
    // IOCFG0 and IOCFG2 select what each pin outputs (Table 41). IOCFG1
    // stays 0x2E (SO 3-state while CSn is high): SO is the MISO line the
    // other chips share (section 26). MCSM0.PIN_CTRL_EN stays 0: the
    // firmware's reset pulse relies on it (19.1.2, 11.3).
    int  (*gdo_read)(int n);
    // The CC1101's filter switch (keyboard expander IO1 / IO2): mhz 315
    // drives IO1 0 / IO2 1, 434 drives 1 / 1, 868 and 915 drive 1 / 0; 0
    // makes both lines inputs again, which the expander's pull-ups hold
    // high: the 434 MHz combination. false: another mhz, or an expander
    // write failed.
    bool (*band_set)(int mhz);
} Cc1101HostApi;

// The nRF24 slot's host API (Nordic nRF24L01+ product specification v1.0).
typedef struct Nrf24HostApi {
    ProtoHost host;                  // shared services (proto_abi.h)

    // One SPI transaction with the chip as Cc1101HostApi.xfer, 8 MHz, mode
    // 0, without a wait for SO. false: tx is NULL or len is 0.
    bool (*xfer)(const uint8_t* tx, uint8_t* rx, size_t len);
    // CE high (on) or low. CE activates RX or TX mode (Table 1). With CONFIG.PWR_UP set and PRIM_RX 1, CE high leaves
    // standby-I for RX and CE low returns to it (6.1.3.1). With PRIM_RX 0 a
    // CE pulse of more than 10 us (Thce) transmits a payload from the TX
    // FIFO; with CE high and the TX FIFO empty the chip waits in standby-II;
    // CE low takes effect after the packet on the air (6.1.5). TX mode lasts
    // at most 4 ms at a time (6.1.5), except Appendix C's constant carrier
    // (CONT_WAVE and PLL_LOCK), which lasts while CE is high; never combine
    // CONT_WAVE with REUSE_TX_PL, or CE low does not end it (Appendix C).
    // ce_set(true) returns 4 us after CE rises, so a transfer may follow at
    // once (Tpece2csn, Table 16). W_REGISTER is executable in power down and
    // standby modes only (Table 20).
    void (*ce_set)(bool on);
    // The IRQ line's level, 0 or 1. Active low: 0 while STATUS holds an
    // interrupt flag (RX_DR, TX_DS, MAX_RT) that CONFIG does not mask;
    // writing 1 to the flag clears it (8.5).
    int  (*irq_read)(void);
} Nrf24HostApi;

// The NFC slot's host API (ST DS12484).
typedef struct NfcHostApi {
    ProtoHost host;                  // shared services (proto_abi.h)

    // One SPI transaction with the chip as Cc1101HostApi.xfer, 4 MHz, mode
    // 1, without a wait for SO. false: tx is NULL or len is 0.
    bool (*xfer)(const uint8_t* tx, uint8_t* rx, size_t len);
    // The IRQ line's level, 0 or 1. Active high: 1 from an interrupt until
    // the interrupt register that holds it has been read (4.3.1).
    int  (*irq_read)(void);
} NfcHostApi;

// A protocol's function table is ProtoOps alone, exported from the module
// elf as `cc1101proto_ops`, `nrf24proto_ops` or `nfcproto_ops`. init(host,
// dir): host is a const Cc1101HostApi*, Nrf24HostApi* or NfcHostApi*.
typedef ProtoOps Cc1101ProtoOps;
typedef ProtoOps Nrf24ProtoOps;
typedef ProtoOps NfcProtoOps;

#ifdef __cplusplus
}
#endif
