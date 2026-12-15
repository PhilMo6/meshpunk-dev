#include "kbd_slots_tdisplay_p4.h"

#if defined(BOARD_TDISPLAY_P4)

#include <Arduino.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "kbd_proto_abi.h"
#include "kbd_chips_tdisplay_p4.h"   // present, transfers, lines, sleep
#include "../input/input_dev.h"      // input_dev_kbd_epoch
#include "proto_pool.h"
#include "../meshpunk_sync.h"   // SLog
#include "../notify.h"

// ── The keyboard radios' protocol slots ─────────────────────────────────────
// The three slots' descriptions and the host APIs their protocols are
// handed. The slot engine (proto_slot.cpp) selects, loads, runs and switches
// the protocols; the chips are driven only through kbd_chips_tdisplay_p4.cpp.
// No row has built-in protocols: "none" leaves a slot empty, and the row's
// selected hook puts its chip to sleep whenever the slot is left with
// "none".

static ProtoSlot* s_cc1101 = nullptr;
static ProtoSlot* s_nrf24  = nullptr;
static ProtoSlot* s_nfc    = nullptr;

// One console line, "[<tag>] " first.
static void tag_vlog(const char* tag, const char* fmt, va_list ap) {
    char buf[192];
    vsnprintf(buf, sizeof(buf), fmt, ap);
    SLog.printf("[%s] %s\n", tag, buf);
}

// ── Host functions of the CC1101 slot ───────────────────────────────────────
static void cc_log(const char* fmt, ...) {
    va_list ap; va_start(ap, fmt);
    tag_vlog("CC1101PROTO", fmt, ap);
    va_end(ap);
}

static const char* cc_data_dir(void) {
    return proto_slot_data_dir(s_cc1101);
}

static void cc_lua_bind(void* L, const char* name, ProtoLuaFn fn) {
    proto_slot_lua_bind(s_cc1101, L, name, fn);
}

// band_set: 315, 434, 868 and 915 set the filter switch for that band, 0
// returns its lines to inputs, another value is refused.
static bool cc_band_set(int mhz) {
    switch (mhz) {
    case 0:   return kbd_cc1101_band(KBD_CC1101_BAND_OFF);
    case 315: return kbd_cc1101_band(KBD_CC1101_BAND_315);
    case 434: return kbd_cc1101_band(KBD_CC1101_BAND_434);
    case 868:
    case 915: return kbd_cc1101_band(KBD_CC1101_BAND_868_915);
    default:  return false;
    }
}

// ── Host functions of the nRF24 slot ────────────────────────────────────────
static void nrf_log(const char* fmt, ...) {
    va_list ap; va_start(ap, fmt);
    tag_vlog("NRF24PROTO", fmt, ap);
    va_end(ap);
}

static const char* nrf_data_dir(void) {
    return proto_slot_data_dir(s_nrf24);
}

static void nrf_lua_bind(void* L, const char* name, ProtoLuaFn fn) {
    proto_slot_lua_bind(s_nrf24, L, name, fn);
}

// ── Host functions of the NFC slot ──────────────────────────────────────────
static void nfc_log(const char* fmt, ...) {
    va_list ap; va_start(ap, fmt);
    tag_vlog("NFCPROTO", fmt, ap);
    va_end(ap);
}

static const char* nfc_data_dir(void) {
    return proto_slot_data_dir(s_nfc);
}

static void nfc_lua_bind(void* L, const char* name, ProtoLuaFn fn) {
    proto_slot_lua_bind(s_nfc, L, name, fn);
}

// ── Host APIs ───────────────────────────────────────────────────────────────
// Not const: the engine writes host.abi before each init().
static Cc1101HostApi s_cc1101_host = {
    {
        0,                      // abi: the engine writes the module's abi here
        cc_log,
        proto_host_clock_now,
        proto_host_millis32,
        proto_host_delay_us,
        proto_pool_alloc,
        proto_pool_free,
        notify_post,
        cc_data_dir,
        cc_lua_bind,
    },
    kbd_cc1101_xfer,            // xfer
    kbd_cc1101_gdo_read,        // gdo_read
    cc_band_set,                // band_set
};

static Nrf24HostApi s_nrf24_host = {
    {
        0,                      // abi: the engine writes the module's abi here
        nrf_log,
        proto_host_clock_now,
        proto_host_millis32,
        proto_host_delay_us,
        proto_pool_alloc,
        proto_pool_free,
        notify_post,
        nrf_data_dir,
        nrf_lua_bind,
    },
    kbd_nrf24_xfer,             // xfer
    kbd_nrf24_ce_set,           // ce_set
    kbd_nrf24_irq_read,         // irq_read
};

static NfcHostApi s_nfc_host = {
    {
        0,                      // abi: the engine writes the module's abi here
        nfc_log,
        proto_host_clock_now,
        proto_host_millis32,
        proto_host_delay_us,
        proto_pool_alloc,
        proto_pool_free,
        notify_post,
        nfc_data_dir,
        nfc_lua_bind,
    },
    kbd_nfc_xfer,               // xfer
    kbd_nfc_irq_read,           // irq_read
};

// ── Selected and stopped hooks ──────────────────────────────────────────────
// The engine calls them with the mesh lock held. selected: with the id the
// slot is about to hold, before that protocol's init(), and with "none"
// whenever it leaves the slot empty (proto_slot.cpp hold_none). stopped:
// right after every stop() of the protocol the slot holds (a switch, a
// standby, a module run, power-off). "none" and every stop end in the seam's
// sleep step (for the CC1101 also its filter switch lines back to inputs),
// so a protocol's init() and start() find the chip asleep; another id leaves
// the chip as it is.

// The CC1101 asleep, its filter switch lines inputs again. IO1 / IO2 are
// driven only through this slot's band_set, which a protocol reaches only
// with the chip present.
static void cc_off(void) {
    kbd_cc1101_sleep();
    if (kbd_cc1101_present() && !kbd_cc1101_band(KBD_CC1101_BAND_OFF)) {
        SLog.println("[CC1101PROTO] filter switch lines not returned to "
                     "inputs (expander write failed)");
    }
}

static void cc_selected(const char* id) {
    if (strcmp(id, "none") == 0) cc_off();
}

static void nrf_selected(const char* id) {
    if (strcmp(id, "none") == 0) kbd_nrf24_sleep();
}

static void nfc_selected(const char* id) {
    if (strcmp(id, "none") == 0) kbd_nfc_sleep();
}

// ── The slots ───────────────────────────────────────────────────────────────

static const ProtoSlotDesc s_cc1101_desc = {
    "cc1101",                   // slot
    "CC1101PROTO",              // tag
    "CC1101",                   // label
    "CC1101 off",               // off_text
    // resume_fail_text
    "CC1101 did not come back after the game: select it again in Settings.",
    "cc1101_protocol",          // pref_key
    "/meshpunk/cc1101_protos",  // dir
    ".cc1101proto",             // elf_suffix
    "cc1101proto_ops",          // export_sym
    1,                          // abi_min
    CC1101_PROTO_ABI_VERSION,   // abi_max
    &s_cc1101_host,             // host_api
    nullptr,                    // builtins
    "none",                     // default_id
    true,                       // standby_stops
    kbd_cc1101_present,         // present
    cc_selected,                // selected
    false,                      // runs_unstarted
    false,                      // unlocked_startstop
    cc_off,                     // stopped
    false,                      // own_block
    nullptr,                    // before_start
    nullptr,                    // after_start
    false,                      // lua_down
};

static const ProtoSlotDesc s_nrf24_desc = {
    "nrf24",                    // slot
    "NRF24PROTO",               // tag
    "nRF24",                    // label
    "nRF24 off",                // off_text
    // resume_fail_text
    "nRF24 did not come back after the game: select it again in Settings.",
    "nrf24_protocol",           // pref_key
    "/meshpunk/nrf24_protos",   // dir
    ".nrf24proto",              // elf_suffix
    "nrf24proto_ops",           // export_sym
    1,                          // abi_min
    NRF24_PROTO_ABI_VERSION,    // abi_max
    &s_nrf24_host,              // host_api
    nullptr,                    // builtins
    "none",                     // default_id
    true,                       // standby_stops
    kbd_nrf24_present,          // present
    nrf_selected,               // selected
    false,                      // runs_unstarted
    false,                      // unlocked_startstop
    kbd_nrf24_sleep,            // stopped
    false,                      // own_block
    nullptr,                    // before_start
    nullptr,                    // after_start
    false,                      // lua_down
};

static const ProtoSlotDesc s_nfc_desc = {
    "nfc",                      // slot
    "NFCPROTO",                 // tag
    "NFC",                      // label
    "NFC off",                  // off_text
    // resume_fail_text
    "NFC did not come back after the game: select it again in Settings.",
    "nfc_protocol",             // pref_key
    "/meshpunk/nfc_protos",     // dir
    ".nfcproto",                // elf_suffix
    "nfcproto_ops",             // export_sym
    1,                          // abi_min
    NFC_PROTO_ABI_VERSION,      // abi_max
    &s_nfc_host,                // host_api
    nullptr,                    // builtins
    "none",                     // default_id
    true,                       // standby_stops
    kbd_nfc_present,            // present
    nfc_selected,               // selected
    false,                      // runs_unstarted
    false,                      // unlocked_startstop
    kbd_nfc_sleep,              // stopped
    false,                      // own_block
    nullptr,                    // before_start
    nullptr,                    // after_start
    false,                      // lua_down
};

void kbd_slots_register(void) {
    s_cc1101 = proto_slot_register(&s_cc1101_desc);
    s_nrf24  = proto_slot_register(&s_nrf24_desc);
    s_nfc    = proto_slot_register(&s_nfc_desc);
}

ProtoSlot* kbd_cc1101_slot(void) { return s_cc1101; }
ProtoSlot* kbd_nrf24_slot(void)  { return s_nrf24; }
ProtoSlot* kbd_nfc_slot(void)    { return s_nfc; }

// ── The keyboard leaving and coming back ─────────────────────────────

// The keyboard set-up count the chips were last probed at; 0: no keyboard.
static uint32_t s_dock_epoch = 0;
// A keyboard set-up seen and not probed yet, and the millis it was first
// seen at. The probe waits KBD_RADIO_SETTLE_MS from then: the set-up has
// just switched the T-MixRF's supply on, and the nRF24L01+ takes no command
// for 100 ms after power-on (product specification Table 16, Tpoweron).
static bool     s_dock_wait = false;
static uint32_t s_dock_wait_epoch = 0;
static uint32_t s_dock_wait_ms = 0;
#define KBD_RADIO_SETTLE_MS 300

void kbd_slots_dock_boot(void) {
    s_dock_epoch = input_dev_kbd_epoch();
}

void kbd_slots_dock_sync(void) {
    const uint32_t now = input_dev_kbd_epoch();
    if (now == s_dock_epoch && !s_dock_wait) return;
    ProtoSlot* const rows[3] = { s_cc1101, s_nrf24, s_nfc };
    if (s_dock_epoch != 0 && now != s_dock_epoch) {
        // The chips of the set-up that was probed are gone: not present
        // first, so the rows' sleep steps clock nothing into them.
        kbd_chips_lost();
        for (ProtoSlot* s : rows) {
            if (strcmp(proto_slot_active(s), "none") == 0) continue;
            const char* why = nullptr;
            if (!proto_slot_apply(s, "none", false, &why)) {
                SLog.printf("[KBDRF] the keyboard left: a slot kept its protocol (%s)\n", why ? why : "no reason given");
            }
        }
        SLog.println("[KBDRF] the keyboard left: its radio slots are empty");
        s_dock_epoch = 0;
    }
    if (now == 0) {
        s_dock_wait = false;
        return;
    }
    if (now == s_dock_epoch) {
        s_dock_wait = false;
        return;
    }
    if (!s_dock_wait || s_dock_wait_epoch != now) {
        s_dock_wait = true;
        s_dock_wait_epoch = now;
        s_dock_wait_ms = millis();
        return;
    }
    if ((uint32_t)(millis() - s_dock_wait_ms) < KBD_RADIO_SETTLE_MS) return;
    s_dock_wait = false;
    s_dock_epoch = now;
    kbd_chips_probe();
    for (ProtoSlot* s : rows) {
        const char* saved = proto_slot_saved(s);
        if (strcmp(saved, "none") == 0) continue;
        const char* why = nullptr;
        if (!proto_slot_apply(s, saved, false, &why)) {
            char note[112];
            snprintf(note, sizeof(note), "Keyboard radio protocol '%s' did not start after the keyboard came back: %s",
                     saved, why ? why : "no reason given");
            SLog.printf("[KBDRF] %s\n", note);
            notify_post(note);
        }
    }
}

#endif // BOARD_TDISPLAY_P4
