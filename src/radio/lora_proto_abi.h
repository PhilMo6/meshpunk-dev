#pragma once

// ── Meshpunk LoRa protocol-slot ABI ──────────────────────────────────────────
// The LoRa radio's protocol slot (docs/PROTOCOL_ABI.md). `lora_protocol=` in
// the settings file picks its protocol; a module is a .loraproto.elf in
// <drive>:/meshpunk/lora_protos/<id>/ (internal drive first, then the card).
// The slot's protocol changes with the Lua session down: the running one is
// stopped and unloaded, then the new one is loaded and started
// (proto_slot.h, proto_slot_switch_run).
//
// Plain C. The function table starts with proto_abi.h's ProtoOps and the
// host API with its ProtoHost; this header adds what the LoRa slot carries
// after them. The versioning rule is proto_abi.h's.
//
// RULES in addition to proto_abi.h's:
//  - loop() polls the radio through radio_poll_irq(): the firmware installs
//    no radio interrupt handler for a protocol.
//  - send_channel_text, send_text, get_peers, get_config and set_config are
//    called from the Lua task (Core 0) with the mesh lock held.
//  - prepare_sleep runs once as a light-sleep standby begins, before its
//    first sleep, and note_wake once as it ends, after its last; both on
//    the Lua task with the mesh lock held. NULL = nothing to do. A protocol
//    that asked for no receive (radio_standby_rx(false)) has its chip put
//    to sleep between them and does not use the radio there (its loop()
//    still runs in the standby's awake windows).
//  - Files: a module uses the exported fopen family with VFS paths.
//    init()'s dir is the module's install folder; host.data_dir() is the
//    protocol's data folder on the chosen mesh storage.
//  - Memory: a module is loaded into a block of its own, made for it before
//    the load and returned as a whole after its unload. The block holds the
//    module's image and the heap the module declares: it exports
//    `const uint32_t proto_heap_kb`, the most its protocol has allocated
//    through host.mem_alloc at one time, in KB, and a module without that
//    export is not loaded. host.mem_alloc and host.mem_free serve that
//    block; an allocation past it fails (NULL, logged).
//  - stop() ends the protocol's run on this load: it saves the protocol's
//    state, leaves the chip in standby and deletes every kernel object the
//    protocol made (a queue, a semaphore, a timer). The module is unloaded
//    after it, so init() is called once per load. Memory from host.mem_alloc
//    that stop() does not free goes back with the block.

#include "proto_abi.h"

#ifdef __cplusplus
extern "C" {
#endif

// Version 4: the first version with the proto_abi.h layout. Version 5: the
// memory and stop() rules above, the exported proto_heap_kb, and
// radio_clear_irq at the end of the host API. The firmware loads version 5
// and refuses modules of versions 1 to 4.
#define LORA_PROTO_ABI_VERSION 5

// One row of get_peers() output: the peer surface every protocol offers.
typedef struct {
    char     id[24];       // protocol-native node id (hex/short form)
    char     name[32];     // display name
    uint32_t last_heard;   // device epoch seconds (0 = never)
    float    snr;
    float    rssi;
} LoraProtoPeer;

// The LoRa slot's host API.
typedef struct LoraHostApi {
    ProtoHost host;                  // shared services (proto_abi.h)

    // ── Radio (the protocol owns the chip while it runs) ──
    bool     (*radio_config)(float freq_mhz, float bw_khz, uint8_t sf, uint8_t cr,
                             int8_t tx_dbm_radiated, bool crc,
                             uint8_t sync_word, uint16_t preamble_len);
    bool     (*radio_start_receive)(void);
    // IRQ flag snapshot. Where the radio IRQ line is a GPIO the host reads
    // the register only while that line is high and returns 0 otherwise; the
    // line carries TX_DONE, RX_DONE and HEADER_VALID, so CRC_ERR, HEADER_ERR
    // and TIMEOUT show only beside one of those.
    uint32_t (*radio_poll_irq)(void);
    int      (*radio_read_packet)(uint8_t* buf, int max_len); // after RX_DONE; re-arms RX
    // A transmission. The host runs the board's front-end switching around
    // it (the Heltec V4's power amplifier and LNA), from the start to
    // radio_send_finished() or whatever ends it first (radio_standby,
    // radio_sleep, radio_start_receive, radio_reset_agc,
    // radio_keep_oscillator): a protocol switches nothing itself.
    bool     (*radio_start_send)(const uint8_t* buf, int len);
    void     (*radio_send_finished)(void);                  // after TX_DONE; re-enters RX
    float    (*radio_last_rssi)(void);                      // the last packet's
    float    (*radio_last_snr)(void);
    bool     (*radio_standby)(void);
    bool     (*radio_sleep)(void);
    // Air time of a packet of len_bytes at the current radio parameters, ms.
    uint32_t (*radio_time_on_air_ms)(int len_bytes);
    // Instantaneous channel RSSI.
    float    (*radio_current_rssi)(void);
    // Full receiver recovery: the chip's calibrations redone for the
    // frequency set last (SX1262: warm sleep, Calibrate(ALL), image
    // calibration; LR2021: Calibrate(ALL), front-end calibration). Leaves
    // standby: the protocol re-enters RX afterwards.
    void     (*radio_reset_agc)(void);
    void     (*radio_set_rx_boost)(bool en);

    // ── Shared message store (mstore) ──
    // A message stored here gets paged chat, unread badges, notifications
    // and retention. channel_idx is a record field only (paths are keyed by
    // name); pass the protocol's own channel ordinal.
    void (*store_channel_msg)(const char* ch_name, int channel_idx,
                              const char* from, const char* text,
                              uint32_t timestamp, float snr, float rssi,
                              uint8_t hops, bool direct);
    void (*store_dm_msg)(const char* peer, const char* from, const char* text,
                         uint32_t timestamp, float snr, float rssi,
                         uint8_t hops, bool direct);
    // Unread counters (call from loop(): the mesh lock is held there).
    void (*unread_bump_channel)(const char* ch_name);
    void (*unread_bump_dm)(const char* name);

    // A message arrived: sound and keyboard blink (safe from the mesh task).
    void (*notify_message_alert)(void);

    void (*random_bytes)(uint8_t* out, int len);   // hardware TRNG

    // Push one complete wire frame into the capture ring of Tools/Packets
    // (nothing happens unless the user armed capture). Call from loop().
    // dir: 0 = rx, 1 = tx, 2 = tx failed.
    void (*capture_frame)(uint8_t dir, const uint8_t* raw, int len,
                          float snr, float rssi);

    // Last-known GPS fix (the most recent real fix or the boot seed); false
    // = none yet, lat/lon untouched.
    bool (*gps_fix)(double* lat, double* lon);

    // Mesh-derived time offered to the host's clock authority. quality 0-4
    // maps onto the host's tier table (0 seed .. 3 GPS-fix grade .. 4 typed
    // by the user); a higher existing authority wins. True = accepted.
    bool (*clock_suggest)(uint32_t epoch, uint8_t quality);

    // Battery in millivolts; 0 = unknown on this board.
    uint16_t (*batt_mv)(void);

    // ── Radio: the chip, a retune, receive through a standby ──
    // The LoRa chip the firmware drives: "sx1262" or "lr2021"; "" when no
    // chip came up. The chip is brought up before the protocol's init().
    const char* (*radio_chip)(void);
    // Retune to mhz with no console line (a sweep calls it at any rate).
    // Call it with the chip in standby (radio_standby());
    // radio_start_receive() then receives on the new frequency. When mhz
    // lies outside what the chip's last calibration covers, RadioLib first
    // calibrates the chip for it. The SX1262's image calibration is picked
    // by the whole-MHz part of mhz: 430-440, 470-510, 779-787, 863-870 or
    // 902-928 calibrate 428-444, 468-516, 772-788, 860-876 or 900-932 MHz
    // (Semtech's table, DS 9.2.1), any other value a range reaching at
    // least 5 MHz either side of mhz; it ends in standby. The LR2021's
    // front-end calibration covers 10 MHz
    // either side of the 4 MHz grid point nearest mhz; the chip refuses it
    // while it receives, and it fails while a strong signal saturates the
    // receiver. A retune tries it once and returns false at once when it
    // fails (radio_config() repeats it up to 10 times, 100 ms apart); the
    // next retune tries again. RadioLib takes
    // SX1262 150-960 MHz and LR2021 150-960, 1900-2200 and 2400-2500 MHz.
    // Every other parameter is kept. On the LR2021 three of them depend on
    // the band (below or above 1500 MHz): a receive uses the receive path
    // and the receive boost of its own band
    // (radio_set_rx_boost() sets the boost of the band the chip is tuned
    // to; RadioLib's default where none was set), and radio_config()
    // selects the power amplifier of its frequency's band, so a
    // transmission after a retune across 1500 MHz needs radio_config()
    // first. radio_reset_agc() recovers the receiver for the frequency set
    // last. True = the chip took the frequency.
    bool (*radio_set_frequency)(float mhz);
    // Whether the chip keeps receiving through a standby. The slot sets it
    // true each time it takes a protocol, before that protocol's init(). A
    // standby reads it once as it begins, before prepare_sleep; a change
    // made during a standby counts from the next one. true: a light sleep
    // starts only while the chip is armed in receive, and the chip's IRQ
    // line wakes the device. false: after prepare_sleep the chip is put in
    // standby (a transmission still on the air ends there) and then to
    // sleep, and the button and the timer wake the device. The chip stays
    // asleep after the standby until the protocol wakes it with
    // radio_standby() or radio_start_receive(). A sleeping chip holds its
    // busy line high: a call that sends the chip a command before waking it
    // (radio_config(), radio_set_frequency()) has RadioLib wait 1 s for
    // that line before each command, and returns false. loop() runs between
    // the sleeps either way.
    void (*radio_standby_rx)(bool rx);

    // Whether the chip's standby keeps its crystal oscillator (the board's
    // TCXO) running. false at every boot: standby runs on the chip's RC
    // oscillator and stops the crystal, and the next receive or transmit
    // start waits for it (RadioLib programs 5 ms on the SX1262 boards; the
    // LR2021's start time is about 1 ms). true: the crystal keeps running
    // in standby, so a standby, retune and receive start is that much
    // shorter, and the chip draws more while in standby (SX1262: 0.8 mA
    // against 0.6 mA, the TCXO's own current on top). RadioLib enters
    // standby before every receive start, transmit start and retune, and
    // the chip falls back to the same standby after a transmission. A sleep
    // stops the crystal either way. The chip is in standby when the call
    // returns. It lasts until the protocol changes it or the device
    // restarts: a protocol that sets it true sets it false when it no
    // longer needs it, at the latest in stop(). True = the chip took it.
    bool (*radio_keep_oscillator)(bool on);

    // Clears receive flags in the chip's IRQ register while it keeps
    // receiving: PREAMBLE_DETECTED (0x0004), HEADER_VALID (0x0010) and
    // HEADER_ERR (0x0020) among `flags`, in the positions radio_poll_irq()
    // reports; any other bit is ignored. For a flag that stays set with no
    // packet following it.
    void (*radio_clear_irq)(uint32_t flags);
} LoraHostApi;

// A LoRa protocol's function table, exported from the module elf as
// `loraproto_ops`. init(host, dir): host is a const LoraHostApi*.
typedef struct LoraProtoOps {
    ProtoOps ops;                    // the common part (proto_abi.h)

    // Send (Lua task, mesh lock held). false = not sent.
    bool (*send_channel_text)(const char* channel, const char* text);
    bool (*send_text)(const char* peer, const char* text);

    // Peer table snapshot; returns the rows filled.
    int  (*get_peers)(LoraProtoPeer* out, int max);

    // Per-protocol settings (the protocol's own settings app owns the keys).
    // get returns the bytes written (0 = unknown key), set whether the value
    // was accepted.
    int  (*get_config)(const char* key, char* out, int out_sz);
    bool (*set_config)(const char* key, const char* val);

    // Around a light-sleep standby: prepare_sleep as it begins, note_wake
    // as it ends (RULES above). NULL = nothing to do.
    void (*prepare_sleep)(void);
    void (*note_wake)(void);
} LoraProtoOps;

#ifdef __cplusplus
}
#endif
