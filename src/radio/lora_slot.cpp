#include "lora_slot.h"

#include <Arduino.h>
#include <FS.h>
#include <esp_random.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "radio_hal.h"
#include "radio_capture.h"
#include "proto_pool.h"
#include "../mesh_store.h"
#include "../meshpunk_sync.h"   // SLog, sd_spi_take / sd_spi_release, meshpunk_set_clock, meshpunk_gps_last_fix
#include "../meshpunk_main.h"   // firmware_batt_mv
#include "../notify.h"
#include "../usb_manager.h"     // UsbFlashGuardIf
#include "../storage/sd_dev.h"  // sd_dev_fs

// ── The LoRa protocol slot ──────────────────────────────────────────────────
// The slot's description, the host API its protocols are handed and its
// built-in "none". The slot engine (proto_slot.cpp) selects, loads and runs
// the protocol; the LoRa chip is driven only through radio_hal.cpp.

static ProtoSlot* s_slot = nullptr;   // NULL until lora_slot_register()

// ── Host functions of this slot ─────────────────────────────────────────────

static bool host_radio_config(float freq_mhz, float bw_khz, uint8_t sf, uint8_t cr,
                              int8_t tx_dbm_radiated, bool crc,
                              uint8_t sync_word, uint16_t preamble_len) {
    RadioParams p;
    p.freq_mhz        = freq_mhz;
    p.bw_khz          = bw_khz;
    p.sf              = sf;
    p.cr              = cr;
    p.tx_dbm_radiated = tx_dbm_radiated;
    p.crc             = crc;
    p.sync_word       = sync_word;
    p.preamble_len    = preamble_len;
    return radio_hal_config(p);
}

static void host_store_channel_msg(const char* ch_name, int channel_idx,
                                   const char* from, const char* text,
                                   uint32_t timestamp, float snr, float rssi,
                                   uint8_t hops, bool direct) {
    mstore::append_channel_message(ch_name, channel_idx, from, text,
                                   timestamp, snr, rssi, hops, direct);
}

static void host_store_dm_msg(const char* peer, const char* from, const char* text,
                              uint32_t timestamp, float snr, float rssi,
                              uint8_t hops, bool direct) {
    mstore::append_dm_message(peer, from, text, timestamp, snr, rssi, hops, direct);
}

static void host_random_bytes(uint8_t* out, int len) {
    if (out && len > 0) esp_fill_random(out, (size_t)len);
}

static void host_log(const char* fmt, ...) {
    char buf[192];
    va_list ap; va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    SLog.printf("[PROTO] %s\n", buf);
}

// Mesh-derived time to the firmware clock authority (meshpunk_set_clock:
// a higher tier wins, an equal tier only moves forward, stale tiers decay).
// quality maps 1:1 onto the CLOCK_TIER_* table, capped at MANUAL.
static bool host_clock_suggest(uint32_t epoch, uint8_t quality) {
    if (quality > CLOCK_TIER_MANUAL) quality = CLOCK_TIER_MANUAL;
    return meshpunk_set_clock(quality, epoch, "protocol");
}

// The held protocol's data folder on the chosen mesh storage, VFS form.
// lora_selected() fills it before the protocol's init(); "" while the slot
// holds "none".
static char s_data_dir_vfs[128] = {0};
static const char* host_data_dir(void) { return s_data_dir_vfs; }

static void host_lua_bind(void* L, const char* name, ProtoLuaFn fn) {
    proto_slot_lua_bind(s_slot, L, name, fn);
}

// Not const: the engine writes host.abi before each init().
static LoraHostApi s_host_api = {
    {
        0,                      // abi: the engine writes the module's abi here
        host_log,
        proto_host_clock_now,
        proto_host_millis32,
        proto_host_delay_us,
        proto_lora_alloc,       // the LoRa block (proto_pool.h)
        proto_lora_free,
        notify_post,
        host_data_dir,
        host_lua_bind,
    },
    // Radio (radio_hal.cpp).
    host_radio_config,
    radio_hal_start_receive,
    radio_hal_poll_irq,
    radio_hal_read_packet,
    radio_hal_start_send,
    radio_hal_send_finished,
    radio_hal_last_rssi,
    radio_hal_last_snr,
    radio_hal_standby,
    radio_hal_sleep,
    radio_hal_time_on_air_ms,
    radio_hal_current_rssi,
    radio_hal_reset_agc,
    radio_hal_set_rx_boost,
    // Shared message store.
    host_store_channel_msg,
    host_store_dm_msg,
    mstore::unread_bump_channel,
    mstore::unread_bump_dm,
    notify_message_alert,
    host_random_bytes,
    rcap::frame,
    meshpunk_gps_last_fix,
    host_clock_suggest,
    firmware_batt_mv,
    // Radio: the chip, a retune, receive through a standby (radio_hal.cpp).
    radio_hal_chip_id,
    radio_hal_set_frequency,
    radio_hal_set_standby_rx,
    radio_hal_keep_oscillator,
    radio_hal_clear_irq,
};

// ── The built-in "none" ─────────────────────────────────────────────────────
// The device runs with the LoRa chip parked: a user choice in Settings > Lora,
// and what the slot holds whenever no protocol module runs. Every universal
// surface runs; protocol apps show their protocol notice. start() parks the
// chip. Every other function is NULL: the _lora_proto_* bindings return
// failures or empty results on NULL table members.
static bool none_start(void) {
    radio_hal_sleep();
    return true;
}

static const LoraProtoOps s_none = {
    {
        LORA_PROTO_ABI_VERSION, // abi
        "none",                 // id
        "No radio",             // name
        nullptr,                // needs
        nullptr,                // init
        none_start,             // start
        nullptr,                // loop
        nullptr,                // stop
        nullptr,                // flush
        nullptr,                // lua_open
        nullptr,                // lua_close
        nullptr,                // lua_tick
    },
    nullptr,                    // send_channel_text
    nullptr,                    // send_text
    nullptr,                    // get_peers
    nullptr,                    // get_config
    nullptr,                    // set_config
    nullptr,                    // prepare_sleep
    nullptr,                    // note_wake
};

static const ProtoOps* const s_builtins[] = { &s_none.ops, nullptr };

// ── The selected hook: data folder, store namespace, standby receive ────────
// Called by the engine with the id the slot is about to hold, before that
// protocol's init(). The chip keeps receiving through a standby until the
// protocol asks otherwise (radio_standby_rx). "meshcore" uses the store root
// as its data folder and the root namespace "", so its files are where
// MeshCore keeps them. Any other protocol gets <prefix>/<id>/ on the chosen
// mesh storage for its own files, and the namespace <id> for its messages
// and route folders: protocols never share conversation files.
static void lora_selected(const char* id) {
    radio_hal_set_standby_rx(true);
    if (strcmp(id, "none") == 0) {
        s_data_dir_vfs[0] = '\0';
        mstore::set_namespace("");
        return;
    }
    const char* mount = (mstore::storage() == &sd_dev_fs()) ? "/sd" : "/littlefs";
    if (strcmp(id, "meshcore") == 0) {
        snprintf(s_data_dir_vfs, sizeof(s_data_dir_vfs), "%s%s",
                 mount, mstore::prefix().c_str());
        mstore::set_namespace("");
    } else {
        char rel[96];
        snprintf(rel, sizeof(rel), "%s/%s", mstore::prefix().c_str(), id);
        if (mstore::storage()) mstore::storage()->mkdir(rel);
        snprintf(s_data_dir_vfs, sizeof(s_data_dir_vfs), "%s%s", mount, rel);
        mstore::set_namespace(id);
    }
    SLog.printf("[PROTO] data home: %s\n", s_data_dir_vfs);
}

// ── The stopped hook: the chip as a boot leaves it ──────────────────────────
// Called by the engine right after it stopped the slot's protocol. Whatever
// that protocol left set in the radio HAL does not reach the next one:
// standby (which ends a transmission and the board's front-end switching),
// receive boost off, the standby oscillator back to RC.
static void lora_stopped(void) {
    radio_hal_standby();
    radio_hal_set_rx_boost(false);
    radio_hal_keep_oscillator(false);
}

// ── The slot ────────────────────────────────────────────────────────────────

static const ProtoSlotDesc s_desc = {
    "lora",                     // slot
    "PROTO",                    // tag
    "LoRa",                     // label
    "radio off",                // off_text
    nullptr,                    // resume_fail_text
    "lora_protocol",            // pref_key
    "/meshpunk/lora_protos",    // dir
    ".loraproto",               // elf_suffix
    "loraproto_ops",            // export_sym
    LORA_PROTO_ABI_VERSION,     // abi_min
    LORA_PROTO_ABI_VERSION,     // abi_max
    &s_host_api,                // host_api
    s_builtins,                 // builtins
    "meshcore",                 // default_id
    false,                      // standby_stops: the protocol receives through a standby
    nullptr,                    // present
    lora_selected,              // selected
    true,                       // runs_unstarted
    false,                      // unlocked_startstop
    lora_stopped,               // stopped
    true,                       // own_block
    lora_forward_before_start,  // before_start (main.cpp: the firmware's settings
    lora_forward_after_start,   // after_start   a protocol is told through set_config)
    true,                       // lua_down: MeshCore registers its Lua names itself,
                                // not through lua_bind, so they go only with the state;
                                // and the block made with no session up borders the
                                // free space above it (proto_pool.h)
};

ProtoSlot* lora_slot_register(void) {
    s_slot = proto_slot_register(&s_desc);
    return s_slot;
}

ProtoSlot* lora_slot(void) { return s_slot; }

const LoraProtoOps* lora_slot_ops(void) {
    const ProtoOps* ops = s_slot ? proto_slot_ops(s_slot) : nullptr;
    return ops ? (const LoraProtoOps*)ops : &s_none;
}

// ── Offline protocol settings ───────────────────────────────────────────────
// Settings apps are never gated on the active protocol: an INACTIVE
// protocol's settings edit its files here, and the protocol re-validates
// every value at its next boot (each protocol's cfg loader range-checks on
// read: the ABI file convention). Files, on the chosen mesh storage under
// <prefix>/<id>/:
//   cfg     key=value lines               (keys are the protocol's own schema)
//   notify  <channel name> \t <mode>      ("notify_ch:<name>" keys; no entry
//                                          = mode 1, the shared default)
// The ACTIVE protocol is never edited this way: its RAM state overwrites the
// file at its next save; the _lora_proto_config_* bindings route by id.

static void offline_path(const char* id, bool notify_file, char* out, size_t out_sz) {
    snprintf(out, out_sz, "%s/%s/%s", mstore::prefix().c_str(), id,
             notify_file ? "notify" : "cfg");
}

// One line from an Arduino File (no fgets on FS::File). False at EOF with
// nothing read.
static bool offline_read_line(File& f, char* line, size_t line_sz) {
    size_t len = 0;
    bool any = false;
    while (f.available()) {
        char c = (char)f.read();
        any = true;
        if (c == '\n') break;
        if (c == '\r') continue;
        if (len < line_sz - 1) line[len++] = c;
    }
    line[len] = '\0';
    return any;
}

int lora_proto_offline_config_get(const char* id, const char* key,
                                  char* out, int out_sz) {
    if (!id || !id[0] || !key || !key[0] || !out || out_sz <= 0) return 0;
    FS* fs = mstore::storage();
    if (!fs) return 0;
    bool notify_file = (strncmp(key, "notify_ch:", 10) == 0);
    const char* want = notify_file ? key + 10 : key;
    if (!want[0]) return 0;

    char path[128];
    offline_path(id, notify_file, path, sizeof(path));
    bool is_sd = (fs == &sd_dev_fs());
    if (is_sd) sd_spi_take();

    int n = 0;
    File f = fs->open(path, "r");
    if (f) {
        char line[128];
        size_t want_len = strlen(want);
        while (offline_read_line(f, line, sizeof(line))) {
            char sep = notify_file ? '\t' : '=';
            char* p = strchr(line, sep);
            if (!p) continue;
            if ((size_t)(p - line) != want_len) continue;
            if (strncmp(line, want, want_len) != 0) continue;
            n = snprintf(out, out_sz, "%s", p + 1);
            if (n >= out_sz) n = out_sz - 1;
            break;
        }
        f.close();
    }
    if (is_sd) sd_spi_release();

    // No notify entry = the protocols' shared default mode.
    if (n == 0 && notify_file) n = snprintf(out, out_sz, "1");
    return n;
}

bool lora_proto_offline_config_set(const char* id, const char* key, const char* val) {
    if (!id || !id[0] || !key || !key[0] || !val) return false;
    FS* fs = mstore::storage();
    if (!fs) return false;
    // Line-format integrity; schema validation is the protocol's, at its load.
    if (strchr(key, '\n') || strchr(val, '\n') || strchr(val, '\r')) return false;
    bool notify_file = (strncmp(key, "notify_ch:", 10) == 0);
    const char* want = notify_file ? key + 10 : key;
    if (!want[0]) return false;
    if (notify_file) {
        // The notify FILE format only holds 0/1/2 by definition.
        if (val[0] < '0' || val[0] > '2' || val[1]) return false;
        if (strchr(want, '\t')) return false;
    } else {
        if (strchr(want, '=') || strchr(want, '\t')) return false;
    }

    char path[128];
    char tmp[136];
    offline_path(id, notify_file, path, sizeof(path));
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    bool is_sd = (fs == &sd_dev_fs());
    UsbFlashGuardIf _g(!is_sd);   // LittleFS backend: internal-flash write
    if (is_sd) sd_spi_take();

    // The protocol's folder exists before the write: settings can be written
    // before the protocol's first boot (mkdir on an existing dir is a
    // harmless false).
    {
        char dir[128];
        snprintf(dir, sizeof(dir), "%s/%s", mstore::prefix().c_str(), id);
        fs->mkdir(dir);
    }

    bool ok = false;
    File w = fs->open(tmp, "w", true);
    if (w) {
        // Keep every line except the key being replaced (unknown keys belong
        // to the protocol's schema and survive round-trips).
        File r = fs->open(path, "r");
        if (r) {
            char line[128];
            size_t want_len = strlen(want);
            char sep = notify_file ? '\t' : '=';
            while (offline_read_line(r, line, sizeof(line))) {
                if (!line[0]) continue;
                char* p = strchr(line, sep);
                if (p && (size_t)(p - line) == want_len &&
                    strncmp(line, want, want_len) == 0) continue;
                w.printf("%s\n", line);
            }
            r.close();
        }
        // notify mode 1 = the default = no entry (the protocols' own rule).
        if (notify_file) {
            if (val[0] != '1') w.printf("%s\t%s\n", want, val);
        } else {
            w.printf("%s=%s\n", want, val);
        }
        w.close();
        fs->remove(path);
        ok = fs->rename(tmp, path);
        if (!ok) fs->remove(tmp);
    }
    if (is_sd) sd_spi_release();
    if (ok) SLog.printf("[PROTO] offline config %s: %s=%s\n", id, key, val);
    return ok;
}
