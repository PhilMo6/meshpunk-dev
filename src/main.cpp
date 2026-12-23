#include "boards/board_pins.h"
#include <Arduino.h>
#include <HTTPClient.h>
#include <LittleFS.h>
#include <SPI.h>
#include "storage/sd_dev.h"
#include <Ticker.h> // Include ticker for LVGL timing
#include <WiFi.h>          // WiFiClient (the download and tile streams)
#include <errno.h>         // a failed download write reports its errno
#include <Wire.h>
#include <esp_heap_caps.h> // DMA-capable buffer allocation for LVGL
#include <freertos/FreeRTOS.h>
#include <freertos/idf_additions.h> // xQueueCreateWithCaps, xSemaphoreCreateMutexWithCaps
#include <esp_sleep.h>     // standby light sleep (standby_run)
#include <driver/gpio.h>   // gpio_wakeup_enable for the standby wake pins
#include <driver/rtc_io.h> // RTC-domain pull for the standby ext0 wake pin
#include <mbedtls/platform.h> // runtime override of mbedTLS allocator (TLS -> PSRAM)
#include "multi_heap.h" // ESP-IDF arena allocator for the Lua PSRAM arena
#include <lvgl.h>
#include "lv_mem_psram.h"  // LVGL's small-block pool
#include "heap_fit.h"      // HEAP_FIT: the tile worker's stack, the serial receive ring
#include "theme/lv_theme_meshpunk.h"
#include "emoji_font.h"
#include "theme_font.h"
#include "audio/audio_dev.h"
#include "display/display_dev.h"
#include "display/screen_out.h"
#include "gps/gps_dev.h"
#include "input/input_dev.h"
#include "input/input_ui.h"
#include "input/input_pointer.h"
#include "input/input_zones.h"
#include "input/punk_keyboard.h"
#include "power/power_dev.h"
#include "power/battery.h"
#include "rtc/rtc_dev.h"
#include "screenshot.h"
#include "meshpunk_sync.h"
#include "Audio.h"
#include "sound.h"
#include "notify.h"
#include "version.h"
#include "mesh_store.h"           // mstore:: (shared message/contact store)
#include "radio/radio_capture.h"  // rcap:: + PktCapture (Packets monitor)
#include "elf_host.h"
#include "meshpunk_fs.h"
#include "meshpunk_main.h"        // what this file provides to the others
#include "fs_bridge.h"
#include "img_bridge.h"
#include "usb_manager.h"
#include "usb_fs.h"
#include "ota_update.h"
#include "lua_net.h"
#include "ethernet.h"   // wired port (T-Display P4) + net_is_up
#include "audio/mic_lua.h"   // microphone bindings + session close (mic_dev.h underneath)
#include "usb_mic.h"         // usbmic_supported: _device_caps().mic = "usb"
#include "camera/cam_dev.h"  // camera: boot probe + kind (per-board hardware layer)
#include "camera/cam_lua.h"  // camera bindings + session close and standby
#include "plugin/plugin.h"           // plugin loader + bindings
#include "plugin/plugin_abi.h"       // PLUGIN_ABI_VERSION for _device_caps().plugin
#include "tdeck_link.h"

// Radio + MeshCore helper classes (the protocol itself lives in the meshcore
// package; the submodule stays for these support types)
#include "boards/punk_board.h"
#include <helpers/radiolib/CustomSX1262.h>   // RADIO_CLASS (build flag) resolves to this
#include "radio/punk_polled_radio.h"
#include "radio/radio_hal.h"
#include "radio/lora_slot.h"
#include "radio/proto_pool.h"
#include "radio/proto_slot.h"
#include "radio/ble_slot.h"
#include "radio/ble_transport.h"
#include "radio/wifi_radio.h"     // the WiFi seam: keep-awake for the download
#include "radio/wifi_slot.h"
#include "radio/wifi_station.h"   // boot pieces, bindings, saved-network file names
#if defined(BOARD_TDISPLAY_P4)
#include "radio/kbd_chips_tdisplay_p4.h"   // the keyboard's radio chips: boot probe
#include "radio/kbd_slots_tdisplay_p4.h"   // their protocol slots
#endif
#include "net_boot.h"             // net_boot_crypto_residents
#include <esp_system.h>   // esp_reset_reason (the [BOOT] reset-reason line)
#include "panic_record.h" // the last panic's place (the [BOOT] panic-record line)
#include <Mesh.h>         // mesh::Utils (pkt_poll hex), MAX_PATH/HASH sizes
#include <helpers/ArduinoHelpers.h>   // VolatileRTCClock
#include <RTClib.h>
#include <RadioLib.h>
#include <TinyGPSPlus.h>
#include <new>

// GPS time sync (defined below). gps_sync_poll(), gps_sync_is_done() and
// gps_sync_restart() are declared in meshpunk_main.h: meshpunk_tasks.cpp's
// gps_task drives them from Core 1.
static void gps_sync_begin();


#include <esp_random.h>

extern "C" {
#include <lua.h>
#include <lualib.h>
#include <luavgl.h>

// Streaming Lua chunk reader: feeds an open file to lua_load() in fixed 512-byte
// blocks so we never hold an entire source file in one contiguous RAM buffer.
// (Used by both luaL_loadfilex below and the require() searcher.) Slurping the
// whole file into one malloc'd buffer was ~169KB for the Map app; freed after
// compile, but in a post-meshprint heap that hole couldn't coalesce and became
// the contiguous-block "wall" that starved Doom's zone after a Map session.
struct LuaFileChunkReader {
  fs::File file;
  char buf[512];
};

static const char *lua_file_chunk_reader(lua_State *L, void *ud, size_t *size) {
  (void)L;
  LuaFileChunkReader *st = (LuaFileChunkReader *)ud;
  size_t n = st->file.read((uint8_t *)st->buf, sizeof(st->buf));
  if (n == 0) {
    *size = 0;
    return NULL;
  }
  *size = n;
  return st->buf;
}

int luaL_loadfilex(lua_State *L, const char *filename, const char *mode) {
    LuaFileChunkReader rdr;
    rdr.file = LittleFS.open(filename, "r");
    if (!rdr.file || rdr.file.isDirectory()) {
      if (rdr.file) rdr.file.close();
      lua_pushfstring(L, "cannot open %s", filename);
      return LUA_ERRFILE;
    }
    // Stream to lua_load() in 512-byte blocks (no whole-file buffer). `mode` is
    // passed through; the require() searcher does the same lua_load call.
    int status = lua_load(L, lua_file_chunk_reader, &rdr, filename, mode);
    rdr.file.close();
    return status;
  }
}

// LodePNGState (decoder.color_convert) and LodePNGColorMode are needed to
// decode to the PNG's own colour format; NO_COMPILE_CPP keeps the header's
// std::vector API out of the extern "C" block it wraps everything in.
#define LODEPNG_NO_COMPILE_CPP
#include "../lib/lvgl/src/libs/lodepng/lodepng.h"

// Radio
RADIO_CLASS radio = new Module(PIN_LORA_CS, PIN_LORA_DIO1, PIN_LORA_RST, PIN_LORA_BUSY);

#if defined(BOARD_HELTEC_V4)
#include "boards/punk_heltec_board.h"
PunkHeltecBoard board;   // FEM TX/RX switching + Heltec battery circuit
#elif defined(BOARD_WIO_L2)
#include "boards/punk_wio_l2_board.h"
PunkWioL2Board board;    // battery through the power backend (ADS1115)
#elif defined(BOARD_TDECK)
#include "boards/punk_tdeck_board.h"
PunkTDeckBoard board;    // battery through the power backend (ADC divider)
#else
PunkBoard board;
#endif
// mesh::Radio over the polled HAL — one chip access path for every protocol
// (the ISR-era PunkSX1262Wrapper is retired; see radio/punk_polled_radio.h).
PunkPolledRadio radio_driver;

// Board battery reading for LoRa protocol modules (LoraHostApi batt_mv):
// battery.h's last reading (the mesh task calls it; the loop task reads the
// board).
uint16_t firmware_batt_mv() { return battery_mv(); }

// TX power is RADIATED dBm everywhere in the UI and prefs; boards with a PA
// front-end map it to the chip's own output inside the radio HAL.
VolatileRTCClock* host_rtc = nullptr;   // host-owned device clock

// One-shot GPS time sync: poll in loop() until first fix, then stop.
// The UART itself lives in the GPS transport backend (gps/gps_dev.h); the
// clock-authority tiers, sky detector and cadence below are device-neutral.
static TinyGPSPlus gps_tinygps;
// Satellites-in-view via GSV field 3 per talker (the built-in `satellites`
// field is GGA sats-USED — zero until a fix exists, useless as a sky signal).
// NOTE: gps_sync_restart() placement-news gps_tinygps, which wipes custom
// registrations — each restart must re-begin() these.
static TinyGPSCustom gps_gsv_inview_gp;
static TinyGPSCustom gps_gsv_inview_ga;
static TinyGPSCustom gps_gsv_inview_gb;
static uint16_t gps_inview_val[3] = {0, 0, 0};
static uint32_t gps_inview_ms[3]  = {0, 0, 0};
static uint32_t gps_sky_ok_ms = 0;          // last time >=4 sats were in view
// Best position candidate this cycle (for the HDOP gate's best-effort path)
static bool   gps_have_cand = false;
static double gps_cand_lat = 0.0, gps_cand_lng = 0.0;
static float  gps_cand_hdop = 99.0f;
static bool gps_sync_done = false;
static uint32_t gps_sync_start_ms = 0;
static uint32_t gps_last_stats_ms = 0;
static uint32_t gps_last_chars = 0;
static uint32_t gps_fix_acquired_ms = 0;    // when the time fix was captured (location hunt starts here)
static const uint32_t GPS_SYNC_TIMEOUT_MS = 600000;   // 10 min cold-start budget
static const uint32_t GPS_STATS_INTERVAL_MS = 5000;   // print status every 5s
static const uint32_t GPS_POST_FIX_MS = 2000;         // grace after a location fix to collect sat count
// Location-hunt budget after the time fix. RMC time alone can come from the
// module's free-running clock with zero satellites tracked (status V), so the
// receiver needs real airtime to acquire a position. (No standby command is
// sent at cycle end: hw-verified 2026-07-13 that this module rejects every
// known standby dialect and the receiver is rail-powered — it never sleeps.)
static const uint32_t GPS_LOC_HUNT_MANUAL_MS = 120000; // boot / user-triggered sync
static const uint32_t GPS_LOC_HUNT_AUTO_MS   = 60000;  // background cycle
// Sky detector: with <4 satellites in view a position fix is impossible.
// Abort hunts early instead of burning the full budget indoors.
static const uint32_t GPS_NO_SKY_LOC_ABORT_MS  = 20000;  // during location hunt
static const uint32_t GPS_NO_SKY_TIME_ABORT_MS = 60000;  // during time hunt (time is mesh-critical, longer leash)
static const float    GPS_HDOP_ACCEPT = 5.0f;  // accept a fix outright below this

// Timezone state — "auto" uses longitude-from-GPS; otherwise a fixed offset in minutes.
static bool    gps_location_valid_at_fix = false;
static double  gps_lng_at_fix = 0.0;
static double  gps_lat_at_fix = 0.0;
static bool    gps_time_fix_valid = false;   // true if last cycle got a time fix (not timeout)
static bool    gps_manual_time_override = false;  // informational for the Settings UI; gating lives in the clock tiers
static uint32_t gps_sats_at_fix = 0;
static uint32_t gps_hdop_at_fix = 0;        // HDOP * 100 (TinyGPSPlus integer representation)
static uint32_t gps_loc_hunt_ms = GPS_LOC_HUNT_MANUAL_MS; // this cycle's hunt budget
static bool     gps_loc_fixed_this_cycle = false;  // location fix landed THIS cycle
static uint32_t gps_loc_fix_ms = 0;                // when it landed (for sat-count grace)
static bool     gps_no_sky_this_cycle = false;     // cycle ended via the sky detector
static uint8_t  gps_fail_streak = 0;               // consecutive cycles without a location fix

// ── Clock authority tiers (see meshpunk_sync.h for the tier table) ─────────
// State is guarded by MESH_LOCK inside meshpunk_set_clock(); everything else
// only reads it for logging.
static int8_t   clock_cur_tier    = -1;    // -1 = clock never tier-set this boot
static uint32_t clock_tier_set_ms = 0;
static const uint32_t CLOCK_TIER_DECAY_MS = 12UL * 3600UL * 1000UL;
static const uint32_t CLOCK_EPOCH_FLOOR   = 1704067200UL;  // 2024-01-01: anything earlier is garbage

// The tier in force: the tier that set the clock, one step lower for every
// 12 h since. A manual time does not decay: it holds until
// _rtc_manual_override_clear (Settings > Meshpunk, "Use GPS") or a restart.
static int8_t clock_effective_tier() {
  if (clock_cur_tier < 0) return -1;
  if (clock_cur_tier >= CLOCK_TIER_MANUAL) return clock_cur_tier;
  uint32_t steps = (millis() - clock_tier_set_ms) / CLOCK_TIER_DECAY_MS;
  if (steps > 4) steps = 4;
  int8_t eff = clock_cur_tier - (int8_t)steps;
  return eff < 0 ? 0 : eff;
}

bool meshpunk_set_clock(uint8_t tier, uint32_t epoch, const char* src) {
  if (!host_rtc) return false;   // clock is host-owned; works under any protocol
  if (epoch < CLOCK_EPOCH_FLOOR) {
    SLog.printf("[CLOCK] %s tier%u REJECTED: implausible epoch %u\n", src, tier, (unsigned)epoch);
    return false;
  }

  MESH_LOCK();
  uint32_t cur = host_rtc->getCurrentTime();
  int8_t eff = clock_effective_tier();
  bool accept;

  if ((int8_t)tier > eff) {
    accept = true;
    // Seeds are stale by definition: never move an already-plausible clock
    // backwards (covers the contacts-bootstrap value that lands pre-tier).
    if (tier == CLOCK_TIER_SEED && cur >= CLOCK_EPOCH_FLOOR && epoch <= cur) accept = false;
  } else if ((int8_t)tier == eff) {
    // GPS time (V-time and fix) and a manual set re-apply freely, in either
    // direction: the clock follows them, whatever time it holds. Phone time
    // and seeds only move it forward, with a small slack.
    accept = (tier == CLOCK_TIER_VTIME) || (tier >= CLOCK_TIER_GPSFIX) || (epoch + 5 >= cur);
  } else {
    accept = false;
  }

  if (accept) {
    host_rtc->setCurrentTime(epoch);
    clock_cur_tier = (int8_t)tier;
    clock_tier_set_ms = millis();
  }
  MESH_UNLOCK();

  SLog.printf("[CLOCK] %s tier%u %s %u (delta %+lds, eff tier was %d)\n",
              src, tier, accept ? "set" : "REJECTED", (unsigned)epoch,
              (long)((int64_t)epoch - (int64_t)cur), (int)eff);
  // A board with a clock chip keeps it at the phone-or-better time; the
  // next boot's rtc-seed starts from it (rtc_dev.h; no chip = no-op).
  if (accept && tier >= CLOCK_TIER_PHONE) rtc_dev_write(epoch);
  return accept;
}
static bool    tz_is_auto = true;
static int32_t tz_manual_minutes = 0;
static String  tz_setting_str = "auto";
static bool    dst_enabled = false;

// Firmware-level preferences (unified in /firmware_prefs)
bool   use_sd_pref = true;   // also read by the WiFi station (meshpunk_main.h)
static String clock_fmt_str = "12";
bool   ble_bond_clear_pref = false;
// Newest messages the companion sync serves per conversation file (0 = all).
static uint16_t ble_sync_max_per_channel = 100;
static bool   eth_enabled_pref  = false;   // wired Ethernet on boards with a port (ethernet.h); off until Settings > WiFi turns it on

// ── Audio ─────────────────────────────────────────────────────────────────
static Audio*    audio = nullptr;          // ESP32-audioI2S player, created in setup()

// ── Keyboard Backlight ─────────────────────────────────────────────────────
static uint8_t kbd_brightness = 200;  // 0–255, persisted

// ── Display Backlight ──────────────────────────────────────────────────────
static uint8_t display_brightness = 16;  // 0–16, persisted
// Display orientation: 0–3 quarter turns from the board's native landscape
// (display_dev.h), persisted. Applied once before LVGL is created; a change
// from Settings takes effect on restart.
static uint8_t display_orientation = 0;

// ── Inactivity Timeouts ───────────────────────────────────────────────────
static uint16_t screen_timeout_secs  = 60;  // 0 = never, persisted
static uint16_t kbd_timeout_secs     = 55;  // 0 = never, persisted
static uint16_t msg_retain_days      = 30;  // days of message/routing history (0 = unlimited)
// SD card wear protection (mesh_store.h wear_*): the saved choice, which the
// store applies at boot, and the flush time for messages and contacts.
static bool     sd_wear_pref         = false;
static uint16_t sd_wear_mins         = 10;  // 1..60

static uint32_t last_activity_ms     = 0;
static bool     screen_timed_out     = false;
static bool     kbd_timed_out        = false;

// ── Power menu requests ───────────────────────────────────────────────────
// Set by the _system_poweroff/_system_standby bindings, handled at the top
// of loop() so the action runs on a clean Core-0 stack after the Lua caller
// has returned and painted its farewell. Handlers: system_shutdown() /
// standby_run(), defined above loop().
static volatile bool s_poweroff_request = false;
static volatile bool s_standby_request  = false;

// ── Notification Preferences ─────────────────────────────────────────────
static bool     standby_heartbeat    = true;   // periodic kbd glow in standby
                                               // (device setting)
static uint16_t standby_heartbeat_secs = 30;   // min seconds between glows
static bool     auto_standby         = false;  // enter standby on idle timeout
static uint16_t auto_standby_mins    = 15;     // idle minutes before auto standby
                                               // (15/30/60, device setting)
static bool     notify_kbd_enabled   = true;   // keyboard blink on DM / @mention
static bool     notify_sound_enabled = true;   // melody on DM / @mention

// Accessors for notify.cpp (the C-side alert path) — these globals are
// file-static, and the alert fires from the mesh task, so it reads the live
// values through here rather than snapshotting them.
bool    firmware_notify_kbd_enabled()   { return notify_kbd_enabled; }
bool    firmware_notify_sound_enabled() { return notify_sound_enabled; }
uint8_t firmware_kbd_brightness()       { return kbd_brightness; }
bool    firmware_kbd_timed_out()        { return kbd_timed_out; }

// Timestamp source for notify_post record stamps — the same RTC the _rtc_time
// binding reads (our clock authority; a sender's timestamp is never used).
uint32_t firmware_rtc_epoch() {
  return host_rtc ? host_rtc->getCurrentTime() : 0;
}

// ── Topbar Preferences ─────────────────────────────────────────────
static bool     topbar_transparant = false;   // can you see the background though the topbar

// ── Theme Preferences ─────────────────────────────────────────────
static bool     theme_focus_solid  = false;   // selection highlight: false=translucent fill, true=opaque
static bool     theme_focus_darken = false;   // selection tint: false=brighten, true=darken

static int32_t tz_auto_offset_minutes() {
  if (!gps_location_valid_at_fix) return 0;
  // 1° longitude = 4 minutes of solar time.
  int32_t m = (int32_t)lround(gps_lng_at_fix * 4.0);
  if (m < -14 * 60) m = -14 * 60;
  if (m >  14 * 60) m =  14 * 60;
  // Round to nearest whole hour. Longitude is a rough proxy for civil time zones,
  // and the overwhelming majority of zones sit on hour boundaries — finer rounding
  // (e.g. 15 min) produces offsets like -8:15 for locations that are really -8:00.
  m = (int32_t)lround((double)m / 60.0) * 60;
  return m;
}

static int32_t tz_effective_offset_minutes() {
  int32_t base = tz_is_auto ? tz_auto_offset_minutes() : tz_manual_minutes;
  return base + (dst_enabled ? 60 : 0);
}

// Same offset for other translation units (screenshot.cpp names its files in
// local time, so a shot taken at 3pm does not read as 22:00).
int32_t firmware_tz_offset_minutes() { return tz_effective_offset_minutes(); }

// Selected UI theme id (a folder name under /lua/themes; see lib/theme). Empty
// means "use the default theme". The palette + background it maps to live in
// Lua; only this id is persisted here.
static String theme_pref_str = "";

// User-default runtime fonts per role ("" = the bundled Noto Sans). Set from
// Settings > Fonts; a theme's own set_font overrides these while active.
static String font_ui_pref = "";
static String font_text_pref = "";

// A Print that only counts: the length a text has.
struct CountingPrint : public Print {
  size_t n = 0;
  size_t write(uint8_t) override { n++; return 1; }
  size_t write(const uint8_t*, size_t len) override { n += len; return len; }
};

// This chip's number: the last four bytes of its MAC address.
static uint32_t chip_number() { return (uint32_t)(ESP.getEfuseMac() >> 16); }

// The settings file's text: one key=value line per setting.
static void print_firmware_prefs(Print& f) {
  f.printf("use_sd=%d\n", use_sd_pref ? 1 : 0);
  f.printf("tz=%s\n", tz_setting_str.c_str());
  f.printf("clock_fmt=%s\n", clock_fmt_str.c_str());
  f.printf("dst=%d\n", dst_enabled ? 1 : 0);
  f.printf("sound_vol=%d\n",   sound_get_volume());
  f.printf("sound_muted=%d\n", sound_get_muted() ? 1 : 0);
  f.printf("usb_audio=%d\n",   usb_audio_pref_get() ? 1 : 0);
  f.printf("usb_speaker=%d\n", usb_speaker_pref_get() ? 1 : 0);
  f.printf("kbd_bright=%d\n", kbd_brightness);
  f.printf("disp_bright=%d\n", display_brightness);
  f.printf("disp_orient=%d\n", display_orientation);
  f.printf("screen_timeout=%d\n", screen_timeout_secs);
  f.printf("kbd_timeout=%d\n", kbd_timeout_secs);
  f.printf("msg_retain_days=%d\n", msg_retain_days);
  f.printf("sd_wear=%d\n", sd_wear_pref ? 1 : 0);
  f.printf("sd_wear_mins=%d\n", sd_wear_mins);
  f.printf("standby_heartbeat=%d\n", standby_heartbeat ? 1 : 0);
  f.printf("standby_heartbeat_secs=%d\n", standby_heartbeat_secs);
  f.printf("auto_standby=%d\n", auto_standby ? 1 : 0);
  f.printf("auto_standby_mins=%d\n", auto_standby_mins);
  {
    int warn = 0, off = 0;
    battery_limits(&warn, &off);
    f.printf("batt_limits=%d,%d\n", warn, off);
  }
  // The battery reading a cable holds, on a board that learns it (power_dev.h),
  // with the chip's number: a card moved to another board brings its copy of
  // these settings along.
  if (power_dev_cable_level())
    f.printf("cable_mv=%u,%08X\n", (unsigned)power_dev_cable_level(), (unsigned)chip_number());
  f.printf("notify_kbd=%d\n", notify_kbd_enabled ? 1 : 0);
  f.printf("notify_sound=%d\n", notify_sound_enabled ? 1 : 0);
  // Each protocol slot's saved choice, under the slot's pref_key.
  for (int i = 0; i < proto_slot_count(); i++) {
    ProtoSlot* ps = proto_slot_at(i);
    const ProtoSlotDesc* pd = proto_slot_desc(ps);
    if (pd && pd->pref_key)
      f.printf("%s=%s\n", pd->pref_key, proto_slot_saved(ps));
  }
  f.printf("ble_bond_clear=%d\n", ble_bond_clear_pref ? 1 : 0);
  f.printf("ble_sync_max=%d\n", ble_sync_max_per_channel);
  f.printf("eth_enabled=%d\n", eth_enabled_pref ? 1 : 0);
  f.printf("antenna=%s\n", radio_hal_antenna_external() ? "external" : "internal");
  f.printf("ota_channel=%s\n", ota_channel_requested());
  f.printf("trackball_sens=%d\n", input_ui_trackball_sens_get());
  f.printf("trackball_roll=%d\n", input_ui_trackball_roll_get());
  f.printf("trackball_mode=%d\n", input_ui_trackball_mode_get());
  f.printf("cursor_speed=%d\n", input_ui_cursor_speed_get());
  f.printf("sym_toggle=%d\n", input_ui_sym_toggle_get() ? 1 : 0);
  f.printf("alt_toggle=%d\n", input_ui_alt_toggle_get() ? 1 : 0);
  f.printf("kb_legacy=%d\n", input_dev_kbd_legacy_get() ? 1 : 0);
  f.printf("theme=%s\n", theme_pref_str.c_str());
  f.printf("font_ui=%s\n", font_ui_pref.c_str());
  f.printf("font_text=%s\n", font_text_pref.c_str());
  f.printf("topbar_transparant=%d\n", topbar_transparant ? 1 : 0);
  f.printf("sel_solid=%d\n", theme_focus_solid ? 1 : 0);
  f.printf("sel_darken=%d\n", theme_focus_darken ? 1 : 0);
}

// Writes the settings file at path and checks it: the file's size must be
// the length of the text (counted first); a full or failing drive leaves it
// shorter. False = no complete file at path (logged).
static bool write_firmware_prefs(fs::FS& fs, const char* path) {
  CountingPrint want;
  print_firmware_prefs(want);
  File f = fs.open(path, "w", true);
  if (!f) { SLog.printf("[FW_PREFS] cannot write %s\n", path); return false; }
  print_firmware_prefs(f);
  f.close();
  File chk = fs.open(path, "r");
  size_t got = chk ? chk.size() : 0;
  if (chk) chk.close();
  if (got != want.n) {
    SLog.printf("[FW_PREFS] %s is incomplete: %u of %u bytes\n", path,
                (unsigned)got, (unsigned)want.n);
    return false;
  }
  SLog.printf("[FW_PREFS] saved to %s (%u bytes)\n", path, (unsigned)got);
  return true;
}

static void firmware_prefs_save() {
  // Written atomically (tmp + rename; littlefs rename replaces the target in
  // one commit), and only a complete temp file is renamed: neither a crash
  // or reset mid-write nor a write a full drive cut short leaves a truncated
  // /firmware_prefs (a truncated file reads as defaults for every setting it
  // lost).
  if (!write_firmware_prefs(LittleFS, "/firmware_prefs.tmp")) {
    LittleFS.remove("/firmware_prefs.tmp");
    SLog.println("[FW_PREFS] settings NOT saved: /firmware_prefs kept as it was");
  } else if (!LittleFS.rename("/firmware_prefs.tmp", "/firmware_prefs")) {
    SLog.println("[FW_PREFS] rename failed — prefs NOT updated");
  }
  // The card's copy is written in place; write_firmware_prefs() logs an
  // incomplete one.
  if (sd_mounted && use_sd_pref) {
    sd_spi_take();
    write_firmware_prefs(sd_dev_fs(), "/meshpunk/firmware_prefs");
    sd_spi_release();
  }
}

static void firmware_prefs_load() {
  File f = LittleFS.open("/firmware_prefs", "r");
  if (!f) {
    SLog.println("[FW_PREFS] no /firmware_prefs, using defaults");
    return;
  }
  char line[128];
  while (f.available()) {
    int len = 0;
    while (f.available() && len < (int)sizeof(line) - 1) {
      char ch = f.read();
      if (ch == '\n' || ch == '\r') break;
      line[len++] = ch;
    }
    line[len] = '\0';
    if (len == 0) continue;

    char *eq = strchr(line, '=');
    if (!eq) continue;
    *eq = '\0';
    const char *key = line;
    const char *val = eq + 1;

    if (strcmp(key, "use_sd") == 0) {
      use_sd_pref = (atoi(val) == 1);
    } else if (strcmp(key, "tz") == 0) {
      String s(val);
      s.trim();
      if (s.length() == 0 || s.equalsIgnoreCase("auto")) {
        tz_is_auto = true; tz_setting_str = "auto";
      } else {
        tz_manual_minutes = (int32_t)s.toInt();
        tz_is_auto = false;
        tz_setting_str = String(tz_manual_minutes);
      }
    } else if (strcmp(key, "clock_fmt") == 0) {
      clock_fmt_str = (strcmp(val, "12") == 0) ? "12" : "24";
    } else if (strcmp(key, "dst") == 0) {
      dst_enabled = (atoi(val) == 1);
    } else if (strcmp(key, "sound_vol") == 0) {
      int v = atoi(val);
      if (v >= 0 && v <= 21) sound_set_volume((uint8_t)v);
    } else if (strcmp(key, "sound_muted") == 0) {
      sound_set_muted(atoi(val) == 1);
    } else if (strcmp(key, "usb_audio") == 0) {
      usb_audio_pref_set(atoi(val) == 1);
    } else if (strcmp(key, "usb_speaker") == 0) {
      usb_speaker_pref_set(atoi(val) == 1);
    } else if (strcmp(key, "kbd_bright") == 0) {
      int v = atoi(val);
      if (v >= 0 && v <= 255) kbd_brightness = (uint8_t)v;
    } else if (strcmp(key, "disp_bright") == 0) {
      int v = atoi(val);
      if (v >= 0 && v <= 16) display_brightness = (uint8_t)v;
    } else if (strcmp(key, "disp_orient") == 0) {
      int v = atoi(val);
      if (v >= 0 && v <= 3) display_orientation = (uint8_t)v;
    } else if (strcmp(key, "screen_timeout") == 0) {
      int v = atoi(val);
      if (v >= 0 && v <= 65535) screen_timeout_secs = (uint16_t)v;
    } else if (strcmp(key, "msg_retain_days") == 0) {
      int v = atoi(val);
      if (v >= 0 && v <= 3650) msg_retain_days = (uint16_t)v;
    } else if (strcmp(key, "sd_wear") == 0) {
      sd_wear_pref = (atoi(val) == 1);
    } else if (strcmp(key, "sd_wear_mins") == 0) {
      int v = atoi(val);
      if (v >= 1 && v <= 60) sd_wear_mins = (uint16_t)v;
    } else if (strcmp(key, "kbd_timeout") == 0) {
      int v = atoi(val);
      if (v >= 0 && v <= 65535) kbd_timeout_secs = (uint16_t)v;
    } else if (strcmp(key, "standby_heartbeat") == 0) {
      standby_heartbeat = (atoi(val) == 1);
    } else if (strcmp(key, "standby_heartbeat_secs") == 0) {
      int v = atoi(val);
      if (v >= 5 && v <= 600) standby_heartbeat_secs = (uint16_t)v;
    } else if (strcmp(key, "auto_standby") == 0) {
      auto_standby = (atoi(val) == 1);
    } else if (strcmp(key, "auto_standby_mins") == 0) {
      int v = atoi(val);
      if (v >= 1 && v <= 600) auto_standby_mins = (uint16_t)v;
    } else if (strcmp(key, "batt_limits") == 0) {
      int warn = 0, off = 0;
      const char* why = sscanf(val, "%d,%d", &warn, &off) == 2
                        ? battery_set_limits(warn, off) : "not two numbers";
      if (why) SLog.printf("[PREFS] batt_limits=%s ignored: %s\n", val, why);
    } else if (strcmp(key, "cable_mv") == 0) {
      unsigned mv = 0, chip = 0;
      if (sscanf(val, "%u,%x", &mv, &chip) == 2 && chip == chip_number())
        power_dev_cable_level_set((uint16_t)mv);
      else
        SLog.printf("[PREFS] cable_mv=%s ignored: another board's\n", val);
    } else if (strcmp(key, "notify_kbd") == 0) {
      notify_kbd_enabled = (atoi(val) == 1);
    } else if (strcmp(key, "notify_sound") == 0) {
      notify_sound_enabled = (atoi(val) == 1);
    } else if (ProtoSlot* ps = proto_slot_by_pref_key(key)) {
      // A protocol slot's saved choice under the slot's pref_key
      // (lora_protocol=, wifi_protocol=, ble_protocol=).
      proto_slot_set_saved(ps, val);
    } else if (strcmp(key, "ble_enabled") == 0) {
      // On/off key of older settings files: maps onto the BLE slot; a later
      // ble_protocol= line wins. The next save writes it as ble_protocol=.
      proto_slot_set_saved(ble_slot(), atoi(val) == 1 ? "meshcore_companion" : "none");
    } else if (strcmp(key, "ble_bond_clear") == 0) {
      ble_bond_clear_pref = (atoi(val) == 1);
    } else if (strcmp(key, "ble_sync_max") == 0) {
      int v = atoi(val);
      if (v >= 0 && v <= 5000) ble_sync_max_per_channel = (uint16_t)v;
    } else if (strcmp(key, "wifi_enabled") == 0) {
      // On/off key of older settings files: maps onto the WiFi slot; a later
      // wifi_protocol= line wins. The next save writes it as wifi_protocol=.
      proto_slot_set_saved(wifi_slot(), atoi(val) == 1 ? "station" : "none");
    } else if (strcmp(key, "eth_enabled") == 0) {
      eth_enabled_pref = (atoi(val) == 1);
    } else if (strcmp(key, "antenna") == 0) {
      radio_hal_antenna_select(strcmp(val, "external") == 0);   // written by radio_hal_begin()
    } else if (strcmp(key, "ota_channel") == 0) {
      ota_channel_set_requested(val);  // sanitizes; bad ids become "stable"
    } else if (strcmp(key, "trackball_sens") == 0) {
      int v = atoi(val);
      if (v >= 0 && v <= 500) input_ui_trackball_sens_set((uint16_t)v);
    } else if (strcmp(key, "trackball_roll") == 0) {
      int v = atoi(val);
      if (v >= 0 && v <= 500) input_ui_trackball_roll_set((uint16_t)v);
    } else if (strcmp(key, "trackball_mode") == 0) {
      input_ui_trackball_mode_set(atoi(val) == TRACKBALL_CURSOR ? TRACKBALL_CURSOR : TRACKBALL_FOCUS);
    } else if (strcmp(key, "cursor_speed") == 0) {
      int v = atoi(val);
      if (v >= CURSOR_SPEED_MIN && v <= CURSOR_SPEED_MAX) input_ui_cursor_speed_set((uint8_t)v);
    } else if (strcmp(key, "sym_toggle") == 0) {
      input_ui_sym_toggle_set(atoi(val) == 1);
    } else if (strcmp(key, "alt_toggle") == 0) {
      input_ui_alt_toggle_set(atoi(val) == 1);
    } else if (strcmp(key, "kb_legacy") == 0) {
      input_dev_kbd_legacy_load(atoi(val) == 1);
    } else if (strcmp(key, "theme") == 0) {
      theme_pref_str = String(val);
      theme_pref_str.trim();
    } else if (strcmp(key, "font_ui") == 0) {
      font_ui_pref = String(val);
      font_ui_pref.trim();
    } else if (strcmp(key, "font_text") == 0) {
      font_text_pref = String(val);
      font_text_pref.trim();
    } else if (strcmp(key, "topbar_transparant") == 0) {
      topbar_transparant = (atoi(val) == 1);
    } else if (strcmp(key, "sel_solid") == 0) {
      theme_focus_solid = (atoi(val) == 1);
    } else if (strcmp(key, "sel_darken") == 0) {
      theme_focus_darken = (atoi(val) == 1);
    }
  }
  f.close();
  SLog.printf("[FW_PREFS] loaded: use_sd=%d tz=%s clock=%s\n",
                use_sd_pref ? 1 : 0, tz_setting_str.c_str(), clock_fmt_str.c_str());
}

// Auto-baud: T-Deck Plus has shipped with several GPS modules over time.
// Try common rates until one produces valid NMEA checksums.
static const uint32_t GPS_BAUD_CANDIDATES[] = { 9600, 38400, 115200, 19200, 57600, 4800 };
static const uint8_t  GPS_BAUD_COUNT = sizeof(GPS_BAUD_CANDIDATES) / sizeof(GPS_BAUD_CANDIDATES[0]);
static const uint32_t GPS_BAUD_PROBE_MS = 3000;       // try each rate for 3s
static uint8_t        gps_baud_idx = 0;
static uint32_t       gps_baud_probe_start_ms = 0;
static bool           gps_baud_locked = false;
static uint32_t       gps_baud_probe_chars_start = 0;
static bool           gps_serial_active = false;

// GPS module identity: a u-blox MIA-M10Q, read off the T-Deck-GPS daughter
// board's U1 designator. GPS+GAL+BDS+QZSS, no GLONASS, NMEA 4.1 at 38400.
// Text command dialects do not work on it — a since-retired boot probe tried
// PMTK, PCAS, PAIR, PQTM and PDTINFO (hw 2026-07-13) and got nothing usable
// back. Its command language is UBX, which is what gps_dev_power_down /
// gps_dev_wake speak (gps_tdeck.cpp). The receiver is rail-powered with no
// control GPIO, so the UART is the only power lever.

static void gps_print_stats(const char* tag) {
  uint32_t elapsed = millis() - gps_sync_start_ms;
  uint32_t chars = gps_tinygps.charsProcessed();
  uint32_t delta = chars - gps_last_chars;
  gps_last_chars = chars;

  SLog.printf("[GPS %s] t=%lus chars=%lu(+%lu) sent_with_fix=%lu csum_ok=%lu csum_fail=%lu\n",
                tag,
                (unsigned long)(elapsed / 1000UL),
                (unsigned long)chars,
                (unsigned long)delta,
                (unsigned long)gps_tinygps.sentencesWithFix(),
                (unsigned long)gps_tinygps.passedChecksum(),
                (unsigned long)gps_tinygps.failedChecksum());

  // Satellites in view (from GSV/GGA)
  if (gps_tinygps.satellites.isValid()) {
    SLog.printf("[GPS %s]   sats=%lu (age=%lums)\n",
                  tag,
                  (unsigned long)gps_tinygps.satellites.value(),
                  (unsigned long)gps_tinygps.satellites.age());
  } else {
    SLog.printf("[GPS %s]   sats=--\n", tag);
  }

  // HDOP — lower is better; <5 is usable, <2 is good
  if (gps_tinygps.hdop.isValid()) {
    SLog.printf("[GPS %s]   hdop=%.2f\n", tag, gps_tinygps.hdop.hdop());
  }

  // Date (often appears before full position fix)
  if (gps_tinygps.date.isValid()) {
    SLog.printf("[GPS %s]   date=%04u-%02u-%02u (age=%lums)\n",
                  tag,
                  gps_tinygps.date.year(), gps_tinygps.date.month(), gps_tinygps.date.day(),
                  (unsigned long)gps_tinygps.date.age());
  } else {
    SLog.printf("[GPS %s]   date=INVALID\n", tag);
  }

  // Time
  if (gps_tinygps.time.isValid()) {
    SLog.printf("[GPS %s]   time=%02u:%02u:%02u (age=%lums)\n",
                  tag,
                  gps_tinygps.time.hour(), gps_tinygps.time.minute(), gps_tinygps.time.second(),
                  (unsigned long)gps_tinygps.time.age());
  } else {
    SLog.printf("[GPS %s]   time=INVALID\n", tag);
  }

  // Location (not required for time sync, but useful signal)
  if (gps_tinygps.location.isValid()) {
    SLog.printf("[GPS %s]   loc=%.5f,%.5f (age=%lums)\n",
                  tag,
                  gps_tinygps.location.lat(), gps_tinygps.location.lng(),
                  (unsigned long)gps_tinygps.location.age());
  } else {
    SLog.printf("[GPS %s]   loc=NO FIX YET\n", tag);
  }

  // Diagnostic hint
  if (delta == 0) {
    SLog.printf("[GPS %s]   !! no new bytes — check power/TX pin (expected RX=%d)\n",
                  tag, gps_dev_rx_pin());
  } else if (gps_tinygps.passedChecksum() == 0 && chars > 200 && gps_baud_locked) {
    SLog.printf("[GPS %s]   !! bytes flowing but 0 valid sentences at locked baud %u\n",
                  tag, (unsigned)GPS_BAUD_CANDIDATES[gps_baud_idx]);
  }
}

static void gps_start_probe_at_current_baud() {
  uint32_t baud = GPS_BAUD_CANDIDATES[gps_baud_idx];
  if (gps_serial_active) {
    gps_dev_update_baud(baud);
  } else {
    gps_dev_begin(baud);
    gps_dev_chip_init();
    gps_serial_active = true;
  }
  // Every sync cycle and every probe step starts here: the parser must see
  // only bytes received from now on, at this rate.
  gps_dev_discard_input();
  gps_baud_probe_start_ms = millis();
  gps_baud_probe_chars_start = gps_tinygps.charsProcessed();
  SLog.printf("[GPS] probing baud=%u (candidate %u/%u)\n",
                (unsigned)baud, (unsigned)(gps_baud_idx + 1), (unsigned)GPS_BAUD_COUNT);
}

static void gps_sync_begin() {
  SLog.printf("[GPS] Listening on UART1 RX=%d TX=%d\n",
              gps_dev_rx_pin(), gps_dev_tx_pin());
  gps_sync_restart(true);
}

// Returns true once a working baud is locked in.
static bool gps_baud_probe_tick() {
  if (gps_baud_locked) return true;

  uint32_t now = millis();
  uint32_t ok = gps_tinygps.passedChecksum();
  uint32_t fail = gps_tinygps.failedChecksum();

  // Lock as soon as we see ≥2 clean sentences at this rate.
  if (ok >= 2) {
    SLog.printf("[GPS] baud LOCKED at %u (csum_ok=%lu csum_fail=%lu)\n",
                  (unsigned)GPS_BAUD_CANDIDATES[gps_baud_idx],
                  (unsigned long)ok, (unsigned long)fail);
    gps_baud_locked = true;
    return true;
  }

  // Advance to next candidate after the probe window expires.
  if (now - gps_baud_probe_start_ms >= GPS_BAUD_PROBE_MS) {
    uint32_t delta = gps_tinygps.charsProcessed() - gps_baud_probe_chars_start;
    SLog.printf("[GPS] baud %u rejected: chars=+%lu csum_ok=%lu csum_fail=%lu\n",
                  (unsigned)GPS_BAUD_CANDIDATES[gps_baud_idx],
                  (unsigned long)delta, (unsigned long)ok, (unsigned long)fail);
    gps_baud_idx = (gps_baud_idx + 1) % GPS_BAUD_COUNT;
    gps_start_probe_at_current_baud();
  }
  return false;
}

bool gps_sync_is_done() { return gps_sync_done; }

// ── Last-known GPS / clock fallback ─────────────────────────────────────────
// Persisted to the user's default filesystem (the same _storage the message
// logs use). On a cold boot before the GPS gets a fix, this lets us seed the
// RTC with a plausible (if stale) time and prime a last-known location instead
// of starting at the 1970 epoch with no position. Live GPS and a manual time
// set both override it (see gps_sync_poll / _rtc_set_time). Written once per
// sync cycle when a fix lands; tiny key=value file.
static String gps_last_path() {
  return mstore::prefix() + "/last_gps";
}

// The file always has GPS_LAST_FILE_BYTES: the key=value lines, then spaces
// and a newline (gps_last_load skips lines without '='). A save overwrites it
// in place ("r+"), which allocates and frees no cluster; "w" is used only
// when the file is missing or has another size.
#define GPS_LAST_FILE_BYTES 96

static void gps_last_save(double lat, double lon, bool has_loc, uint32_t t) {
  if (!mstore::storage()) return;
  char rec[GPS_LAST_FILE_BYTES];
  int n = snprintf(rec, sizeof(rec), "time=%u\nhasloc=%d\n", (unsigned)t, has_loc ? 1 : 0);
  if (has_loc && n > 0 && n < (int)sizeof(rec))
    n += snprintf(rec + n, sizeof(rec) - n, "lat=%.6f\nlon=%.6f\n", lat, lon);
  if (n <= 0 || n >= (int)sizeof(rec)) {
    SLog.printf("[GPS] FAIL: last_gps record does not fit %d bytes, not saved\n", (int)sizeof(rec));
    return;
  }
  memset(rec + n, ' ', sizeof(rec) - 1 - n);
  rec[sizeof(rec) - 1] = '\n';

  bool is_sd = (mstore::storage() != &LittleFS);
  String path = gps_last_path();
  if (is_sd) sd_spi_take();
  File f = mstore::storage()->open(path.c_str(), "r+");
  if (!f || f.size() != sizeof(rec)) {
    if (f) f.close();
    f = mstore::storage()->open(path.c_str(), "w", true);
  }
  if (f) {
    size_t w = f.write((const uint8_t*)rec, sizeof(rec));
    f.close();
    if (w != sizeof(rec)) SLog.printf("[GPS] FAIL: last_gps write took %u of %u bytes\n",
                                      (unsigned)w, (unsigned)sizeof(rec));
  } else {
    SLog.printf("[GPS] FAIL: cannot open %s\n", path.c_str());
  }
  if (is_sd) sd_spi_release();
}

// Boot seed: if a saved fix exists, set the RTC (unless a manual override is
// already in effect) and prime the last-known location so own-position lookups
// have something before the first live fix. Does NOT mark a *live* time/location
// fix — the GPS sync keeps running and overwrites these when it succeeds.
static void gps_last_load() {
  if (!mstore::storage()) return;
  bool is_sd = (mstore::storage() != &LittleFS);
  String path = gps_last_path();
  if (is_sd) sd_spi_take();
  File f = mstore::storage()->open(path.c_str(), "r");
  if (!f) { if (is_sd) sd_spi_release(); return; }

  uint32_t t = 0;
  bool has_loc = false;
  double lat = 0, lon = 0;
  char line[64];
  while (f.available()) {
    int len = 0;
    while (f.available() && len < (int)sizeof(line) - 1) {
      char ch = f.read();
      if (ch == '\n' || ch == '\r') break;
      line[len++] = ch;
    }
    line[len] = '\0';
    if (len == 0) continue;
    char* eq = strchr(line, '=');
    if (!eq) continue;
    *eq = '\0';
    const char* key = line; const char* val = eq + 1;
    if      (strcmp(key, "time") == 0)   t = strtoul(val, nullptr, 10);
    else if (strcmp(key, "hasloc") == 0) has_loc = (atoi(val) == 1);
    else if (strcmp(key, "lat") == 0)    lat = atof(val);
    else if (strcmp(key, "lon") == 0)    lon = atof(val);
  }
  f.close();
  if (is_sd) sd_spi_release();

  if (t > 86400) {  // >1 day past epoch = a real saved time
    meshpunk_set_clock(CLOCK_TIER_SEED, t, "last_gps-seed");
  }
  // Only coordinates a GPS can report: the next save writes this location
  // back into the fixed-size record.
  bool loc_ok = lat >= -90.0 && lat <= 90.0 && lon >= -180.0 && lon <= 180.0;
  if (has_loc && loc_ok && (lat != 0.0 || lon != 0.0)) {
    gps_lat_at_fix = lat;
    gps_lng_at_fix = lon;
    gps_location_valid_at_fix = true;
    SLog.printf("[GPS] Last-known location primed: %.5f, %.5f\n", lat, lon);
  }
}

void gps_sync_poll() {
  if (gps_sync_done) return;
  { Stream& gs = gps_dev_stream();
    while (gs.available()) gps_tinygps.encode(gs.read()); }

  uint32_t now = millis();

  // Sky detector: freshest satellites-in-view across the GSV talkers.
  if (gps_gsv_inview_gp.isUpdated()) { gps_inview_val[0] = atoi(gps_gsv_inview_gp.value()); gps_inview_ms[0] = now; }
  if (gps_gsv_inview_ga.isUpdated()) { gps_inview_val[1] = atoi(gps_gsv_inview_ga.value()); gps_inview_ms[1] = now; }
  if (gps_gsv_inview_gb.isUpdated()) { gps_inview_val[2] = atoi(gps_gsv_inview_gb.value()); gps_inview_ms[2] = now; }
  uint16_t sky_inview = 0;
  for (int i = 0; i < 3; i++) {
    if (gps_inview_ms[i] && now - gps_inview_ms[i] < 5000 && gps_inview_val[i] > sky_inview)
      sky_inview = gps_inview_val[i];
  }
  if (sky_inview >= 4) gps_sky_ok_ms = now;

  // ── Location hunt: clock is set; keep reading until a real position fix ──
  // The time fix alone is NOT proof of acquisition: TinyGPSPlus commits RMC
  // date/time even with status V (the module's free-running clock, zero sats
  // tracked). Location only commits on status A / GGA quality > 0, so hunt
  // for that, bounded by the budget and the sky detector.
  if (gps_time_fix_valid) {
    if (gps_tinygps.satellites.isValid() && gps_tinygps.satellites.value() > 0) {
      gps_sats_at_fix = gps_tinygps.satellites.value();
      gps_hdop_at_fix = gps_tinygps.hdop.isValid() ? gps_tinygps.hdop.value() : 0;
    }

    if (!gps_loc_fixed_this_cycle && gps_tinygps.location.isValid()) {
      float hd = gps_tinygps.hdop.isValid() ? gps_tinygps.hdop.hdop() : 99.0f;
      // Track the best candidate seen; accept outright only below the HDOP
      // gate so one sloppy first fix can't stamp a bad position.
      if (!gps_have_cand || hd < gps_cand_hdop) {
        gps_cand_lat = gps_tinygps.location.lat();
        gps_cand_lng = gps_tinygps.location.lng();
        gps_cand_hdop = hd;
        gps_have_cand = true;
      }
      if (hd < GPS_HDOP_ACCEPT) {
        gps_lat_at_fix = gps_tinygps.location.lat();
        gps_lng_at_fix = gps_tinygps.location.lng();
        gps_location_valid_at_fix = true;
        gps_loc_fixed_this_cycle = true;
        gps_loc_fix_ms = now;
        // Fix-true time upgrades the earlier V-time authority.
        if (gps_tinygps.date.isValid() && gps_tinygps.time.isValid()) {
          DateTime utc(gps_tinygps.date.year(), gps_tinygps.date.month(), gps_tinygps.date.day(),
                       gps_tinygps.time.hour(), gps_tinygps.time.minute(), gps_tinygps.time.second());
          meshpunk_set_clock(CLOCK_TIER_GPSFIX, utc.unixtime(), "gps-fix");
        }
        SLog.printf("[GPS] location fix after %lus (hdop=%.2f)\n",
                      (unsigned long)((now - gps_sync_start_ms) / 1000UL), hd);
        SLog.printf("[TZ] captured lat=%.5f lng=%.5f -> auto offset=%d min\n",
                      gps_lat_at_fix, gps_lng_at_fix, (int)tz_auto_offset_minutes());
      }
    }

    if (now - gps_last_stats_ms >= GPS_STATS_INTERVAL_MS) {
      gps_last_stats_ms = now;
      // gps_print_stats("loc-hunt");
    }

    bool no_sky   = (now - gps_sky_ok_ms >= GPS_NO_SKY_LOC_ABORT_MS);
    bool loc_done = gps_loc_fixed_this_cycle
                    && (gps_sats_at_fix > 0 || now - gps_loc_fix_ms >= GPS_POST_FIX_MS);
    bool gave_up  = !gps_loc_fixed_this_cycle
                    && ((now - gps_fix_acquired_ms >= gps_loc_hunt_ms) || no_sky);
    if (loc_done || gave_up) {
      if (gave_up) {
        // Salvage the best high-HDOP candidate rather than report nothing.
        if (gps_have_cand) {
          gps_lat_at_fix = gps_cand_lat;
          gps_lng_at_fix = gps_cand_lng;
          gps_location_valid_at_fix = true;
          gps_loc_fixed_this_cycle = true;
          SLog.printf("[GPS] best-effort fix accepted at hunt end (hdop=%.2f)\n", gps_cand_hdop);
        } else if (no_sky) {
          gps_no_sky_this_cycle = true;
          SLog.printf("[GPS] no usable sky for %lus; ending location hunt early.\n",
                        (unsigned long)(GPS_NO_SKY_LOC_ABORT_MS / 1000UL));
        } else {
          SLog.printf("[GPS] no location fix within %lus.\n",
                        (unsigned long)(gps_loc_hunt_ms / 1000UL));
        }
      }
      // Persist for the next cold boot: fresh time + best location we have
      // (this cycle's fix, or the carried-over last known). Outside MESH_LOCK.
      uint32_t rtc_now;
      MESH_LOCK();
      rtc_now = host_rtc->getCurrentTime();
      MESH_UNLOCK();
      gps_last_save(gps_lat_at_fix, gps_lng_at_fix, gps_location_valid_at_fix, rtc_now);
      gps_print_stats("fix-final");
      gps_sync_done = true;
    }
    return;
  }

  // ── Normal hunt phase ──
  gps_baud_probe_tick();

  if (now - gps_last_stats_ms >= GPS_STATS_INTERVAL_MS) {
    gps_last_stats_ms = now;
    // gps_print_stats("stat");
  }

  if (gps_tinygps.date.isValid() && gps_tinygps.time.isValid()
      && gps_tinygps.date.year() >= 2024) {
    DateTime utc(gps_tinygps.date.year(), gps_tinygps.date.month(), gps_tinygps.date.day(),
                 gps_tinygps.time.hour(), gps_tinygps.time.minute(), gps_tinygps.time.second());
    // This time may be the module's free-running clock (RMC status V), not a
    // satellite fix — mesh needs time ASAP, so take it, but only at V-time
    // authority: the tier engine keeps it from stomping phone, fix or manual
    // time; it replaces a seed whether the seed is ahead of it or behind. A
    // real fix upgrades it below.
    meshpunk_set_clock(CLOCK_TIER_VTIME, utc.unixtime(), "gps-vtime");

    gps_fix_acquired_ms = now;
    gps_time_fix_valid = true;
    gps_sats_at_fix = gps_tinygps.satellites.isValid() ? gps_tinygps.satellites.value() : 0;
    gps_hdop_at_fix  = gps_tinygps.hdop.isValid()      ? gps_tinygps.hdop.value()       : 0;

    SLog.println("[GPS] ======== TIME ACQUIRED — hunting for location fix ========");
    gps_print_stats("time-fix");
    SLog.printf("[GPS] gps time %04u-%02u-%02u %02u:%02u:%02u after %lus; loc hunt up to %lus\n",
                  gps_tinygps.date.year(), gps_tinygps.date.month(), gps_tinygps.date.day(),
                  gps_tinygps.time.hour(), gps_tinygps.time.minute(), gps_tinygps.time.second(),
                  (unsigned long)((now - gps_sync_start_ms) / 1000UL),
                  (unsigned long)(gps_loc_hunt_ms / 1000UL));
    return;
  }

  // No usable sky for a while and still no time → stop wasting the cycle.
  // (Time needs only one satellite, so this leash is longer than the
  // location hunt's, but with zero birds in view nothing can decode.)
  if (now - gps_sky_ok_ms >= GPS_NO_SKY_TIME_ABORT_MS) {
    SLog.printf("[GPS] no usable sky for %lus and no time — ending cycle early.\n",
                  (unsigned long)(GPS_NO_SKY_TIME_ABORT_MS / 1000UL));
    gps_print_stats("no-sky");
    gps_no_sky_this_cycle = true;
    gps_sync_done = true;
    return;
  }

  if (now - gps_sync_start_ms > GPS_SYNC_TIMEOUT_MS) {
    SLog.println("[GPS] ======== TIMEOUT ========");
    gps_print_stats("timeout");
    SLog.printf("[GPS] No fix after %us. Move to open sky for cold start (can take 30s-5min+).\n",
                  (unsigned)(GPS_SYNC_TIMEOUT_MS / 1000));
    gps_sync_done = true;
  }
}

// Last known GPS location (most recent real fix, or the boot seed; persists
// across sync cycles until a new fix replaces it). Read by the mesh task to
// stamp messages — see meshpunk_sync.h. Unlocked read of values that change
// only once per sync cycle; a rare torn read just yields a slightly-off
// coordinate, acceptable here.
bool meshpunk_gps_last_fix(double* lat, double* lon) {
  if (!gps_location_valid_at_fix) return false;
  if (lat) *lat = gps_lat_at_fix;
  if (lon) *lon = gps_lng_at_fix;
  return true;
}

// Next-cycle delay for gps_task, from this cycle's outcome. Since the
// receiver never sleeps (rail-powered, no standby — hw-verified), cycles
// cost nothing GPS-side; the backoff is CPU/log hygiene, and it means a
// device that CAN fix keeps its 5-minute cadence while one buried indoors
// backs off to half-hourly checks.
uint32_t gps_next_cycle_delay_ms() {
  if (gps_loc_fixed_this_cycle) {
    gps_fail_streak = 0;
    return 5UL * 60UL * 1000UL;
  }
  if (gps_fail_streak < 255) gps_fail_streak++;
  if (gps_time_fix_valid && !gps_no_sky_this_cycle)
    return 15UL * 60UL * 1000UL;   // time served, some sky — moderate cadence
  uint32_t mins = (gps_fail_streak >= 3) ? 30 : (gps_fail_streak == 2 ? 20 : 10);
  return mins * 60UL * 1000UL;
}

void gps_sync_restart(bool manual) {
  new (&gps_tinygps) TinyGPSPlus();
  // Placement-new wiped the custom-field registrations — re-attach them.
  gps_gsv_inview_gp.begin(gps_tinygps, "GPGSV", 3);
  gps_gsv_inview_ga.begin(gps_tinygps, "GAGSV", 3);
  gps_gsv_inview_gb.begin(gps_tinygps, "GBGSV", 3);
  if (gps_serial_active) {
    gps_dev_stream().write(0xFF);
    gps_dev_stream().flush();
  }
  gps_sync_done = false;
  gps_sync_start_ms = millis();
  gps_last_stats_ms = gps_sync_start_ms;
  gps_last_chars = 0;
  gps_fix_acquired_ms = 0;
  gps_baud_idx = 0;
  gps_baud_locked = false;
  gps_sky_ok_ms = gps_sync_start_ms;
  gps_inview_val[0] = gps_inview_val[1] = gps_inview_val[2] = 0;
  gps_inview_ms[0] = gps_inview_ms[1] = gps_inview_ms[2] = 0;
  gps_no_sky_this_cycle = false;
  gps_have_cand = false;
  gps_cand_hdop = 99.0f;
  if (manual) gps_fail_streak = 0;   // user asked: reset the backoff ladder
  // gps_location_valid_at_fix / lat / lng deliberately survive the restart:
  // they are the last-known position (map, message stamping, auto-tz) until a
  // new fix replaces them. Only per-cycle state resets here.
  gps_time_fix_valid = false;
  gps_loc_fixed_this_cycle = false;
  gps_loc_fix_ms = 0;
  gps_sats_at_fix = 0;
  gps_hdop_at_fix = 0;
  gps_loc_hunt_ms = manual ? GPS_LOC_HUNT_MANUAL_MS : GPS_LOC_HUNT_AUTO_MS;
  SLog.printf("[GPS] Restarting sync (%s, auto-baud, timeout=%us, loc hunt=%us)\n",
                manual ? "manual" : "auto",
                (unsigned)(GPS_SYNC_TIMEOUT_MS / 1000),
                (unsigned)(gps_loc_hunt_ms / 1000));
  gps_start_probe_at_current_baud();
}

// Data directory paths
#define LUA_PATH "/lua/"
#define SOUNDS_PATH "/sounds/"
#define IMAGES_PATH "/images/"

// Ticker for LVGL timing
Ticker lvgl_ticker;

// LuaVGL state
lua_State *L = NULL;

// Filesystem variables
bool fs_mounted = false;
bool sd_mounted = false;
// Label LittleFS actually mounted under: "assets" on current builds (both the
// CSV and merge_bin.py declare that label), "spiffs" only on devices whose
// partition table predates the rename. Internal size queries MUST use this, not
// the Arduino LittleFS wrapper's stored label (which the LVGL esp-littlefs
// driver clobbers to "spiffs"). See mp_littlefs_df.
const char* g_lfs_mount_label = "assets";

// Mount (or remount) the SD card and set sd_mounted. Called at boot and by
// USB drive mode's stop path (usb_msc_dev.cpp) after the PC releases the
// card. The bus, its clock probe and the /sd mountpoint are the board's
// (storage/sd_dev.h).
bool meshpunk_sd_mount() {
  sd_mounted = sd_dev_mount();
  return sd_mounted;
}

// List dir helper
void listDir(fs::FS &fs, const char *dirname, int level = 0) {
  File root = fs.open(dirname);
  if (!root || !root.isDirectory()) {
    SLog.print("Failed to open directory: ");
    SLog.println(dirname);
    return;
  }

  File file = root.openNextFile();
  while (file) {
    for (int i = 0; i < level; i++) SLog.print("  ");
    SLog.print(dirname);
    SLog.print("/");
    SLog.print(file.name());
    SLog.print(":");
    SLog.print(file.size());
    SLog.println("b");

    if (file.isDirectory()) {
      String path = String(dirname);
      if (!path.endsWith("/")) path += "/";
      path += file.name();
      listDir(fs, path.c_str(), level + 1);
    }

    // One yield per entry so IDLE0 feeds the task watchdog: the boot listing
    // of L: runs for seconds (openNextFile re-opens every entry by path, see
    // fs_bridge.cpp), and on IDF 5 a flash read never blocks its caller
    // (spi_flash cache_utils.c stalls the other CPU with
    // esp_ipc_call_nonblocking and busy-waits; IDF 4.4's esp_ipc_call waited
    // on a semaphore, which let IDLE0 run on every read). Without it the IDF 5
    // S3 build's task watchdog fired 5 s into the listing.
    vTaskDelay(1);

    file = root.openNextFile();
  }
}

// Helper functions for Lua file loading
String readFile(const char *filename) {
  if (!fs_mounted) {
    SLog.println("Filesystem not mounted!");
    return "";
  }

  fs::File file = LittleFS.open(filename, "r");
  if (!file) {
    SLog.print("Failed to open file: ");
    SLog.println(filename);
    return "";
  }

  String content = "";
  while (file.available()) {
    content += (char)file.read();
  }
  file.close();

  return content;
}

// (LuaFileChunkReader + lua_file_chunk_reader moved up near luaL_loadfilex so
// both the loadfile override and the require() searcher share the streaming path.)

// LuaFileHandle, the userdata behind a Lua file object, is in meshpunk_fs.h.

// Safe io.open that parses L: (LittleFS) or S: (SD) prefix
// Usage: io.open("L:/lua/apps/myapp/save.txt", "r")
//        io.open("S:/meshpunk/apps/myapp/save.txt", "w")
//        io.open("/lua/apps/myapp/save.txt", "r")  -- defaults to LittleFS
static int lua_io_open(lua_State *L) {
  const char *filename = luaL_checkstring(L, 1);
  const char *mode = luaL_optstring(L, 2, "r");

  // Validate mode
  if (strcmp(mode, "r") != 0 && strcmp(mode, "w") != 0 && strcmp(mode, "a") != 0) {
    lua_pushnil(L);
    lua_pushstring(L, "Only 'r', 'w', and 'a' modes supported");
    return 2;
  }

  // Create the userdata BEFORE opening the file: lua_newuserdata can longjmp
  // on OOM, and a longjmp skips C++ destructors — an already-open File (and
  // its held SPI lock) would leak. With the userdata first, a failed open just
  // leaves a dead wrapper for GC (__gc sees file == nullptr, a no-op).
  LuaFileHandle *ud = (LuaFileHandle *)lua_newuserdata(L, sizeof(LuaFileHandle));
  ud->file = nullptr;
  ud->is_sd = false;
  ud->is_write = false;
  luaL_getmetatable(L, "esp32_file");
  lua_setmetatable(L, -2);

  // Lua io.open defaults to LittleFS (L:) when no prefix given
  MeshpunkFile mf = meshpunk_open(filename, mode, /*default_sd=*/false);
  if (!mf.valid) {
    lua_pushnil(L);
    lua_pushstring(L, mf.is_sd ? "Failed to open file on SD"
                                : "Failed to open file");
    return 2;
  }

  // meshpunk_open holds the SPI lock for SD files. The Lua file handle
  // tracks is_sd so the read/write/close methods release it properly.
  // Release the SPI lock now — Lua file ops re-acquire per-call.
  if (mf.is_sd) sd_spi_release();

  fs::File *file = new (std::nothrow) fs::File(mf.file);
  if (!file) {
    mf.file.close();
    lua_pushnil(L);
    lua_pushstring(L, "Out of memory");
    return 2;
  }
  ud->file = file;
  ud->is_sd = mf.is_sd;
  // "r+" opens for update too: anything but a plain read can write.
  ud->is_write = (mode[0] != 'r') || (strchr(mode, '+') != nullptr);
  return 1;
}

// ── Screenshot capture ──────────────────────────────────────────────────────
// A request (the _screenshot binding, or a tap on a SHOT zone in controller
// mode) is served by dispatch_screenshot() from loop(), NOT where it was
// raised: the capture drives lv_refr_now, and an LVGL event or timer callback
// is already inside lv_timer_handler. The dispatchers run after it returns.
static bool       s_shot_armed = false;   // flush_cb diverts pixels while set
static bool       s_shot_req   = false;   // a capture was asked for
static lv_obj_t*  s_shot_hide  = nullptr; // hidden for the capture (the trigger)
static bool       s_shot_done  = false;   // a result is waiting to be polled
static bool       s_shot_ok    = false;
static char       s_shot_result[96] = {0};
// A momentary PSRAM dip must not lose a request — the frame buffer claim is
// retried for this long before the shot is reported as failed (hw-observed
// during a SNES run, where one claim in several missed and the next worked).
#define SHOT_RETRY_MS 1000
static bool       s_shot_retrying  = false;
static uint32_t   s_shot_first_try = 0;

// LVGL flush: the panel write (scanline tear-sync, bus lock, pixel push)
// lives in the display backend; this wrapper only unpacks the LVGL area and
// signals completion.
//
// The capture refresh takes the pixels and leaves the panel alone. The screen
// is re-rendered with the trigger button hidden, and pushing that would blank
// the button for the length of the write; not pushing it means nothing on the
// panel changes at all, and the post-capture invalidate repaints from the real
// tree afterwards.
static void disp_flush_cb(lv_display_t *disp, const lv_area_t *area,
                          uint8_t *px_map) {
  if (s_shot_armed) {
    screenshot_feed_be565((const uint16_t *)px_map, area->x1, area->y1,
                          area->x2 - area->x1 + 1,
                          area->y2 - area->y1 + 1);
  } else {
    display_dev_flush_rect(area->x1, area->y1,
                           area->x2 - area->x1 + 1,
                           area->y2 - area->y1 + 1,
                           (const uint16_t *)px_map);
  }
  lv_display_flush_ready(disp);
}


// Reset inactivity timer and restore backlights — called after a native module
// exits so the screen/keyboard don't appear timed-out to the user.
void wake_activity() {
  last_activity_ms = millis();
  if (screen_timed_out) { display_dev_brightness(display_brightness); screen_timed_out = false; lv_anim_hold(false); }
  if (kbd_timed_out)    { input_dev_kbd_backlight(kbd_brightness); kbd_timed_out = false; }
}

// ── Hooks for the input layer (declared in input/input_ui.h) ───────────────
// The indev callbacks live in input_ui.cpp; the activity/timeout policy and
// its state stay here.
void firmware_note_activity(void) {
  last_activity_ms = millis();
}

void firmware_wake_restore(void) {
  if (screen_timed_out) { display_dev_brightness(display_brightness); screen_timed_out = false; lv_anim_hold(false); }
  if (kbd_timed_out)    { input_dev_kbd_backlight(kbd_brightness); kbd_timed_out = false; }
}

// ── Screen holds (_screen_hold) ─────────────────────────────────────────────
// An app that shows something to watch without input (a viewfinder, a map
// that follows the position, a video) holds the screen on: while any owner
// holds it, the screen timeout and auto standby wait. One slot per owner
// name; the table is in PSRAM from the first hold on.
#define SCREEN_HOLD_SLOTS 8
#define SCREEN_HOLD_NAME  32
static char (*s_screen_holders)[SCREEN_HOLD_NAME] = NULL;

static bool screen_hold_any(void) {
  if (!s_screen_holders) return false;
  for (int i = 0; i < SCREEN_HOLD_SLOTS; i++)
    if (s_screen_holders[i][0]) return true;
  return false;
}

// Drops every hold (Lua teardown: no app is left to release its own). The
// idle time starts again from now.
static void screen_hold_clear(const char* reason) {
  if (!screen_hold_any()) return;
  for (int i = 0; i < SCREEN_HOLD_SLOTS; i++) s_screen_holders[i][0] = 0;
  last_activity_ms = millis();
  SLog.printf("[SCREEN] every hold released: %s\n", reason);
}

// _screen_hold(owner, on) -> true | nil, err
// on = true: `owner` holds the screen on (again: no change); a dark screen
// lights up. false: its hold ends; when no hold is left, the idle time
// starts again from then. Lua teardown ends every hold.
static int l_screen_hold(lua_State* L) {
  const char* name = luaL_checkstring(L, 1);
  const bool on = lua_toboolean(L, 2);
  if (!s_screen_holders) {
    if (!on) { lua_pushboolean(L, 1); return 1; }
    s_screen_holders = (char (*)[SCREEN_HOLD_NAME])heap_caps_calloc(SCREEN_HOLD_SLOTS, SCREEN_HOLD_NAME,
                                                                    MALLOC_CAP_SPIRAM);
    if (!s_screen_holders) { lua_pushnil(L); lua_pushstring(L, "no memory"); return 2; }
  }
  int slot = -1;
  int free_slot = -1;
  for (int i = 0; i < SCREEN_HOLD_SLOTS; i++) {
    if (s_screen_holders[i][0] && strncmp(s_screen_holders[i], name, SCREEN_HOLD_NAME - 1) == 0) slot = i;
    else if (!s_screen_holders[i][0] && free_slot < 0) free_slot = i;
  }
  const bool before = screen_hold_any();
  if (on && slot < 0) {
    if (free_slot < 0) {
      lua_pushnil(L);
      lua_pushfstring(L, "%d apps hold the screen already", SCREEN_HOLD_SLOTS);
      return 2;
    }
    strncpy(s_screen_holders[free_slot], name, SCREEN_HOLD_NAME - 1);
    s_screen_holders[free_slot][SCREEN_HOLD_NAME - 1] = 0;
  } else if (!on && slot >= 0) {
    s_screen_holders[slot][0] = 0;
  }
  const bool after = screen_hold_any();
  if (on) wake_activity();
  else if (before && !after) last_activity_ms = millis();
  if (before != after) SLog.printf("[SCREEN] %s (%s)\n", after ? "held on" : "no hold left", name);
  lua_pushboolean(L, 1);
  return 1;
}

// Navigation controller state — a STACK of navigable scopes, not a single
// container. The TOP scope is the interactive one (in the focus group, gridnav
// armed for trackball); scopes beneath are suspended (a popup over a view, or a
// row-select list over its controls). Pushing suspends the scope below; popping
// resumes it. A single global container could not represent nesting, so apps
// hand-rolled a save/restore dance and a single deferred-removal slot that could
// clobber itself — this replaces both. `armed` tracks whether gridnav is
// currently added to the top container (touch removes it so the finger can
// scroll; trackball re-adds it), exactly as the old `nav_gridnav_active` did.
// `back_ref` is the scope's declared back action (nav.push / nav.replace
// { back = fn }, run by dispatch_back): a reference in the Lua registry,
// always > 0 (luaL_ref); 0 = none. Every way a scope leaves the stack
// releases it (nav_back_release); luaTearDown drops them all with the state.
// `opening`: a box just pushed, whose content is made after the push
// (nav_box_opened).
// `focused`: the child that had the focus when another scope was pushed over
// this one. It may be deleted meanwhile: compared with the container's children
// (nav_focus_in_view), never followed.
struct NavScope {
    lv_obj_t *cont;
    lv_gridnav_ctrl_t flags;
    bool armed;
    bool opening;
    int back_ref;
    const lv_obj_t *focused;
};
#define NAV_STACK_MAX 6
static NavScope nav_stack[NAV_STACK_MAX];
static int nav_depth = 0;
static lv_obj_t *pending_gridnav_remove = NULL;

static inline NavScope *nav_top() {
    return nav_depth > 0 ? &nav_stack[nav_depth - 1] : NULL;
}

static void nav_back_release(NavScope *s) {
    if (s->back_ref > 0 && L) luaL_unref(L, LUA_REGISTRYINDEX, s->back_ref);
    s->back_ref = 0;
}

// The declared back passed to _nav_setup / _nav_push at stack index `idx`:
// a function, or nothing.
static int nav_back_ref_arg(lua_State *Ls, int idx) {
    if (!lua_isfunction(Ls, idx)) return 0;
    lua_pushvalue(Ls, idx);
    return luaL_ref(Ls, LUA_REGISTRYINDEX);
}

static void flush_pending_gridnav() {
    if (pending_gridnav_remove) {
        if (lv_obj_is_valid(pending_gridnav_remove)) {
            lv_gridnav_remove(pending_gridnav_remove);
        }
        pending_gridnav_remove = NULL;
    }
}

// Drop any scopes whose container was freed (an app deleted its view without
// resetting nav). Gridnav's own LV_EVENT_DELETE handler frees its resources; we
// just compact the stack so nav_top() never points at freed memory.
static void nav_check_valid() {
    int w = 0;
    for (int i = 0; i < nav_depth; i++) {
        if (nav_stack[i].cont && lv_obj_is_valid(nav_stack[i].cont)) {
            nav_stack[w++] = nav_stack[i];
        } else {
            nav_back_release(&nav_stack[i]);
        }
    }
    for (int i = w; i < nav_depth; i++) nav_stack[i].back_ref = 0;   // moved down
    nav_depth = w;
}

// A scope is usually popped from inside the event of the key press that
// closes it (Enter in a popup's text field or on its button), and the keypad
// indev keeps dispatching that press after the handler returns. When the
// object a keypad or encoder is pressing on is deleted, LVGL cancels the rest
// of the press and ignores the key until it is released, but only when the
// object is in that indev's group (lv_obj_tree.c obj_delete_core); a pop
// takes the scope out of the group before the caller deletes it. So the pop
// does the same for every keypad and encoder indev.
static void nav_keypad_release_reset() {
    for (lv_indev_t *i = lv_indev_get_next(NULL); i; i = lv_indev_get_next(i)) {
        lv_indev_type_t t = lv_indev_get_type(i);
        if (t != LV_INDEV_TYPE_KEYPAD && t != LV_INDEV_TYPE_ENCODER) continue;
        if (lv_indev_get_state(i) != LV_INDEV_STATE_RELEASED) lv_indev_wait_release(i);
        lv_indev_reset(i, NULL);
    }
}

// The child of a scope that has the focus: gridnav's, or after a touch (which
// takes gridnav off) the one pressed last. NULL = none.
static lv_obj_t *nav_focused_child(lv_obj_t *cont) {
    uint32_t cnt = lv_obj_get_child_count(cont);
    for (uint32_t i = 0; i < cnt; i++) {
        lv_obj_t *child = lv_obj_get_child(cont, i);
        if (lv_obj_has_state(child, LV_STATE_FOCUSED)) return child;
    }
    return NULL;
}

// Give the focus to a child of a gridnav container without moving the container:
// to `last` when that is still in view, else to the first child in view that is
// not cut at the top or bottom, else to the first one in view. None in view: none
// gets it.
static void nav_focus_in_view(lv_obj_t *cont, const lv_obj_t *last) {
    lv_point_t at;                            // where a scroll under way will stop
    lv_obj_get_scroll_end(cont, &at);
    lv_area_t view;
    lv_obj_get_content_coords(cont, &view);
    lv_area_move(&view, at.x - lv_obj_get_scroll_x(cont), at.y - lv_obj_get_scroll_y(cont));

    lv_obj_t *whole = NULL, *cut = NULL;
    uint32_t cnt = lv_obj_get_child_count(cont);
    for (uint32_t i = 0; i < cnt; i++) {
        lv_obj_t *child = lv_obj_get_child(cont, i);
        if (lv_obj_has_flag(child, LV_OBJ_FLAG_HIDDEN)) continue;
        if (!lv_obj_has_flag(child, LV_OBJ_FLAG_CLICKABLE)) continue;
        lv_area_t a;
        lv_obj_get_coords(child, &a);
        if (a.x2 < view.x1 || a.x1 > view.x2 || a.y2 < view.y1 || a.y1 > view.y2) continue;
        if (child == last) { whole = child; break; }
        if (!whole && a.y1 >= view.y1 && a.y2 <= view.y2) whole = child;
        if (!cut) cut = child;
    }
    lv_obj_t *child = whole ? whole : cut;
    if (!child) return;
    lv_gridnav_set_focused(cont, child, LV_ANIM_OFF);   // scrolls a cut one into view
    lv_obj_scroll_to(cont, at.x, at.y, LV_ANIM_OFF);
}

// A box (centred, as high as its content) can outgrow a small screen: it gets a
// height limit, the screen less 2 px above and below it, and scrolls. One with a
// limit of its own keeps it. Pushed scopes that grow with their content and are
// no boxes (a list in a page, a panel) are not centred. True for a box.
static bool nav_fit_box(lv_obj_t *cont) {
    if (lv_obj_get_style_height(cont, LV_PART_MAIN) != LV_SIZE_CONTENT) return false;
    if (lv_obj_get_style_align(cont, LV_PART_MAIN) != LV_ALIGN_CENTER) return false;
    if (lv_obj_get_style_max_height(cont, LV_PART_MAIN) == LV_COORD_MAX)
        lv_obj_set_style_max_height(cont, lv_display_get_vertical_resolution(NULL) - 4, LV_PART_MAIN);
    lv_obj_add_flag(cont, LV_OBJ_FLAG_SCROLLABLE);
    return true;
}

// Once a pushed box has its content: gridnav brought its first button into view
// as that was made. A box with one (a text and its Close button) goes back to
// its top, to be read from there; the keys scroll it (lv_gridnav.c). With more
// buttons the first one stays in view: Enter would press it unseen.
static void nav_box_opened(lv_obj_t *box) {
    int stops = 0;
    for (uint32_t i = 0; i < lv_obj_get_child_count(box); i++) {
        lv_obj_t *child = lv_obj_get_child(box, i);
        if (!lv_obj_has_flag(child, LV_OBJ_FLAG_HIDDEN) &&
            lv_obj_has_flag(child, (lv_obj_flag_t)(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_CLICK_FOCUSABLE))) stops++;
    }
    if (stops == 1) lv_obj_scroll_to_y(box, 0, LV_ANIM_OFF);
}

// Arm a scope: add it to the focus group, focus it, and attach gridnav. This is
// the exact, proven sequence the old _nav_setup used. preserve_scroll matters
// when re-entering a scrolled list (resume / row-select): add to the group and
// focus BEFORE lv_gridnav_add so the FOCUSED event doesn't snap to child 0, then
// focus a child in view instead of scrolling back to the top.
//
// No scope may leave the group while it has the focus: LVGL then focuses the
// object before it in the group, and a button that gets the focus scrolls itself
// into view (the last row of the list just covered, for one). So the scope that
// goes is taken out after the one that comes has been installed (_nav_push,
// _nav_pop), and one that is in the group already is not added again
// (lv_group_add_obj takes it out first).
static void nav_install(NavScope *s, bool preserve_scroll) {
    if (!s || !s->cont || !lv_obj_is_valid(s->cont)) return;
    lv_group_t *group = lv_group_get_default();
    bool in_group = lv_obj_get_group(s->cont) == group;
    if (preserve_scroll) {
        if (!in_group) lv_group_add_obj(group, s->cont);
        lv_group_focus_obj(s->cont);
        lv_gridnav_add(s->cont, s->flags);
        nav_focus_in_view(s->cont, s->focused);
    } else {
        lv_gridnav_add(s->cont, s->flags);
        if (!in_group) lv_group_add_obj(group, s->cont);
        lv_group_focus_obj(s->cont);
    }
    s->armed = true;
}

// Reset the whole nav stack (app exit / full teardown). Mirrors the old
// _nav_clear's immediate gridnav removal, applied to every live scope.
// Registered under both _nav_clear (back-compat) and _nav_reset.
static int lua_nav_reset(lua_State *L) {
    (void)L;
    // Release the messenger's gridnav edge-lock — a full nav teardown means we're
    // leaving that scope (view swap or app exit); never let the global flag leak
    // into another app's gridnav. (See lv_gridnav.c MESHPUNK.)
    extern bool meshpunk_gridnav_edge_lock;
    meshpunk_gridnav_edge_lock = false;
    flush_pending_gridnav();
    nav_check_valid();
    for (int i = 0; i < nav_depth; i++) {
        if (nav_stack[i].cont && lv_obj_is_valid(nav_stack[i].cont)) {
            lv_gridnav_remove(nav_stack[i].cont);
        }
        nav_stack[i].cont = NULL;
        nav_stack[i].armed = false;
        nav_back_release(&nav_stack[i]);
    }
    nav_depth = 0;
    return 0;
}

// ── Nav-scope services for the input layer (declared in input/input_ui.h) ──
// The indev callbacks moved to input_ui.cpp; the NavScope stack stays here.

// Housekeeping at the top of every indev read.
void nav_input_tick_begin(void) {
  flush_pending_gridnav();
  nav_check_valid();
  NavScope *top = nav_top();
  if (top && top->opening) {
    top->opening = false;
    nav_box_opened(top->cont);
  }
}

// ── Re-enable gridnav on trackball input (top scope only) ──
void nav_rearm_on_trackball(void) {
  NavScope *kb_top = nav_top();
  if (kb_top && kb_top->cont &&
      lv_obj_is_valid(kb_top->cont) && !kb_top->armed) {
    uint32_t cnt = lv_obj_get_child_count(kb_top->cont);
    for (uint32_t i = 0; i < cnt; i++) {
      lv_obj_remove_state(lv_obj_get_child(kb_top->cont, i),
                          LV_STATE_FOCUSED | LV_STATE_FOCUS_KEY | LV_STATE_EDITED);
    }
    lv_group_focus_obj(kb_top->cont);
    lv_gridnav_add(kb_top->cont, kb_top->flags);
    kb_top->armed = true;
    nav_focus_in_view(kb_top->cont, NULL);
  }
}

// Touch disarms gridnav on the top scope so the finger scrolls instead of
// moving focus; the trackball re-arms it (above).
void nav_disarm_on_touch(void) {
  NavScope *tp_top = nav_top();
  if (tp_top && tp_top->cont && tp_top->armed) {
    uint32_t cnt = lv_obj_get_child_count(tp_top->cont);
    for (uint32_t i = 0; i < cnt; i++) {
      lv_obj_remove_state(lv_obj_get_child(tp_top->cont, i),
                          LV_STATE_FOCUSED | LV_STATE_FOCUS_KEY);
    }
    lv_gridnav_remove(tp_top->cont);
    tp_top->armed = false;
  }
}


// Setup Serial Protocol

void handleWebSerialCommands() {
  if (Serial.available()) {
    String cmd = Serial.readStringUntil('\n');
    cmd.trim();

    if (cmd.startsWith("READ ")) {
      String path = cmd.substring(5);
      File f = LittleFS.open(path, "r");
      if (!f) {
        SLog.println("ERR: Cannot open file");
        return;
      }

      while (f.available()) {
        Serial.write(f.read());
      }
      f.close();
      SLog.println(); // newline after file content
      SLog.println("OK");
    }

    else if (cmd.startsWith("WRITE ")) {
      String path = cmd.substring(6);
      File f = LittleFS.open(path, "w");
      if (!f) {
        SLog.println("ERR: Cannot open file for writing");
        return;
      }

      while (!Serial.available()); // wait for next line (start of file content)
      String content = Serial.readStringUntil(0x1A); // end with CTRL+Z (ASCII 26)
      f.print(content);
      f.close();
      SLog.println("OK");
    }

    else if (cmd.startsWith("LS")) {
      File root = LittleFS.open("/lua");
      File file = root.openNextFile();
      while (file) {
        SLog.println(file.name());
        file = root.openNextFile();
      }
      SLog.println("OK");
    }

    else if (cmd == "REBOOT") {
      SLog.println("REBOOTING...");
      ESP.restart();
    }

    else {
      SLog.println("ERR: Unknown command");
    }
  }
}

// The emoji imgfont every style points at; theme_font.cpp swaps its ->fallback
// to splice runtime TTFs into the chain (emoji -> TTF -> montserrat). NULL
// until setupLvgl(); may equal &lv_font_montserrat_14 (const — never written)
// when emoji-font creation failed, which disables the splice.
lv_font_t *g_ui_font = nullptr;

// Setup LVGL
void setupLvgl() {

  // [COMMENTED OUT] Single full-frame PSRAM buffer — caused DMA assert failure
  // because PSRAM is not DMA-accessible on ESP32-S3. Replaced with double
  // buffers allocated from internal DMA-capable RAM (Option B).
  //#define LVGL_BUFFER_SIZE (TFT_WIDTH * TFT_HEIGHT * sizeof(lv_color_t))
  //
  //static uint8_t *buf = (uint8_t *)ps_malloc(LVGL_BUFFER_SIZE);
  //if (!buf) {
  //  SLog.println("Memory allocation failed!");
  //  delay(5000);
  //  assert(buf);
  //}

  // Apply the persisted orientation now — after the prefs load, before any
  // LVGL geometry exists. Until here the panel ran the native landscape so
  // the boot splash stayed upright through the whole bring-up; this clears
  // it to black and LVGL's first frame follows in the oriented geometry.
  display_dev_set_orientation(display_orientation);

#define BUF_LINES 48
  const size_t BUF_SIZE =
      (size_t)display_dev_width() * BUF_LINES * sizeof(lv_color_t);

  static uint8_t *buf1 = (uint8_t *)ps_malloc(BUF_SIZE);
  static uint8_t *buf2 = (uint8_t *)ps_malloc(BUF_SIZE);
  if (!buf1 || !buf2) {
    SLog.println("LVGL buffer allocation failed!");
    delay(5000);
    assert(buf1 && buf2);
  }

  // LVGL's small-block pool (lv_mem_psram.c), before LVGL's first allocation.
  if (lv_mem_small_pool_create()) {
    SLog.printf("[lv_small] pool %uKB for requests of up to %u bytes\n",
                (unsigned)(LV_MEM_SMALL_POOL_BYTES / 1024), (unsigned)LV_MEM_SMALL_MAX);
  } else {
    SLog.printf("[lv_small] FAIL: no PSRAM block of %uKB for the pool (largest free %uKB); LVGL allocates from the PSRAM heap\n",
                (unsigned)(LV_MEM_SMALL_POOL_BYTES / 1024),
                (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) / 1024));
  }

  lv_init();

  // Create a default group for focusable objects
  lv_group_t *default_group = lv_group_create();
  lv_group_set_default(default_group);

  // Create a display
  lv_display_t *disp = lv_display_create(display_dev_width(), display_dev_height());

  // Set theme. Emoji font wraps montserrat_14 as fallback so ASCII/Latin still
  // render from the bitmap font; codepoints >= 0x2600 are loaded as PNGs from
  // S:/emoji/<hex>.png on the SD card.
  static lv_font_t * ui_font = emoji_font_create(16, &lv_font_montserrat_14);
  if (!ui_font) ui_font = (lv_font_t *)&lv_font_montserrat_14;
  g_ui_font = ui_font;   // theme_font.cpp splices runtime TTFs via ->fallback

  lv_theme_t *custom_theme = lv_theme_meshpunk_init(
    disp,
    lv_color_make(0x10, 0x10, 0x10),   // Primary color
    lv_color_make(0x30, 0x30, 0x30),   // Secondary color
    true,                              // Dark mode
    ui_font                            // Font (emoji + ASCII fallback)
  );
  
  lv_disp_set_theme(disp, custom_theme);

  // Force the emoji font onto the active screen so all descendants (including
  // luavgl-created labels) inherit it. The theme sets it on a style object,
  // but inheritance can be shadowed by other styles — setting it as a local
  // property on the screen guarantees it's the default for every child.
  lv_obj_set_style_text_font(lv_display_get_screen_active(disp), ui_font, 0);

  lv_display_set_buffers(disp, buf1, buf2, BUF_SIZE,
                         LV_DISPLAY_RENDER_MODE_PARTIAL);

  // Set display properties
  lv_display_set_flush_cb(disp, disp_flush_cb);
  lv_display_set_rotation(disp, LV_DISPLAY_ROTATION_0);

  // Register the input devices (touch pointer + keypad when present)
  input_ui_setup_indevs(disp);
}

// LVGL UI elements
static lv_obj_t *label;

// Event handler for button
static void btn_event_handler(lv_event_t *e) {
  lv_event_code_t code = lv_event_get_code(e);
  if (code == LV_EVENT_CLICKED) {
    lv_label_set_text(label, "Button was clicked!");
  }
}

// Create a simple UI
void createUI() {
}

// HTTP fetch function for Lua
static int lua_wifi_fetch(lua_State *L) {
  const char *url = luaL_checkstring(L, 1);
  const char *method = luaL_optstring(L, 2, "GET");

  // Parse headers if provided (table)
  lua_newtable(L); // Create result table

  if (!net_is_up()) {
    lua_pushboolean(L, 0); // success = false
    lua_setfield(L, -2, "success");

    lua_pushstring(L, "not connected");
    lua_setfield(L, -2, "error");

    return 1;
  }

  HTTPClient http;
  http.begin(url);

  // Add headers if available (3rd parameter is a table)
  if (!lua_isnoneornil(L, 3) && lua_istable(L, 3)) {
    lua_pushnil(L); // First key
    while (lua_next(L, 3) != 0) {
      // Key at -2, value at -1
      if (lua_isstring(L, -2) && lua_isstring(L, -1)) {
        const char *headerName = lua_tostring(L, -2);
        const char *headerValue = lua_tostring(L, -1);
        http.addHeader(headerName, headerValue);
      }
      lua_pop(L, 1); // Remove value, keep key for next iteration
    }
  }

  int httpCode = 0;
  String payload = "";

  if (strcmp(method, "GET") == 0) {
    httpCode = http.GET();
  } else if (strcmp(method, "POST") == 0) {
    const char *body = luaL_optstring(L, 4, "");
    httpCode = http.POST(body);
  } else if (strcmp(method, "PUT") == 0) {
    const char *body = luaL_optstring(L, 4, "");
    httpCode = http.PUT(body);
  } else if (strcmp(method, "DELETE") == 0) {
    httpCode = http.sendRequest("DELETE");
  } else {
    // Unknown method
    lua_pushboolean(L, 0); // success = false
    lua_setfield(L, -2, "success");

    lua_pushstring(L, "Unsupported HTTP method");
    lua_setfield(L, -2, "error");

    http.end();
    return 1;
  }

  if (httpCode > 0) {
    // HTTP header has been sent and server response header has been handled
    payload = http.getString();

    lua_pushboolean(L, 1); // success = true
    lua_setfield(L, -2, "success");

    lua_pushinteger(L, httpCode);
    lua_setfield(L, -2, "status");

    lua_pushstring(L, payload.c_str());
    lua_setfield(L, -2, "body");
  } else {
    lua_pushboolean(L, 0); // success = false
    lua_setfield(L, -2, "success");

    lua_pushstring(L, http.errorToString(httpCode).c_str());
    lua_setfield(L, -2, "error");
  }

  http.end();
  return 1; // Return the result table
}

// _wifi_download_file(url, filepath) -> {success=bool, error=string|nil, size=int|nil}
// Downloads binary data directly to a file, bypassing Lua strings (which truncate at null bytes).
// filepath uses S:/L: prefix convention (see meshpunk_fs).
// A chunked response (Transfer-Encoding: chunked) is decoded: only the body
// data reaches the file, and the download ends at the zero-size chunk.
// A body with a known length is refused ("Not enough free space") before any
// byte is written when the target drive has less than length + 16KB free; a
// short file write mid-body fails with "Disk full". Either way the partial
// file is left for the caller to remove.
//
// The HTTPClient (and its TLS session) persists between calls: consecutive
// downloads from the same host reuse the socket and skip DNS + TCP + TLS
// setup (~1-2s per https request — the bulk of a map tile's total cost).
// Call _wifi_download_end() when a burst finishes to drop the socket and
// free the TLS buffers (~45KB internal RAM).
static HTTPClient *s_dl_http = nullptr;
static uint8_t *s_dl_buf = nullptr;  // PSRAM transfer buffer, allocated once
static const size_t DL_BUF_SIZE = 4096;

// Incremental decoder for a chunked HTTP body: "<hex size>[;ext]\r\n", that
// many data bytes, "\r\n", repeated until a zero-size chunk. The trailer after
// the zero-size chunk is not read.
struct ChunkDecoder {
  enum State : uint8_t { CK_SIZE, CK_EXT, CK_DATA, CK_CR, CK_LF, CK_END, CK_BAD };
  State state = CK_SIZE;
  uint32_t size = 0;     // CK_SIZE/CK_EXT: chunk size parsed so far; CK_DATA: data bytes left
  bool digits = false;   // CK_SIZE: a hex digit has been seen on this size line
};

// Decodes buf[0..n) in place: data bytes are moved to the front of buf and the
// framing is dropped. Returns the number of data bytes. Bytes after CK_END or
// CK_BAD are ignored.
static int chunk_decode(ChunkDecoder *d, uint8_t *buf, int n) {
  int out = 0;
  int i = 0;
  while (i < n && d->state != ChunkDecoder::CK_END && d->state != ChunkDecoder::CK_BAD) {
    if (d->state == ChunkDecoder::CK_DATA) {
      int run = n - i;
      if ((uint32_t)run > d->size) run = (int)d->size;
      memmove(buf + out, buf + i, run);
      out += run;
      i += run;
      d->size -= run;
      if (d->size == 0) d->state = ChunkDecoder::CK_CR;
      continue;
    }
    uint8_t c = buf[i++];
    switch (d->state) {
      case ChunkDecoder::CK_CR:
        d->state = (c == '\r') ? ChunkDecoder::CK_LF : ChunkDecoder::CK_BAD;
        break;
      case ChunkDecoder::CK_LF:
        if (c == '\n') {
          d->state = ChunkDecoder::CK_SIZE;
          d->size = 0;
          d->digits = false;
        } else {
          d->state = ChunkDecoder::CK_BAD;
        }
        break;
      default: {  // CK_SIZE or CK_EXT
        if (c == '\n') {
          if (!d->digits) d->state = ChunkDecoder::CK_BAD;
          else d->state = d->size ? ChunkDecoder::CK_DATA : ChunkDecoder::CK_END;
        } else if (d->state == ChunkDecoder::CK_EXT || c == '\r' || c == ' ' || c == '\t') {
          // chunk extension text, or whitespace / CR before the LF
        } else if (c == ';') {
          d->state = ChunkDecoder::CK_EXT;
        } else {
          int v = (c >= '0' && c <= '9') ? c - '0'
                : (c >= 'a' && c <= 'f') ? c - 'a' + 10
                : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
          if (v < 0 || d->size > 0x07FFFFFF) {
            d->state = ChunkDecoder::CK_BAD;
          } else {
            d->size = d->size * 16 + (uint32_t)v;
            d->digits = true;
          }
        }
        break;
      }
    }
  }
  return out;
}

static void wifi_dl_client_close() {
  if (!s_dl_http) return;
  s_dl_http->setReuse(false);  // make end() actually drop the socket
  s_dl_http->end();
  delete s_dl_http;
  s_dl_http = nullptr;
}

static bool wifi_dl_client_open(const char *url) {
  if (!s_dl_http) {
    s_dl_http = new HTTPClient();
    s_dl_http->setUserAgent("meshpunk/1.0");
    s_dl_http->setReuse(true);
    // GitHub release assets answer with a 302 to their storage host.
    s_dl_http->setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
    // Kept across begin(); HTTPClient clears the value before each request.
    static const char *dl_headers[] = { "Transfer-Encoding" };
    s_dl_http->collectHeaders(dl_headers, 1);
  }
  return s_dl_http->begin(url);
}

// A download that failed: success=false and the error in the result table
// on top of the stack.
static int wifi_dl_fail(lua_State *L, const char *err) {
  lua_pushboolean(L, 0);
  lua_setfield(L, -2, "success");
  lua_pushstring(L, err);
  lua_setfield(L, -2, "error");
  return 1;
}

// WiFi modem sleep off for the lifetime of the object: the constructor calls
// wifi_radio_awake_begin(), the destructor wifi_radio_awake_end()
// (radio/wifi_radio.h, which states when the mode is left unchanged).
struct WifiSleepOff {
  WifiSleepOff()  { wifi_radio_awake_begin(); }
  ~WifiSleepOff() { wifi_radio_awake_end(); }
  WifiSleepOff(const WifiSleepOff&) = delete;
  WifiSleepOff& operator=(const WifiSleepOff&) = delete;
};

static int lua_wifi_download_file(lua_State *L) {
  const char *url = luaL_checkstring(L, 1);
  const char *filepath = luaL_checkstring(L, 2);

  lua_newtable(L);

  if (!net_is_up()) {
    wifi_dl_client_close();
    return wifi_dl_fail(L, "not connected");
  }

  // Modem sleep stays off until this call returns (every return path below).
  WifiSleepOff sleep_off;

  if (!s_dl_buf) {
    s_dl_buf = (uint8_t *)heap_caps_malloc(DL_BUF_SIZE,
                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_dl_buf) return wifi_dl_fail(L, "Buffer alloc failed");
  }

  if (!wifi_dl_client_open(url)) {
    wifi_dl_client_close();
    return wifi_dl_fail(L, "Bad URL");
  }

  int httpCode = s_dl_http->GET();

  // Negative code on a kept-alive client usually means the server closed the
  // idle socket — rebuild the connection and retry once.
  if (httpCode < 0) {
    wifi_dl_client_close();
    if (wifi_dl_client_open(url)) {
      httpCode = s_dl_http->GET();
    }
  }

  if (httpCode != 200) {
    char msg[64];
    if (httpCode > 0) {
      snprintf(msg, sizeof(msg), "HTTP %d", httpCode);
    } else {
      snprintf(msg, sizeof(msg), "%s (%d)", s_dl_http->errorToString(httpCode).c_str(), httpCode);
    }
    s_dl_http->end();
    return wifi_dl_fail(L, msg);
  }

  // Transfer-Encoding overrides any Content-Length (RFC 7230 3.3.3).
  const bool chunked =
      s_dl_http->header("Transfer-Encoding").equalsIgnoreCase("chunked");
  int len = chunked ? -1 : s_dl_http->getSize();
  WiFiClient *stream = s_dl_http->getStreamPtr();

  if (len > 0) {
    // Known length: refuse before opening the file when it cannot fit. An
    // unmounted drive answers false here and fails at meshpunk_open below.
    MpDrive drive;
    meshpunk_parse_drive(filepath, &drive, false);
    uint64_t free_bytes = 0;
    if (meshpunk_df(drive, NULL, &free_bytes) &&
        (uint64_t)len + 16384 > free_bytes) {
      wifi_dl_client_close();   // unread body: the socket cannot be reused
      return wifi_dl_fail(L, "Not enough free space");
    }
  }

  MeshpunkFile mf = meshpunk_open(filepath, "w", false);
  if (!mf.valid) {
    s_dl_http->end();
    return wifi_dl_fail(L, "Failed to open file for writing");
  }

  // meshpunk_open returns HOLDING the SPI lock for SD paths (meshpunk_close
  // releases it) — fine for quick writes, but holding the shared bus across a
  // whole multi-MB body (e.g. the 3.7MB extended emoji blob) starves the
  // radio and freezes TFT flushes. Yield it between chunks instead — keeping
  // the File open across release/retake is the fs_bridge copy-loop pattern.
  if (mf.is_sd) sd_spi_release();

  int total = 0;
  // Stall detector, not a total-time cap: big files legitimately take longer
  // than any fixed budget, so the deadline resets on every received chunk.
  uint32_t deadline = millis() + 20000;
  ChunkDecoder ck;
  const int expected = len;                 // Content-Length, or -1
  const char *why = "connection closed";    // how the loop left before the whole body
  while (len > 0 || len == -1) {
    if (chunked && (ck.state == ChunkDecoder::CK_END || ck.state == ChunkDecoder::CK_BAD)) break;
    if ((int32_t)(millis() - deadline) >= 0) { why = "no data for 20 s"; break; }
    int avail = stream->available();
    if (avail <= 0) {
      if (!s_dl_http->connected()) { why = "connection closed"; break; }
      delay(1);
      continue;
    }
    // read(buf, n), not readBytes: Stream::readBytes takes one byte per call,
    // and on an HTTPS stream every call runs two mbedtls_ssl_read()s.
    int toRead = (avail < (int)DL_BUF_SIZE) ? avail : (int)DL_BUF_SIZE;
    int rd = stream->read(s_dl_buf, toRead);
    if (rd <= 0) { why = "read failed"; break; }
    int out = chunked ? chunk_decode(&ck, s_dl_buf, rd) : rd;
    if (out > 0) {
      if (mf.is_sd) sd_spi_take();
      errno = 0;
      size_t wr = mf.file.write(s_dl_buf, out);
      int wr_errno = errno;
      if (wr != (size_t)out) {
        // Short write. meshpunk_close releases the SPI lock taken above; the
        // unread body makes the socket unusable. ENOSPC = the filesystem
        // found no free space; any other errno is a failed write.
        meshpunk_close(mf);
        wifi_dl_client_close();
        char msg[112];
        if (wr_errno == ENOSPC) {
          snprintf(msg, sizeof(msg), "Disk full (after %d bytes)", total + (int)wr);
        } else {
          snprintf(msg, sizeof(msg), "Write failed after %d bytes: %s (errno %d)",
                   total + (int)wr, wr_errno ? strerror(wr_errno) : "no error code", wr_errno);
        }
        return wifi_dl_fail(L, msg);
      }
      if (mf.is_sd) sd_spi_release();
    }
    total += out;
    if (len > 0) len -= rd;
    deadline = millis() + 20000;   // progress made — reset the stall clock
  }

  if (mf.is_sd) sd_spi_take();   // rebalance for meshpunk_close's release
  meshpunk_close(mf);

  if (len > 0) {
    // Short read: deadline hit or connection lost mid-body. The file is
    // truncated and the keep-alive framing is unusable — drop the socket and
    // report failure so the caller can retry.
    wifi_dl_client_close();
    char msg[96];
    snprintf(msg, sizeof(msg), "Truncated download (%d of %d bytes: %s)", total, expected, why);
    return wifi_dl_fail(L, msg);
  }

  if (chunked && ck.state != ChunkDecoder::CK_END) {
    // The chunked body stopped before its zero-size chunk (stall, closed
    // connection or malformed framing): the file is incomplete.
    wifi_dl_client_close();
    char msg[96];
    if (ck.state == ChunkDecoder::CK_BAD) {
      snprintf(msg, sizeof(msg), "Bad chunked encoding (after %d bytes)", total);
    } else {
      snprintf(msg, sizeof(msg), "Truncated download (%d bytes: %s)", total, why);
    }
    return wifi_dl_fail(L, msg);
  }

  if (len == -1) {
    // No Content-Length: a close-delimited body was read until close/stall,
    // and a chunked body's trailer is left unread, so this connection can't
    // be trusted for another request.
    wifi_dl_client_close();
  } else {
    s_dl_http->end();  // keeps the socket alive when the server allows reuse
  }

  lua_pushboolean(L, 1);
  lua_setfield(L, -2, "success");
  lua_pushinteger(L, total);
  lua_setfield(L, -2, "size");
  return 1;
}

// _wifi_download_end() — close the persistent download connection and free
// its TLS buffers. Call when a download burst finishes; no-op when closed.
static int lua_wifi_download_end(lua_State *L) {
  wifi_dl_client_close();
  return 0;
}

// Wired Ethernet, on boards with a port (_device_caps().eth).
// _eth_get_enabled() -> enabled, state ("off" | "nolink" | "link" |
// "connected"), ip.
static int lua_eth_get_enabled(lua_State *L) {
  lua_pushboolean(L, eth_enabled_pref);
  const char *state = "off";
  if (ethernet_started())
    state = ethernet_connected() ? "connected" : (ethernet_link() ? "link" : "nolink");
  lua_pushstring(L, state);
  lua_pushstring(L, ethernet_connected() ? ethernet_ip().toString().c_str() : "");
  return 3;
}

// _eth_set_enabled(on): starts or stops the port now and persists the choice.
static int lua_eth_set_enabled(lua_State *L) {
  eth_enabled_pref = lua_toboolean(L, 1);
  if (eth_enabled_pref) ethernet_begin(); else ethernet_end();
  firmware_prefs_save();
  return 0;
}

// ── Raw packet capture (Packets monitor app) ─────────────────────────
// Arm/disarm the capture ring. Allocating on arm and freeing on disarm keeps
// the ~14KB out of PSRAM whenever nothing is watching.
// Usage: local ok = _mesh_pkt_capture(true)
static int lua_mesh_pkt_capture(lua_State *L) {
  bool on = lua_toboolean(L, 1);
  MESH_LOCK();
  bool ok = true;
  if (on) ok = rcap::start(); else rcap::stop();
  MESH_UNLOCK();
  lua_pushboolean(L, ok);
  return 1;
}

// Drain up to `max` captured frames, oldest first.
// Usage: local pkts, dropped = _mesh_pkt_poll(32)
// Each entry: { seq, ts, ms, dir, parsed, snr, rssi, score, len, hash, raw }
// dir is "rx" / "tx" / "txfail"; score is nil when the hook had none; hash is
// nil on an unparsed frame; raw is the full wire frame as a hex string.
static int lua_mesh_pkt_poll(lua_State *L) {
  int max = (int)luaL_optinteger(L, 1, 32);
  if (max < 1) max = 1;
  if (max > PKT_CAP_RING_SIZE) max = PKT_CAP_RING_SIZE;

  lua_newtable(L);
  int out = 0;

  MESH_LOCK();
  uint32_t dropped = rcap::take_dropped();

  PktCapture e;
  // Copy out of the ring before touching Lua: a lua_* call can longjmp on
  // OOM, and the radio core must never find a half-consumed ring.
  while (out < max && rcap::pop_oldest(&e)) {
    MESH_UNLOCK();

    char raw_hex[MAX_TRANS_UNIT * 2 + 1];
    mesh::Utils::toHex(raw_hex, e.raw, e.len);   // toHex null-terminates

    lua_newtable(L);
    lua_pushinteger(L, e.seq);           lua_setfield(L, -2, "seq");
    lua_pushinteger(L, e.ts);            lua_setfield(L, -2, "ts");
    lua_pushinteger(L, e.ms);            lua_setfield(L, -2, "ms");
    lua_pushstring(L, e.dir == PKT_CAP_DIR_TX ? "tx"
                    : e.dir == PKT_CAP_DIR_TX_FAIL ? "txfail" : "rx");
                                         lua_setfield(L, -2, "dir");
    lua_pushboolean(L, e.parsed);        lua_setfield(L, -2, "parsed");
    lua_pushinteger(L, e.len);           lua_setfield(L, -2, "len");
    lua_pushstring(L, raw_hex);          lua_setfield(L, -2, "raw");

    if (e.dir == PKT_CAP_DIR_RX) {
      lua_pushnumber(L, e.snr_q4 / 4.0f); lua_setfield(L, -2, "snr");
      lua_pushinteger(L, e.rssi);         lua_setfield(L, -2, "rssi");
    }
    if (e.score_q10 >= 0) {
      lua_pushnumber(L, e.score_q10 / 1000.0f); lua_setfield(L, -2, "score");
    }
    if (e.parsed) {
      char hash_hex[MAX_HASH_SIZE * 2 + 1];
      mesh::Utils::toHex(hash_hex, e.hash, MAX_HASH_SIZE);
      lua_pushstring(L, hash_hex);        lua_setfield(L, -2, "hash");
    }

    lua_rawseti(L, -2, ++out);
    MESH_LOCK();
  }
  MESH_UNLOCK();

  lua_pushinteger(L, dropped);
  return 2;
}

// Node positions per protocol, read from FILES — so the Map can draw both
// protocols at once, no matter which protocol is running this boot.
//   _map_nodes("meshcore") -> contacts.bin + contacts_arch.bin (143-byte
//     records, last record per pubkey wins; gps stored in 1e-6 degrees)
//   _map_nodes("<proto>")  -> <prefix>/<proto>/peers text records
//     (lat/lon in 1e-7 degrees, ptime = our clock when heard)
// Each entry: { name, lat, lon, heard } — only nodes WITH a position.
// (A named function, not a registration lambda: lua_register is a macro and
// the brace-initializers/multi-declarations here would split its arguments.)
static int lua_map_nodes(lua_State *L) {
  const char* proto = luaL_checkstring(L, 1);
  lua_newtable(L);
  fs::FS* fs = mstore::storage();
  if (!fs || !proto[0]) return 1;
  for (const char* c = proto; *c; c++) {
    if (!((*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '_'))
      return 1;   // path-safe ids only
  }
  bool is_sd = (fs != &LittleFS);
  int out = 0;

  if (strcmp(proto, "meshcore") == 0) {
    // pubkey32 | name32 | type1 flags1 plen1 | path64 | advert u32 |
    // lat i32 | lon i32  (serialize_contact, meshcore package punkmesh.cpp)
    struct Rec { uint64_t k; char name[32]; int32_t lat; int32_t lon; uint32_t ts; };
    const int MAXN = 400;
    Rec* recs = (Rec*)heap_caps_malloc(sizeof(Rec) * MAXN,
                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!recs) return 1;
    int n = 0;
    const char* files[2] = { "/contacts.bin", "/contacts_arch.bin" };
    if (is_sd) sd_spi_take();
    for (int fi = 0; fi < 2; fi++) {
      String path = mstore::prefix() + files[fi];
      File f = fs->open(path.c_str(), "r");
      if (!f) continue;
      uint8_t rec[143];
      int iter = 0;
      while (f.available() >= 143) {
        if (f.read(rec, 143) != 143) break;
        uint64_t k; memcpy(&k, rec, 8);
        int slot = -1;
        for (int i = 0; i < n; i++) if (recs[i].k == k) { slot = i; break; }
        if (slot < 0) { if (n >= MAXN) continue; slot = n++; recs[slot].k = k; }
        memcpy(recs[slot].name, rec + 32, 31); recs[slot].name[31] = 0;
        memcpy(&recs[slot].ts,  rec + 131, 4);
        memcpy(&recs[slot].lat, rec + 135, 4);
        memcpy(&recs[slot].lon, rec + 139, 4);
        if (is_sd && ++iter % 64 == 0) { sd_spi_release(); vTaskDelay(1); sd_spi_take(); }
      }
      f.close();
    }
    if (is_sd) sd_spi_release();
    for (int i = 0; i < n; i++) {
      if (recs[i].lat == 0 && recs[i].lon == 0) continue;
      lua_newtable(L);
      lua_pushstring(L, recs[i].name);       lua_setfield(L, -2, "name");
      lua_pushnumber(L, recs[i].lat / 1e6);  lua_setfield(L, -2, "lat");
      lua_pushnumber(L, recs[i].lon / 1e6);  lua_setfield(L, -2, "lon");
      lua_pushinteger(L, recs[i].ts);        lua_setfield(L, -2, "heard");
      lua_rawseti(L, -2, ++out);
    }
    heap_caps_free(recs);
    return 1;
  }

  // Protocol-module peers file (text records, "---" terminated).
  String path = mstore::prefix() + "/" + proto + "/peers";
  if (is_sd) sd_spi_take();
  File f = fs->open(path.c_str(), "r");
  if (f) {
    char name[40] = {0};
    char id[16] = {0};
    long lat = 0;
    long lon = 0;
    uint32_t heard = 0;
    uint32_t ptime = 0;
    uint32_t prec = 0;
    char line[96];
    while (f.available()) {
      int len = 0;
      while (f.available() && len < (int)sizeof(line) - 1) {
        char ch = f.read();
        if (ch == '\n' || ch == '\r') break;
        line[len++] = ch;
      }
      line[len] = '\0';
      if (len == 0) continue;
      if (!strcmp(line, "---")) {
        if (lat || lon) {
          lua_newtable(L);
          lua_pushstring(L, name[0] ? name : id);    lua_setfield(L, -2, "name");
          lua_pushnumber(L, lat / 1e7);              lua_setfield(L, -2, "lat");
          lua_pushnumber(L, lon / 1e7);              lua_setfield(L, -2, "lon");
          lua_pushinteger(L, ptime ? ptime : heard); lua_setfield(L, -2, "heard");
          if (prec >= 1 && prec <= 31) {
            lua_pushinteger(L, prec);                lua_setfield(L, -2, "prec");
          }
          lua_rawseti(L, -2, ++out);
        }
        name[0] = 0; id[0] = 0; lat = 0; lon = 0; heard = 0; ptime = 0; prec = 0;
        continue;
      }
      char* eq = strchr(line, '=');
      if (!eq) continue;
      *eq = '\0';
      const char* k = line;
      const char* v = eq + 1;
      if      (!strcmp(k, "num"))   snprintf(id, sizeof(id), "!%s", v);
      else if (!strcmp(k, "long"))  { strncpy(name, v, sizeof(name) - 1); name[sizeof(name) - 1] = 0; }
      else if (!strcmp(k, "lat"))   lat = strtol(v, nullptr, 10);
      else if (!strcmp(k, "lon"))   lon = strtol(v, nullptr, 10);
      else if (!strcmp(k, "heard")) heard = (uint32_t)strtoul(v, nullptr, 10);
      else if (!strcmp(k, "ptime")) ptime = (uint32_t)strtoul(v, nullptr, 10);
      else if (!strcmp(k, "prec"))  prec = (uint32_t)strtoul(v, nullptr, 10);
    }
    f.close();
  }
  if (is_sd) sd_spi_release();
  return 1;
}

// ── Unread counters (C-side, survive Lua teardown during ELF runs) ──
// The protocol bumps them at RX via the host api (unread_bump_*); Lua only
// reads/clears. messages.lua wraps them so the topbar/Messenger API holds.

// Usage: local n = _mesh_unread_total()
static int lua_mesh_unread_total(lua_State *L) {
  // mstore-direct: the topbar polls this under every protocol.
  MESH_LOCK();
  uint32_t n = mstore::unread_total();
  MESH_UNLOCK();
  lua_pushinteger(L, (lua_Integer)n);
  return 1;
}

// ── Notification history (C-side generic store, survives Lua teardown) ──
// Thin wrappers over the notify.cpp ring (its own mutex — no MESH_LOCK).
// The topbar polls _notify_log_unseen for the bell badge and renders the
// drop-down list from _notify_log_get.

// Usage: local n = _notify_log_unseen()
static int lua_notify_log_unseen(lua_State *L) {
  lua_pushinteger(L, notify_log_unseen());
  return 1;
}

// Usage: local list = _notify_log_get()  -- { {text=, ts=}, ... } newest-first
static int lua_notify_log_get(lua_State *L) {
  lua_newtable(L);
  int n = notify_log_count();
  for (int i = 0; i < n; i++) {
    uint32_t ts = 0;
    char buf[192];
    if (!notify_log_get(i, &ts, buf, sizeof(buf))) break;
    lua_newtable(L);
    lua_pushstring(L, buf);
    lua_setfield(L, -2, "text");
    lua_pushinteger(L, (lua_Integer)ts);
    lua_setfield(L, -2, "ts");
    lua_rawseti(L, -2, i + 1);
  }
  return 1;
}

// Usage: _notify_log_seen()  -- zero the unseen counter, keep the list
static int lua_notify_log_seen(lua_State *L) {
  notify_log_seen();
  return 0;
}

// Usage: _notify_log_clear()  -- empty the list
static int lua_notify_log_clear(lua_State *L) {
  notify_log_clear();
  return 0;
}

// Configure the max records retained per message log file.
// Usage: _mesh_set_max_messages(100)
static int lua_mesh_set_max_messages(lua_State *L) {
  int n = luaL_checkinteger(L, 1);
  MESH_LOCK();
  mstore::set_max_messages(n);
  MESH_UNLOCK();
  lua_pushboolean(L, 1);
  return 1;
}

// ── Storage bridge: Lua → C++ ────────────────────────────────────

// The protocol's contact saves follow the store's write queue: its flush
// time in seconds while the queue runs, 0 when it does not (set_config key
// "sd_wear"; protocols without the key ignore it).
static void wear_forward_to_protocol() {
  const LoraProtoOps* ops = lora_slot_ops();
  if (!ops->set_config) return;
  char b[12];
  snprintf(b, sizeof(b), "%u", mstore::wear_active() ? (unsigned)mstore::wear_secs() : 0u);
  MESH_LOCK(); ops->set_config("sd_wear", b); MESH_UNLOCK();
}

// The firmware's settings a LoRa protocol is told through its set_config:
// the LoRa row's hooks around every start() of the protocol the slot holds
// (lora_slot.cpp), so a protocol started at any time has them. A protocol
// without a key ignores it.
// Before start(): this board's label (board_pins.h). It names the protocol's
// default node ("Meshpunk <label>") and its BLE model name; a saved node name
// loaded by start() replaces the default.
void lora_forward_before_start(void) {
  const LoraProtoOps* ops = lora_slot_ops();
  if (!ops->set_config) return;
  MESH_LOCK(); ops->set_config("board_label", MESHPUNK_BOARD_LABEL); MESH_UNLOCK();
}

// After start(): the BLE sync backlog cap (a saved setting), the board's
// radiated TX-power cap (a per-board build flag, 20 tdeck / 22 heltec: a
// protocol elf is board-neutral and must not bake it), this board's
// Meshtastic HardwareModel (board_pins.h; mtlite's NodeInfo identity) and the
// SD card wear protection's flush time.
void lora_forward_after_start(void) {
  const LoraProtoOps* ops = lora_slot_ops();
  if (!ops->set_config) return;
  char b[8];
  snprintf(b, sizeof(b), "%u", (unsigned)ble_sync_max_per_channel);
  MESH_LOCK(); ops->set_config("ble_sync_max", b); MESH_UNLOCK();
  snprintf(b, sizeof(b), "%d", (int)MAX_LORA_TX_POWER);
  MESH_LOCK(); ops->set_config("max_tx_dbm", b); MESH_UNLOCK();
  snprintf(b, sizeof(b), "%d", (int)MESHPUNK_MT_HW_MODEL);
  MESH_LOCK(); ops->set_config("hw_model", b); MESH_UNLOCK();
  wear_forward_to_protocol();
}

// Planned restart or power-off: every protocol's lazy saves and state and
// the store's waiting records reach the card, the mesh
// task stops and the card is unmounted. Callers: system_shutdown(), the OTA
// handoff (ota_update.cpp), the _system_reboot binding and the BLE
// protocol's reboot (ble_slot.cpp).
void meshpunk_persist_and_quiesce(const char* why) {
  proto_slot_flush_all();   // every protocol's flush(), under the mesh lock
  mesh_task_paused = true;
  delay(60);   // let an in-flight dispatcher tick finish
  mstore::wear_flush_all();
  if (sd_mounted) {
    sd_spi_take();
    sd_dev_unmount();
    sd_mounted = false;
    sd_spi_release();
  }
  SLog.printf("[POWER] saved and unmounted (%s)\n", why);
}

// Get storage info for the settings UI
// Returns: { type="SD"|"LittleFS", sd_available=bool, use_sd=bool,
//            wear_protect=bool, wear_active=bool, wear_bytes=N,
//            wear_msgs=N, wear_secs=N }
// wear_protect = the saved SD card wear protection choice (it starts at
// boot); wear_active = its block is allocated now; wear_bytes = the PSRAM
// that block takes, measured at boot; wear_msgs = waiting messages that
// start a write; wear_secs = the flush time.
static int lua_storage_get_info(lua_State *L) {
  lua_newtable(L);

  // Current active storage type
  MESH_LOCK();
  bool is_sd = (mstore::storage() != &LittleFS);
  MESH_UNLOCK();
  lua_pushstring(L, is_sd ? "SD" : "LittleFS");
  lua_setfield(L, -2, "type");

  // Is SD card physically present?
  lua_pushboolean(L, sd_mounted ? 1 : 0);
  lua_setfield(L, -2, "sd_available");

  // Is a USB thumb drive mounted? (fileman.drives() gates the U: root on it)
  lua_pushboolean(L, usb_fs_mounted() ? 1 : 0);
  lua_setfield(L, -2, "usb_available");

  // Report actual current state so the toggle matches reality
  lua_pushboolean(L, is_sd ? 1 : 0);
  lua_setfield(L, -2, "use_sd");

  lua_pushboolean(L, sd_wear_pref ? 1 : 0);
  lua_setfield(L, -2, "wear_protect");
  lua_pushboolean(L, mstore::wear_active() ? 1 : 0);
  lua_setfield(L, -2, "wear_active");
  lua_pushinteger(L, (lua_Integer)mstore::wear_bytes());
  lua_setfield(L, -2, "wear_bytes");
  lua_pushinteger(L, MSTORE_WEAR_MSGS);
  lua_setfield(L, -2, "wear_msgs");
  lua_pushinteger(L, (lua_Integer)sd_wear_mins * 60);
  lua_setfield(L, -2, "wear_secs");

  return 1;
}

// _storage_set_wear_protect(on [, minutes]) -> true
// on = the SD card wear protection choice, saved. Off writes everything
// waiting and frees the block at once; on starts at the next boot.
// minutes (1..60) = the flush time for messages and contacts, saved and
// applied at once.
static int lua_storage_set_wear_protect(lua_State *L) {
  bool on = lua_toboolean(L, 1);
  bool has_mins = !lua_isnoneornil(L, 2);
  int mins = has_mins ? (int)luaL_checkinteger(L, 2) : (int)sd_wear_mins;
  luaL_argcheck(L, mins >= 1 && mins <= 60, 2, "minutes must be 1..60");
  sd_wear_pref = on;
  sd_wear_mins = (uint16_t)mins;
  SLog.printf("[STORAGE] SD wear protection: saved %s, %d min\n", on ? "on" : "off", mins);
  if (!on) {
    mstore::wear_off();
  } else if (has_mins) {
    mstore::wear_set_secs((uint32_t)mins * 60);
  }
  wear_forward_to_protocol();
  firmware_prefs_save();
  lua_pushboolean(L, 1);
  return 1;
}

static int lua_emoji_preload(lua_State *L) {
  uint32_t cp = (uint32_t)luaL_checkinteger(L, 1);
  lua_pushboolean(L, emoji_preload(cp));
  return 1;
}

// _emoji_compose(str) -> str: replace known emoji sequences with their PUA
// codepoints (the form the UI renders as one glyph). Returns the input
// unchanged when nothing matched.
static int lua_emoji_compose(lua_State *L) {
  const char *in = luaL_checkstring(L, 1);
  char *out = emoji_compose(in);
  if (out) { lua_pushstring(L, out); free(out); }
  else     { lua_pushvalue(L, 1); }
  return 1;
}

// _emoji_decompose(str) -> str: expand PUA codepoints back to the real
// Unicode sequences (the wire/disk form). Lua uses this to measure the true
// on-wire byte length of composed text before sending.
static int lua_emoji_decompose(lua_State *L) {
  const char *in = luaL_checkstring(L, 1);
  char *out = emoji_decompose(in);
  if (out) { lua_pushstring(L, out); free(out); }
  else     { lua_pushvalue(L, 1); }
  return 1;
}

// _emoji_blob_count() -> int: glyphs in the emoji blob (0 = blob unavailable).
static int lua_emoji_blob_count(lua_State *L) {
  lua_pushinteger(L, (lua_Integer)emoji_blob_count());
  return 1;
}

// _emoji_font_reload([close_only]) -> int: re-open the blob (SD extended set
// preferred) after a download/removal; returns the new glyph count.
// _emoji_font_reload(true) only RELEASES the blob (returns 0) so the caller
// can remove/rename the file on disk, then calls _emoji_font_reload() again.
static int lua_emoji_font_reload(lua_State *L) {
  bool close_only = lua_toboolean(L, 1);
  lua_pushinteger(L, (lua_Integer)emoji_font_reload(close_only));
  return 1;
}

// _emoji_blob_list(start, count) -> array of codepoints (1-based start into
// the blob's sorted index). For the Settings emoji picker's paged grid.
static int lua_emoji_blob_list(lua_State *L) {
  uint32_t total = emoji_blob_count();
  lua_Integer start = luaL_checkinteger(L, 1);
  lua_Integer count = luaL_checkinteger(L, 2);
  if (start < 1) start = 1;
  if (count < 0) count = 0;
  lua_newtable(L);
  int n = 0;
  for (lua_Integer i = 0; i < count; i++) {
    uint32_t idx = (uint32_t)(start - 1 + i);
    if (idx >= total) break;
    lua_pushinteger(L, (lua_Integer)emoji_blob_cp_at(idx));
    lua_rawseti(L, -2, ++n);
  }
  return 1;
}

// Helper: copy a file from one FS to another
// NOTE: If either srcFS or dstFS is SD, the caller must have already called
static bool copyFile(fs::FS &srcFS, const char* srcPath, fs::FS &dstFS, const char* dstPath) {
  if (!srcFS.exists(srcPath)) return false;
  File src = srcFS.open(srcPath);
  if (!src) return false;

  File dst = dstFS.open(dstPath, "w", true);
  if (!dst) { src.close(); return false; }

  uint8_t buf[256];
  while (src.available()) {
    int n = src.read(buf, sizeof(buf));
    if (n > 0) dst.write(buf, n);
  }
  src.close();
  dst.close();
  return true;
}

// ROM tinfl: used by the release build's pack extraction below AND by the
// _inflate Lua binding (every env), through esp_rom's generic miniz.h (the
// P4 ROM carries tinfl too: esp32p4.rom.ld).
#include "miniz.h"

#ifdef MESHPUNK_EMBED_PACK
// ==== Self-contained release build ==========================================
// pack/data_pack.bin (built by make_data_pack.py, linked in via
// board_build.embed_files) carries the whole data/ tree. On first boot with an
// empty filesystem the firmware extracts it into LittleFS, so the app binary
// alone is a complete install: no littlefs payload has to survive a Launcher
// or web-flasher install. Pack format: "MPK1" | u32 version | u32 count |
// u32 index_size, then count entries (u16 path_len | u16 flags | u32 raw_size
// | u32 stored_size | u32 offset | path). flags bit0 = raw DEFLATE, inflated
// with the chip ROM's tinfl; the pack is read in place from mapped flash.
#include "esp_flash.h"
#include "esp_partition.h"
#include "esp_rom_md5.h"   // the ROM's MD5 under the names ESP-IDF 4.4 and 5 share

// Symbol names. The projects' builder (p4/ and s3/, pioarduino's espidf)
// writes an assembly file whose symbols carry the file's name alone
// (data_pack.bin.S in its build directory).
extern const uint8_t data_pack_start[] asm("_binary_data_pack_bin_start");
extern const uint8_t data_pack_end[]   asm("_binary_data_pack_bin_end");

static bool pack_inflate_to_file(const uint8_t *src, size_t stored, File &out, uint32_t raw_size) {
  tinfl_decompressor *inf =
      (tinfl_decompressor *)heap_caps_malloc(sizeof(tinfl_decompressor), MALLOC_CAP_SPIRAM);
  uint8_t *dict = (uint8_t *)heap_caps_malloc(TINFL_LZ_DICT_SIZE, MALLOC_CAP_SPIRAM);
  if (!inf || !dict) {
    free(inf);
    free(dict);
    return false;
  }
  tinfl_init(inf);
  size_t in_pos = 0, dict_pos = 0;
  uint32_t written = 0;
  bool ok = true;
  while (true) {
    size_t in_bytes = stored - in_pos;
    size_t out_bytes = TINFL_LZ_DICT_SIZE - dict_pos;
    // Raw deflate, all input present, 32K wrapping output dictionary.
    tinfl_status st = tinfl_decompress(inf, src + in_pos, &in_bytes, dict, dict + dict_pos, &out_bytes, 0);
    in_pos += in_bytes;
    if (out_bytes) {
      if (out.write(dict + dict_pos, out_bytes) != out_bytes) { ok = false; break; }
      written += out_bytes;
      dict_pos = (dict_pos + out_bytes) & (TINFL_LZ_DICT_SIZE - 1);
      vTaskDelay(1);   // the idle task's tick, per <= 32 KB: see pack_write_file
    }
    if (st == TINFL_STATUS_DONE) break;
    if (st < TINFL_STATUS_DONE) { ok = false; break; }
    if (st == TINFL_STATUS_NEEDS_MORE_INPUT && in_pos >= stored) { ok = false; break; }
  }
  free(inf);
  free(dict);
  return ok && written == raw_size;
}

static void pack_mkdirs(const String &path) {
  for (int i = 1; i < (int)path.length(); i++) {
    if (path[i] == '/') LittleFS.mkdir(path.substring(0, i));
  }
}

// The unpack runs on the loop task (core 0) for a minute or more. ESP-IDF
// 5.5's flash writes do not block (spi_flash cache_utils.c:
// esp_ipc_call_nonblocking, then a busy wait) and a panel flushed without DMA
// does not block either, so without a vTaskDelay(1) per 32 KB written (here
// and in pack_inflate_to_file) and per file (extract_data_pack) core 0's idle
// task would not run and the task watchdog (5 s) would fire. emojis.bin
// alone is 1.4 MB.
static bool pack_write_file(const String &path, const uint8_t *stored, uint32_t stored_size,
                            uint32_t raw_size, uint16_t flags) {
  pack_mkdirs(path);
  // littlefs is copy-on-write: opening with "w" keeps the old blocks
  // referenced until the new file commits, so a rewrite needs the file's
  // full size in free blocks on top of the old copy. Removing first frees
  // them. Safe here because /.pack_version is written last: an interruption
  // anywhere leaves the marker missing and the next boot re-extracts before
  // any pack file is read.
  LittleFS.remove(path);
  File out = LittleFS.open(path, "w", true);
  if (!out) {
    SLog.printf("[PACK] open failed: %s\n", path.c_str());
    return false;
  }
  bool ok = true;
  if (flags & 1) {
    ok = pack_inflate_to_file(stored, stored_size, out, raw_size);
  } else {
    uint32_t w = 0;
    while (w < stored_size) {
      uint32_t n = stored_size - w;
      if (n > 4096) n = 4096;
      if (out.write(stored + w, n) != n) { ok = false; break; }
      w += n;
      if ((w & 0x7FFF) == 0) vTaskDelay(1);   // every 32 KB
    }
  }
  out.close();
  if (!ok) {
    SLog.printf("[PACK] write failed: %s\n", path.c_str());
    LittleFS.remove(path);
  }
  return ok;
}

// Depth-bounded recursive remove (extraction overwrites but never deletes,
// so relocated pack paths need explicit cleanup). depth guards cycles.
static void pack_remove_tree(const String &path, int depth) {
  if (depth <= 0) return;
  File d = LittleFS.open(path);
  if (!d) return;
  if (!d.isDirectory()) { d.close(); LittleFS.remove(path); return; }
  File e = d.openNextFile();
  while (e) {
    String base = e.name();
    int slash = base.lastIndexOf('/');
    if (slash >= 0) base = base.substring(slash + 1);
    bool is_dir = e.isDirectory();
    e.close();
    String child = path + "/" + base;
    if (is_dir) pack_remove_tree(child, depth - 1);
    else        LittleFS.remove(child);
    e = d.openNextFile();
  }
  d.close();
  LittleFS.rmdir(path);
}

// Paths whose contents MOVED in a later pack layout: the old locations are
// removed after a successful (re)extraction, before the version marker.
// 2026-09: protocol settings apps moved into their category folders.
static const char *kPackStalePaths[] = {
  "/lua/apps/Messenger",           // -> Meshcore/Messenger
  "/lua/apps/Settings/Radio",
  "/lua/apps/Settings/Notifications",
  "/lua/apps/Settings/Identity",
  "/lua/apps/Settings/Wireless",   // split into Settings/Wifi + Settings/Ble
  "/lua/apps/MTLite/MTLite Radio",
  "/lua/apps/MTLite/MTLite Notify",
  "/lua/apps/MTLite/MTLite Chat",  // -> MTLite/Messenger
  "/meshpunk/radio_stacks",        // -> /meshpunk/lora_protos (the rename;
                                   //    packages re-extract or reinstall)
  nullptr
};

// Deferred first-boot extraction: set at LittleFS mount time in setup(),
// consumed in setupLuaVGL() once LVGL is up and a splash can be shown.
// Extraction used to run before display init, and the minutes-long dark
// screen made users think the boot hung and power-cycle mid-extract.
// While it is set, setup() loads no protocol module (pack_unpack_ahead);
// setupLuaVGL() restarts the device after a successful unpack.
static bool s_pack_extract_pending = false;

// Progress label on the unpack splash (non-null only while it is showing).
// Updated per file with a synchronous repaint so the count visibly advances.
static lv_obj_t *s_pack_splash_label = nullptr;

static void pack_splash_progress(uint32_t done, uint32_t total) {
  if (!s_pack_splash_label) return;
  lv_label_set_text_fmt(s_pack_splash_label,
      "First-time setup\n\n"
      "Unpacking filesystem: %u / %u\n\n"
      "This can take a few minutes.\n"
      "Do NOT power off or restart.",
      (unsigned)done, (unsigned)total);
  lv_refr_now(NULL);
}

// Extract the embedded pack into LittleFS. The /.pack_version marker (git
// version, injected by make_data_pack.py) is written last and only after a
// clean pass: pack_needs_extract() compares it against the pack's copy, so an
// interrupted extraction retries on the next boot and a firmware update with
// new bundled files re-extracts automatically. Existing files are overwritten;
// runtime-created files (prefs, messages) are not in the pack and survive.
static bool extract_data_pack() {
  const uint8_t *p = data_pack_start;
  const size_t pack_len = (size_t)(data_pack_end - data_pack_start);
  if (pack_len < 16 || memcmp(p, "MPK1", 4) != 0) {
    SLog.println("[PACK] bad magic");
    return false;
  }
  uint32_t version, count, index_size;
  memcpy(&version, p + 4, 4);
  memcpy(&count, p + 8, 4);
  memcpy(&index_size, p + 12, 4);
  if (version != 1 || 16 + (size_t)index_size > pack_len) {
    SLog.println("[PACK] bad header");
    return false;
  }
  SLog.printf("[PACK] extracting %u files to LittleFS...\n", (unsigned)count);
  uint32_t t0 = millis();
  const uint8_t *idx = p + 16;
  const uint8_t *idx_end = idx + index_size;
  uint32_t marker_raw = 0, marker_stored = 0, marker_off = 0;
  uint16_t marker_flags = 0;
  bool have_marker = false, ok = true;
  int done = 0;
  for (uint32_t i = 0; i < count && ok; i++) {
    if (idx + 16 > idx_end) { ok = false; break; }
    uint16_t path_len, flags;
    uint32_t raw_size, stored_size, off;
    memcpy(&path_len, idx, 2);
    memcpy(&flags, idx + 2, 2);
    memcpy(&raw_size, idx + 4, 4);
    memcpy(&stored_size, idx + 8, 4);
    memcpy(&off, idx + 12, 4);
    idx += 16;
    if (idx + path_len > idx_end || (size_t)off + stored_size > pack_len) { ok = false; break; }
    String path;
    path.reserve(path_len);
    for (uint16_t c = 0; c < path_len; c++) path += (char)idx[c];
    idx += path_len;
    if (path == "/.pack_version") {  // marker: written last, see above
      marker_raw = raw_size;
      marker_stored = stored_size;
      marker_off = off;
      marker_flags = flags;
      have_marker = true;
      continue;
    }
    if (!pack_write_file(path, p + off, stored_size, raw_size, flags)) { ok = false; break; }
    done++;
    pack_splash_progress(done, count);
    vTaskDelay(1);   // the idle task's tick per file: see pack_write_file
  }
  if (ok) {
    // Relocated-path cleanup runs before the marker: an interruption here
    // re-extracts (and re-cleans) on the next boot.
    for (int s = 0; kPackStalePaths[s]; s++) {
      if (LittleFS.exists(kPackStalePaths[s])) {
        SLog.printf("[PACK] removing relocated path %s\n", kPackStalePaths[s]);
        pack_remove_tree(String(kPackStalePaths[s]), 4);
      }
    }
  }
  if (ok && have_marker) {
    ok = pack_write_file("/.pack_version", p + marker_off, marker_stored, marker_raw, marker_flags);
    if (ok) done++;
  }
  SLog.printf("[PACK] %s: %d/%u files in %lus\n", ok ? "done" : "FAILED", done, (unsigned)count,
              (unsigned long)((millis() - t0) / 1000));
  return ok;
}

// True when the pack should be unpacked: fresh/wiped filesystem, an
// interrupted extraction, or a firmware update whose bundled files differ
// (marker mismatch). Cheap when up to date: one index scan + small file read.
static bool pack_needs_extract() {
  const uint8_t *p = data_pack_start;
  const size_t pack_len = (size_t)(data_pack_end - data_pack_start);
  if (pack_len < 16 || memcmp(p, "MPK1", 4) != 0) return false;
  uint32_t count, index_size;
  memcpy(&count, p + 8, 4);
  memcpy(&index_size, p + 12, 4);
  if (16 + (size_t)index_size > pack_len) return false;
  const uint8_t *idx = p + 16;
  const uint8_t *idx_end = idx + index_size;
  for (uint32_t i = 0; i < count; i++) {
    if (idx + 16 > idx_end) return false;
    uint16_t path_len, flags;
    uint32_t stored_size, off;
    memcpy(&path_len, idx, 2);
    memcpy(&flags, idx + 2, 2);
    memcpy(&stored_size, idx + 8, 4);
    memcpy(&off, idx + 12, 4);
    idx += 16;
    if (idx + path_len > idx_end) return false;
    if (path_len == 14 && memcmp(idx, "/.pack_version", 14) == 0) {
      if ((flags & 1) || (size_t)off + stored_size > pack_len) return true;
      File f = LittleFS.open("/.pack_version", "r");
      if (!f) return true;
      bool match = ((uint32_t)f.size() == stored_size);
      uint32_t pos = 0;
      while (match && pos < stored_size) {
        uint8_t buf[64];
        int n = f.read(buf, sizeof(buf));
        if (n <= 0 || memcmp(buf, p + off + pos, n) != 0) { match = false; break; }
        pos += n;
      }
      f.close();
      return !match;
    }
    idx += path_len;
  }
  // Pack has no marker (shouldn't happen): fall back to the coarse check so a
  // populated filesystem doesn't re-extract every boot.
  return !LittleFS.exists("/lua/main.lua");
}

// Create a data partition when the table has none. Launcher 2.7.2 OTA installs
// copy only the app, leaving the device without any data partition; without one
// there is nowhere to extract the pack. This appends an "assets" entry into the
// free flash after the last used partition (same 0x8000 table write the
// Launcher itself performs), fixes up the table's MD5 entry, and reboots so the
// bootloader and esp_partition see the new table. Hard guards: only runs when
// NO spiffs/littlefs data partition exists, never moves or resizes existing
// entries, and aborts on anything unexpected. Note the guard is by subtype, so
// a data partition belonging to another firmware also suppresses this.
static void ensure_data_partition() {
  if (esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, NULL))
    return;
  if (esp_partition_find_first(ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x83, NULL))
    return;  // littlefs subtype used by some tools

  uint8_t table[0xC00];
  if (esp_flash_read(NULL, table, 0x8000, sizeof(table)) != ESP_OK) {
    SLog.println("[PART] table read failed");
    return;
  }
  if (table[0] != 0xAA || table[1] != 0x50) {
    SLog.println("[PART] bad table magic");
    return;
  }
  uint32_t flash_size = 0;
  if (esp_flash_get_size(NULL, &flash_size) != ESP_OK || flash_size < 0x800000) {
    SLog.println("[PART] flash size unavailable");
    return;
  }

  int md5_at = -1;
  int end_at = -1;
  uint32_t max_end = 0x10000;
  for (int n = 0; n < (int)sizeof(table); n += 32) {
    uint8_t *e = table + n;
    if (e[0] == 0xEB && e[1] == 0xEB) { md5_at = n; break; }
    if (e[0] == 0xFF && e[1] == 0xFF) { end_at = n; break; }
    if (e[0] != 0xAA || e[1] != 0x50) {
      SLog.println("[PART] unexpected entry, aborting");
      return;
    }
    uint32_t off, sz;
    memcpy(&off, e + 4, 4);
    memcpy(&sz, e + 8, 4);
    if (off + sz > max_end) max_end = off + sz;
  }
  int insert_at = (md5_at >= 0) ? md5_at : end_at;
  if (insert_at < 0 || insert_at + 64 > (int)sizeof(table)) {
    SLog.println("[PART] no room in table");
    return;
  }

  uint32_t part_off = (max_end + 0xFFFF) & ~0xFFFFu;  // 64 KB align
  if (part_off + 0x400000 > flash_size) {             // need >= 4 MB for the data
    SLog.println("[PART] not enough free flash for data partition");
    return;
  }
  uint32_t part_size = flash_size - part_off;
  if (part_size > 0x600000) part_size = 0x600000;  // match normal builds

  if (md5_at >= 0) memmove(table + insert_at + 32, table + insert_at, 32);
  uint8_t *ne = table + insert_at;
  memset(ne, 0, 32);
  ne[0] = 0xAA;
  ne[1] = 0x50;
  ne[2] = 0x01;  // type: data
  ne[3] = 0x82;  // subtype: spiffs
  memcpy(ne + 4, &part_off, 4);
  memcpy(ne + 8, &part_size, 4);
  memcpy(ne + 12, "assets", 6);

  if (md5_at >= 0) {
    int md5_new = insert_at + 32;
    md5_context_t md5ctx;
    esp_rom_md5_init(&md5ctx);
    esp_rom_md5_update(&md5ctx, table, md5_new);
    uint8_t *m = table + md5_new;
    memset(m, 0xFF, 32);
    m[0] = 0xEB;
    m[1] = 0xEB;
    esp_rom_md5_final(m + 16, &md5ctx);
  }

  SLog.printf("[PART] adding assets partition at 0x%06X size 0x%06X, rebooting\n",
              (unsigned)part_off, (unsigned)part_size);
  if (esp_flash_erase_region(NULL, 0x8000, 0x1000) != ESP_OK) {
    SLog.println("[PART] table erase failed");
    return;
  }
  if (esp_flash_write(NULL, table, 0x8000, sizeof(table)) != ESP_OK) {
    SLog.println("[PART] table write failed");
    return;
  }
  delay(100);
  esp_restart();
}
#endif  // MESHPUNK_EMBED_PACK

// True from the LittleFS mount until setupLuaVGL() runs this boot's pack
// unpack (release builds; always false without an embedded pack). setup()
// loads no protocol module while it is true: the drive's copies are the ones
// the unpack replaces, and they can be another firmware generation's builds
// (a drive updated from an ESP-IDF 4.4 release holds generation-0 modules,
// which this firmware's elf_loader refuses).
static bool pack_unpack_ahead() {
#ifdef MESHPUNK_EMBED_PACK
  return s_pack_extract_pending;
#else
  return false;
#endif
}

// _inflate(data [, max_out]) -> data | data, true | nil, err
// One-shot decompressor over the ROM's tinfl, for Lua (the Web app's gzip
// transfer decoding). Accepts a gzip stream (header fields skipped,
// trailer ignored), a zlib stream, or raw DEFLATE. Output lives in PSRAM
// and grows up to max_out (default 3MB). A second result of true means
// the output is partial: the cap was hit, or the stream ended early /
// went bad after producing data.
static int lua_inflate(lua_State *L) {
  size_t in_len = 0;
  const uint8_t *in = (const uint8_t *)luaL_checklstring(L, 1, &in_len);
  size_t max_out = (size_t)luaL_optinteger(L, 2, 3 * 1024 * 1024);
  uint32_t flags = 0;

  if (in_len >= 2 && in[0] == 0x1F && in[1] == 0x8B) {
    if (in_len < 10) { lua_pushnil(L); lua_pushstring(L, "short gzip"); return 2; }
    uint8_t flg = in[3];
    size_t pos = 10;
    if (flg & 0x04) {  // FEXTRA
      if (pos + 2 > in_len) { lua_pushnil(L); lua_pushstring(L, "bad gzip"); return 2; }
      uint16_t xlen = (uint16_t)(in[pos] | (in[pos + 1] << 8));
      pos += 2 + xlen;
    }
    if (flg & 0x08) { while (pos < in_len && in[pos] != 0) pos++; pos++; }  // FNAME
    if (flg & 0x10) { while (pos < in_len && in[pos] != 0) pos++; pos++; }  // FCOMMENT
    if (flg & 0x02) { pos += 2; }                                           // FHCRC
    if (pos >= in_len) { lua_pushnil(L); lua_pushstring(L, "bad gzip"); return 2; }
    in += pos;
    in_len -= pos;
  } else if (in_len >= 2 && in[0] == 0x78) {
    flags |= TINFL_FLAG_PARSE_ZLIB_HEADER;
  }

  tinfl_decompressor *inf =
      (tinfl_decompressor *)heap_caps_malloc(sizeof(tinfl_decompressor),
                                             MALLOC_CAP_SPIRAM);
  size_t cap = in_len * 4 + 1024;
  if (cap > max_out) cap = max_out;
  uint8_t *out = (uint8_t *)heap_caps_malloc(cap, MALLOC_CAP_SPIRAM);
  if (!inf || !out) {
    free(inf);
    free(out);
    lua_pushnil(L);
    lua_pushstring(L, "no memory");
    return 2;
  }
  tinfl_init(inf);

  size_t in_pos = 0, out_pos = 0;
  bool partial = false;
  const char *err = NULL;
  for (;;) {
    size_t in_bytes = in_len - in_pos;
    size_t out_bytes = cap - out_pos;
    tinfl_status st = tinfl_decompress(
        inf, in + in_pos, &in_bytes, out, out + out_pos, &out_bytes,
        flags | TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
    in_pos += in_bytes;
    out_pos += out_bytes;
    if (st == TINFL_STATUS_DONE) break;
    if (st == TINFL_STATUS_HAS_MORE_OUTPUT) {
      if (cap >= max_out) { partial = true; break; }
      size_t ncap = cap * 2;
      if (ncap > max_out) ncap = max_out;
      uint8_t *nout =
          (uint8_t *)heap_caps_realloc(out, ncap, MALLOC_CAP_SPIRAM);
      if (!nout) { partial = true; break; }
      out = nout;
      cap = ncap;
      continue;
    }
    if (st == TINFL_STATUS_NEEDS_MORE_INPUT) { partial = true; break; }
    err = "corrupt deflate stream";
    break;
  }

  free(inf);
  if (err && out_pos == 0) {
    free(out);
    lua_pushnil(L);
    lua_pushstring(L, err);
    return 2;
  }
  lua_pushlstring(L, (const char *)out, out_pos);
  free(out);
  if (partial || err) {
    lua_pushboolean(L, 1);
    return 2;
  }
  return 1;
}

// Set whether to use SD card for mesh data storage
// Usage: _storage_set_use_sd(true)  -- switch to SD
//        _storage_set_use_sd(false) -- switch to LittleFS
// Migrates existing data to the new location and saves preference
static int lua_storage_set_use_sd(lua_State *L) {
  bool want_sd = lua_toboolean(L, 1);

  SLog.printf("[STORAGE] User requested: use_sd=%s\n", want_sd ? "true" : "false");

  if (want_sd && !sd_mounted) {
    SLog.println("[STORAGE] Cannot use SD — card not mounted");
    lua_pushboolean(L, 0);
    lua_pushstring(L, "SD card not available");
    return 2;
  }

  // Determine source and destination. mstore holds the mesh storage choice
  // under every protocol.
  MESH_LOCK();
  fs::FS* oldFS = mstore::storage();
  String oldPrefix = mstore::prefix();
  MESH_UNLOCK();

  fs::FS* newFS;
  String newPrefix;

  if (want_sd) {
    newFS = &sd_dev_fs();
    newPrefix = "/meshpunk";

    if (!sd_dev_fs().exists("/meshpunk")) sd_dev_fs().mkdir("/meshpunk");
  } else {
    newFS = &LittleFS;
    newPrefix = "";
  }

  // Migrate data files if switching to a different FS
  if (newFS != oldFS) {
    SLog.println("[STORAGE] Migrating mesh data...");
    // Migration may touch SD (either source or destination) plus LittleFS;
    // holding the SPI mutex across the whole loop is simpler and safe.
    sd_spi_take();
    const char* files[] = { "/identity", "/node_prefs", "/contacts" };
    for (int i = 0; i < 3; i++) {
      String srcPath = oldPrefix + files[i];
      String dstPath = newPrefix + files[i];
      if (oldFS->exists(srcPath.c_str())) {
        bool ok = copyFile(*oldFS, srcPath.c_str(), *newFS, dstPath.c_str());
        SLog.printf("[STORAGE]   %s -> %s: %s\n", srcPath.c_str(), dstPath.c_str(), ok ? "OK" : "FAILED");
      }
    }
    sd_spi_release();
  }

  // Switch the shared store. The LoRa protocol's own data home (set by the
  // LoRa slot's selected hook at proto_slot_select) does not move until the
  // next boot. Leaving the SD card
  // writes the wear-protection queue's records and stops it (set_storage).
  MESH_LOCK();
  mstore::set_storage(newFS, newPrefix.c_str());
  MESH_UNLOCK();
  wear_forward_to_protocol();

  use_sd_pref = want_sd;
  firmware_prefs_save();

  lua_pushboolean(L, 1);
  return 1;
}

// ── Filesystem bridge: Lua → C++ ─────────────────────────────────

// Helper: extract just the last component from a path
// e.g. "/lua/apps/calculator" -> "calculator", "calculator" -> "calculator"
static const char* pathBasename(const char* path) {
  const char* last = strrchr(path, '/');
  return last ? last + 1 : path;
}

// List subdirectory names in a LittleFS directory
// Usage: local dirs = _list_dir("/lua/apps")
// Returns: {"calculator", "messenger", ...} (directories only, names only)
static int lua_list_dir(lua_State *L) {
  const char *path = luaL_checkstring(L, 1);

  lua_newtable(L);
  int idx = 1;

  File root = LittleFS.open(path);
  if (!root || !root.isDirectory()) {
    SLog.printf("[FS] _list_dir: cannot open %s\n", path);
    return 1; // return empty table
  }

  File entry = root.openNextFile();
  while (entry) {
    if (entry.isDirectory()) {
      const char *name = pathBasename(entry.name());
      if (name[0] != '\0') {
        lua_pushstring(L, name);
        lua_rawseti(L, -2, idx++);
      }
    }
    entry = root.openNextFile();
  }

  SLog.printf("[FS] _list_dir(%s): found %d dirs\n", path, idx - 1);
  return 1;
}

// List subdirectory names on SD card
// Usage: local dirs = _list_dir_sd("/meshpunk/apps")
static int lua_list_dir_sd(lua_State *L) {
  const char *path = luaL_checkstring(L, 1);

  lua_newtable(L);
  int idx = 1;

  if (!sd_mounted) {
    SLog.println("[FS] _list_dir_sd: SD not mounted");
    return 1; // return empty table
  }

  MESH_LOCK();
  sd_spi_take();
  File root = sd_dev_fs().open(path);

  if (!root || !root.isDirectory()) {
    SLog.printf("[FS] _list_dir_sd: cannot open %s\n", path);
    sd_spi_release();
    MESH_UNLOCK();
    return 1;
  }

  File entry = root.openNextFile();
  int iter = 0;
  while (entry) {
    if (entry.isDirectory()) {
      const char *name = pathBasename(entry.name());
      if (name[0] != '\0') {
        lua_pushstring(L, name);
        lua_rawseti(L, -2, idx++);
      }
    }
    sd_spi_release();
    vTaskDelay(1);
    sd_spi_take();
    entry = root.openNextFile();
    iter++;
  }
  root.close();

  sd_spi_release();
  MESH_UNLOCK();

  SLog.printf("[FS] _list_dir_sd(%s): found %d dirs, scanned %d entries\n", path, idx - 1, iter);
  return 1;
}

// List ALL entries (files and directories) in a LittleFS directory
// Usage: local entries = _list_all("/lua/apps")
// Returns: {{name="calculator", type="dir", size=0}, {name="main.lua", type="file", size=1234}, ...}
static int lua_list_all(lua_State *L) {
  const char *path = luaL_checkstring(L, 1);

  lua_newtable(L);
  int idx = 1;

  File root = LittleFS.open(path);
  if (!root || !root.isDirectory()) {
    SLog.printf("[FS] _list_all: cannot open %s\n", path);
    return 1; // return empty table
  }

  File entry = root.openNextFile();
  while (entry) {
    lua_newtable(L);

    const char *name = pathBasename(entry.name());
    if (name[0] != '\0') {
      lua_pushstring(L, name);
      lua_setfield(L, -2, "name");

      lua_pushstring(L, entry.isDirectory() ? "dir" : "file");
      lua_setfield(L, -2, "type");

      lua_pushinteger(L, entry.size());
      lua_setfield(L, -2, "size");

      lua_rawseti(L, -2, idx++);
    } else {
      lua_pop(L, 1); // pop empty entry table
    }

    entry = root.openNextFile();
  }

  SLog.printf("[FS] _list_all(%s): found %d entries\n", path, idx - 1);
  return 1;
}

// List ALL entries (files and directories) on SD card
// Usage: local entries = _list_all_sd("/meshpunk/apps")
static int lua_list_all_sd(lua_State *L) {
  const char *path = luaL_checkstring(L, 1);

  lua_newtable(L);
  int idx = 1;

  if (!sd_mounted) {
    SLog.println("[FS] _list_all_sd: SD not mounted");
    return 1;
  }

  MESH_LOCK();
  sd_spi_take();
  File root = sd_dev_fs().open(path);
  if (!root || !root.isDirectory()) {
    SLog.printf("[FS] _list_all_sd: cannot open %s\n", path);
    sd_spi_release();
    MESH_UNLOCK();
    return 1;
  }

  File entry = root.openNextFile();
  int iter = 0;
  while (entry) {
    lua_newtable(L);

    const char *name = pathBasename(entry.name());
    if (name[0] != '\0') {
      lua_pushstring(L, name);
      lua_setfield(L, -2, "name");

      lua_pushstring(L, entry.isDirectory() ? "dir" : "file");
      lua_setfield(L, -2, "type");

      lua_pushinteger(L, entry.size());
      lua_setfield(L, -2, "size");

      lua_rawseti(L, -2, idx++);
    } else {
      lua_pop(L, 1);
    }

    entry = root.openNextFile();
    if (++iter % 20 == 0) {
      sd_spi_release();
      vTaskDelay(1);
      sd_spi_take();
    }
  }
  root.close();

  sd_spi_release();
  MESH_UNLOCK();

  SLog.printf("[FS] _list_all_sd(%s): found %d entries\n", path, idx - 1);
  return 1;
}

// Check if a file exists on SD card
// _mkdir_sd(path) — create a directory on SD (no-op if it already exists)
static int lua_mkdir_sd(lua_State *L) {
  const char *path = luaL_checkstring(L, 1);
  if (!sd_mounted) {
    lua_pushboolean(L, 0);
    return 1;
  }
  sd_spi_take();
  bool ok = sd_dev_fs().exists(path) || sd_dev_fs().mkdir(path);
  sd_spi_release();
  lua_pushboolean(L, ok ? 1 : 0);
  return 1;
}

// Usage: local exists = _file_exists_sd("/meshpunk/apps/myapp/main.lua")
static int lua_file_exists_sd(lua_State *L) {
  const char *path = luaL_checkstring(L, 1);
  if (!sd_mounted) {
    lua_pushboolean(L, 0);
    return 1;
  }

  sd_spi_take();
  bool exists = sd_dev_fs().exists(path);
  sd_spi_release();

  lua_pushboolean(L, exists ? 1 : 0);
  return 1;
}

// RGB565 conversion buffer, one for all the conversions of a tile session
// (hundreds of 128KB alloc/free cycles during bulk tile downloads fragment
// PSRAM and eventually cause decode failures). Taken at the first conversion
// (png_buf_to_bin), freed by tile_scratch_free().
static uint16_t *s_rgb565_buf = nullptr;
static const uint32_t RGB565_BUF_SIZE = 256 * 256 * 2;  // 131072 bytes

// Serializes conversions: the Core-1 fetch worker and the legacy _png_to_bin
// Lua binding (Core 0) share s_rgb565_buf. tile_fetch_init() makes it in
// setup().
static SemaphoreHandle_t s_convert_mutex = nullptr;
struct ConvertLock {
  explicit ConvertLock(SemaphoreHandle_t m) : m_(m) {
    if (m_) xSemaphoreTake(m_, portMAX_DELAY);
  }
  ~ConvertLock() {
    if (m_) xSemaphoreGive(m_);
  }
  SemaphoreHandle_t m_;
};

// IHDR fields, read straight from the file header at the spec's fixed offsets
// (8-byte signature, 4-byte chunk length, "IHDR", then width, height, bit
// depth, colour type). Read before decoding so an unsupported PNG costs no
// memory and no decode time.
struct PngInfo {
  uint32_t w, h;
  uint8_t  bitdepth, colortype;
};

static bool png_read_ihdr(const uint8_t *d, uint32_t size, PngInfo *out) {
  static const uint8_t SIG[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
  if (size < 26 || memcmp(d, SIG, sizeof(SIG)) != 0) return false;
  out->w = ((uint32_t)d[16] << 24) | ((uint32_t)d[17] << 16) |
           ((uint32_t)d[18] << 8)  | d[19];
  out->h = ((uint32_t)d[20] << 24) | ((uint32_t)d[21] << 16) |
           ((uint32_t)d[22] << 8)  | d[23];
  out->bitdepth  = d[24];
  out->colortype = d[25];
  return out->w != 0 && out->h != 0;
}

// Samples per pixel for a PNG colour type; 0 for an invalid one.
static uint32_t png_channels(uint8_t colortype) {
  switch (colortype) {
    case 0: return 1;   // greyscale
    case 2: return 3;   // RGB
    case 3: return 1;   // palette index
    case 4: return 2;   // greyscale + alpha
    case 6: return 4;   // RGBA
    default: return 0;
  }
}

// Native little-endian RGB565: LVGL v9 byte-swaps the whole framebuffer at
// flush for LV_COLOR_16_SWAP, so image data itself stays little-endian
// (matches the reference scripts/LVGLImage.py output).
static inline uint16_t rgb_to_565(uint8_t r, uint8_t g, uint8_t b) {
  return (uint16_t)(((uint16_t)(r >> 3) << 11) |
                    ((uint16_t)(g >> 2) << 5)  |
                    (uint16_t)(b >> 3));
}

// lodepng's raw output — the PNG's own colour format, unfiltered, with the
// per-scanline padding bits removed, so sub-8-bit pixels run continuously —
// packed to RGB565. Alpha is dropped (map tiles are opaque). Returns false
// for a format this does not handle.
static bool png_raw_to_565(const uint8_t *raw, const LodePNGColorMode *cm,
                           uint32_t w, uint32_t h, uint16_t *dst) {
  const uint32_t n = w * h;

  if (cm->colortype == LCT_PALETTE) {
    // One lookup table beats a per-pixel palette walk; entries the PNG never
    // declares stay black.
    uint16_t lut[256];
    lv_memzero(lut, sizeof(lut));
    const uint32_t entries = (cm->palettesize < 256) ? (uint32_t)cm->palettesize : 256;
    for (uint32_t i = 0; i < entries; i++) {
      const uint8_t *p = cm->palette + i * 4;    // RGBARGBA... order
      lut[i] = rgb_to_565(p[0], p[1], p[2]);
    }
    switch (cm->bitdepth) {
      case 8:
        for (uint32_t i = 0; i < n; i++) dst[i] = lut[raw[i]];
        return true;
      case 4:
        for (uint32_t i = 0; i < n; i++)
          dst[i] = lut[(raw[i >> 1] >> ((i & 1) ? 0 : 4)) & 0x0F];
        return true;
      case 2:
        for (uint32_t i = 0; i < n; i++)
          dst[i] = lut[(raw[i >> 2] >> (6 - 2 * (i & 3))) & 0x03];
        return true;
      case 1:
        for (uint32_t i = 0; i < n; i++)
          dst[i] = lut[(raw[i >> 3] >> (7 - (i & 7))) & 0x01];
        return true;
      default:
        return false;
    }
  }

  if (cm->bitdepth != 8) return false;   // 16-bit is refused before the decode

  switch (cm->colortype) {
    case LCT_RGB:
      for (uint32_t i = 0; i < n; i++) {
        const uint8_t *p = raw + i * 3;
        dst[i] = rgb_to_565(p[0], p[1], p[2]);
      }
      return true;
    case LCT_RGBA:
      for (uint32_t i = 0; i < n; i++) {
        const uint8_t *p = raw + i * 4;
        dst[i] = rgb_to_565(p[0], p[1], p[2]);
      }
      return true;
    case LCT_GREY:
      for (uint32_t i = 0; i < n; i++) dst[i] = rgb_to_565(raw[i], raw[i], raw[i]);
      return true;
    case LCT_GREY_ALPHA:
      for (uint32_t i = 0; i < n; i++) {
        const uint8_t g = raw[i * 2];
        dst[i] = rgb_to_565(g, g, g);
      }
      return true;
    default:
      return false;
  }
}

// One decode attempt in the PNG's own colour format. color_convert = 0 is what
// keeps lodepng from allocating a SECOND ARGB8888 buffer (for its palette ->
// RGBA conversion) while the first is still live — that second allocation is
// what fails once the Map's canvases and mesh tables have taken their share of
// PSRAM. The caller converts the raw format to RGB565 itself.
static unsigned png_decode_raw(const uint8_t *png_data, uint32_t png_size,
                               LodePNGState *state, lv_draw_buf_t **decoded,
                               unsigned *w, unsigned *h) {
  lodepng_state_init(state);
  state->decoder.color_convert = 0;
#ifdef LODEPNG_COMPILE_ANCILLARY_CHUNKS
  state->decoder.read_text_chunks = 0;
  state->decoder.remember_unknown_chunks = 0;
#endif
  *decoded = nullptr;
  return lodepng_decode((unsigned char **)decoded, w, h, state, png_data, png_size);
}

// Bilinear RGB565 resize of the WHOLE source into exactly dw×dh. The aspect
// policy belongs to the caller — it picks dw/dh (the wallpaper loader picks
// the contain-fit box). Equal dimensions degenerate to a row copy. dst rows
// are dst_stride bytes apart (lv_draw_buf strides can be padded past dw*2).
static void rgb565_resize(const uint16_t *src, int sw, int sh,
                          uint8_t *dst, uint32_t dst_stride,
                          int dw, int dh) {
  if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;
  if (sw == dw && sh == dh) {
    for (int y = 0; y < dh; y++)
      memcpy(dst + (size_t)y * dst_stride, src + (size_t)y * sw, (size_t)dw * 2);
    return;
  }
  uint32_t step_x = (uint32_t)(((uint64_t)sw << 16) / (uint32_t)dw);
  uint32_t step_y = (uint32_t)(((uint64_t)sh << 16) / (uint32_t)dh);
  for (int y = 0; y < dh; y++) {
    int32_t syf = (int32_t)((uint32_t)y * step_y);
    int sy = syf >> 16;
    if (sy < 0) sy = 0;
    if (sy > sh - 1) sy = sh - 1;
    int sy1 = (sy + 1 < sh) ? sy + 1 : sy;
    uint32_t fy = (syf >> 8) & 0xFF;
    const uint16_t *r0 = src + (size_t)sy * sw;
    const uint16_t *r1 = src + (size_t)sy1 * sw;
    uint16_t *out = (uint16_t *)(dst + (size_t)y * dst_stride);
    for (int x = 0; x < dw; x++) {
      int32_t sxf = (int32_t)((uint32_t)x * step_x);
      int sx = sxf >> 16;
      if (sx < 0) sx = 0;
      if (sx > sw - 1) sx = sw - 1;
      int sx1 = (sx + 1 < sw) ? sx + 1 : sx;
      uint32_t fx = (sxf >> 8) & 0xFF;
      uint16_t p00 = r0[sx], p01 = r0[sx1];
      uint16_t p10 = r1[sx], p11 = r1[sx1];
      uint32_t top, bot, rr, gg, bb;
      top = ((p00 >> 11) & 31) * (256 - fx) + ((p01 >> 11) & 31) * fx;
      bot = ((p10 >> 11) & 31) * (256 - fx) + ((p11 >> 11) & 31) * fx;
      rr  = (top * (256 - fy) + bot * fy) >> 16;
      top = ((p00 >> 5) & 63) * (256 - fx) + ((p01 >> 5) & 63) * fx;
      bot = ((p10 >> 5) & 63) * (256 - fx) + ((p11 >> 5) & 63) * fx;
      gg  = (top * (256 - fy) + bot * fy) >> 16;
      top = (p00 & 31) * (256 - fx) + (p01 & 31) * fx;
      bot = (p10 & 31) * (256 - fx) + (p11 & 31) * fx;
      bb  = (top * (256 - fy) + bot * fy) >> 16;
      out[x] = (uint16_t)((rr << 11) | (gg << 5) | bb);
    }
  }
}

// Decode a PNG from memory and pack native little-endian RGB565 into dst.
// Shared by png_buf_to_bin (downloads -> .bin file) and _tile_show (user PNG
// tiles -> tile pool slot). Does NOT free png_data — the caller owns it.
// Returns nullptr on success (*out_w / *out_h set), else a stage string:
//   "frag"   not enough contiguous PSRAM for the decode. When
//            allow_lvgl_cache_drop is set the image cache was already dropped
//            and re-measured once; otherwise the caller drops it on the LVGL
//            thread and retries.
//   "decode" lodepng failure, unsupported colour format, or output > dst_cap.
// allow_lvgl_cache_drop: pass true only on the LVGL thread —
// lv_image_cache_drop() is not thread-safe and must never run on Core 1.
static const char *png_decode_565(const uint8_t *png_data, uint32_t png_size,
                                  uint16_t *dst, uint32_t dst_cap,
                                  bool allow_lvgl_cache_drop,
                                  unsigned *out_w, unsigned *out_h) {
  PngInfo info;
  if (!png_read_ihdr(png_data, png_size, &info)) {
    SLog.println("[png2bin] FAIL: not a PNG");
    return "decode";
  }

  // 16-bit samples decode to 8 bytes/px, which would overrun the ARGB8888-sized
  // buffer lodepng decodes into (it sizes that at 4 bytes/px whatever the PNG's
  // own format is). Palette indices are 1/2/4/8 bit; every other type is 8.
  const uint32_t ch = png_channels(info.colortype);
  const bool depth_ok = (info.colortype == 3)
      ? (info.bitdepth == 1 || info.bitdepth == 2 ||
         info.bitdepth == 4 || info.bitdepth == 8)
      : (info.bitdepth == 8);
  if (ch == 0 || !depth_ok) {
    SLog.printf("[png2bin] FAIL: unsupported PNG colortype=%u bitdepth=%u\n",
                info.colortype, info.bitdepth);
    return "decode";
  }

  if ((uint32_t)info.w * 2 * info.h > dst_cap) {
    SLog.printf("[png2bin] FAIL: %ux%u exceeds buffer (%u)\n",
                (unsigned)info.w, (unsigned)info.h, (unsigned)dst_cap);
    return "decode";
  }

  // Contiguous PSRAM the decode needs: lodepng's unfiltered scanline buffer,
  // the ARGB8888-sized buffer it decodes into, and its copy of the IDAT data.
  const uint32_t bpp       = ch * info.bitdepth;
  const uint32_t raw_bytes = ((info.w * bpp + 7) / 8 + 1) * info.h;
  const uint32_t need      = raw_bytes + info.w * info.h * 4 + png_size + 64 * 1024;

  size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
  if (largest < need && allow_lvgl_cache_drop) {
    lv_image_cache_drop(NULL);
    largest = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
  }
  if (largest < need) {
    SLog.printf("[png2bin] SKIP: need %u, largest %u\n",
                (unsigned)need, (unsigned)largest);
    return "frag";
  }

  // IMPORTANT: this is LVGL's *patched* lodepng. It does NOT return a raw
  // pixel buffer like upstream — it returns an lv_draw_buf_t*. The pixels live
  // in decoded->data, and the whole thing must be released with
  // lv_draw_buf_destroy() (struct + data are separate allocs). Treating it as
  // a raw buffer leaks the ~256KB data block every call.
  LodePNGState state;
  lv_draw_buf_t *decoded = nullptr;
  unsigned w = 0, h = 0;
  unsigned err = png_decode_raw(png_data, png_size, &state, &decoded, &w, &h);

  // err 83 = lodepng alloc failure. Last resort: drop the whole image cache to
  // coalesce free space and retry once (dropped tiles transparently re-load).
  if (err == 83 && !decoded) {
    lodepng_state_cleanup(&state);
    if (allow_lvgl_cache_drop) {
      SLog.printf("[png2bin] err=83: drop cache (largest=%u)\n",
                    (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
      lv_image_cache_drop(NULL);
      err = png_decode_raw(png_data, png_size, &state, &decoded, &w, &h);
    } else {
      // Can't touch the LVGL cache from this thread — report frag so the
      // caller drops it on the LVGL thread and retries the tile.
      SLog.printf("[png2bin] err=83 on worker (largest=%u)\n",
                    (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
      return "frag";
    }
  }

  if (err || !decoded || !decoded->data || w != info.w || h != info.h) {
    SLog.printf("[png2bin] FAIL: lodepng err=%u decoded=%p %ux%u psram_free=%u\n",
                  err, (void *)decoded, w, h,
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    if (decoded) lv_draw_buf_destroy(decoded);
    lodepng_state_cleanup(&state);
    return "decode";
  }

  // The palette lives in the state, so convert before cleaning it up.
  const bool converted = png_raw_to_565((const uint8_t *)decoded->data,
                                        &state.info_png.color, w, h, dst);
  lv_draw_buf_destroy(decoded);
  lodepng_state_cleanup(&state);
  if (!converted) {
    SLog.printf("[png2bin] FAIL: convert colortype=%u bitdepth=%u\n",
                info.colortype, info.bitdepth);
    return "decode";
  }

  *out_w = w;
  *out_h = h;
  return nullptr;
}

// Core PNG -> .bin conversion: decode a PNG from memory, pack native
// little-endian RGB565, write dst_path atomically. Shared by _png_to_bin
// (file source, LVGL thread) and the Core-1 tile fetch worker (network
// source). Does NOT free png_data — the caller owns it.
// Returns nullptr on success, else a stage string:
//   "frag"   PSRAM too fragmented to decode. The caller may drop the LVGL
//            image cache *on the LVGL thread* and retry once.
//   "oom" | "decode" | "sd"
// allow_lvgl_cache_drop: pass true only on the LVGL thread —
// lv_image_cache_drop() is not thread-safe and must never run on Core 1.
static const char *png_buf_to_bin(const uint8_t *png_data, uint32_t png_size,
                                  const char *dst_path,
                                  bool allow_lvgl_cache_drop) {
  ConvertLock lock(s_convert_mutex);

  SLog.printf("[png2bin] dst=%s psram_free=%u largest=%u\n",
                dst_path,
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));

  // The session's conversion buffer (see s_rgb565_buf).
  if (!s_rgb565_buf) {
    s_rgb565_buf = (uint16_t *)heap_caps_malloc(RGB565_BUF_SIZE,
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_rgb565_buf) {
      SLog.printf("[png2bin] FAIL: rgb565 buffer (%u B of PSRAM in one block; the largest free block is %u B)\n",
                  (unsigned)RGB565_BUF_SIZE,
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
      return "oom";
    }
  }

  unsigned w = 0, h = 0;
  const char *stage = png_decode_565(png_data, png_size, s_rgb565_buf,
                                     RGB565_BUF_SIZE, allow_lvgl_cache_drop,
                                     &w, &h);
  if (stage) return stage;

  uint16_t stride = (uint16_t)(w * 2);
  uint32_t data_size = (uint32_t)stride * h;
  uint16_t *rgb565 = s_rgb565_buf;

  lv_image_header_t hdr;
  lv_memzero(&hdr, sizeof(hdr));
  hdr.magic  = LV_IMAGE_HEADER_MAGIC;
  hdr.cf     = LV_COLOR_FORMAT_RGB565;
  hdr.w      = w;
  hdr.h      = h;
  hdr.stride = stride;

  // Atomic write: write to .tmp first, then rename to final path.
  // If the device resets mid-write, only the .tmp exists and tile_cached
  // (which checks for .bin) never sees it — no corrupt tiles.
  char tmp_path[256];
  snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", dst_path);

  const char *tmp_sd = (strncmp(tmp_path, "S:", 2) == 0) ? tmp_path + 2 : nullptr;
  const char *dst_sd = (strncmp(dst_path, "S:", 2) == 0) ? dst_path + 2 : nullptr;

  if (tmp_sd && dst_sd) {
    // SD target: write in bounded chunks, releasing the shared SPI mutex
    // between them, so the 131KB write never blocks the display flush or the
    // radio for more than one chunk (~25ms at 40MHz).
    sd_spi_take();
    File f = sd_dev_fs().open(tmp_sd, FILE_WRITE);
    sd_spi_release();
    if (!f) {
      SLog.printf("[png2bin] FAIL: open tmp %s\n", tmp_path);
      return "sd";
    }

    sd_spi_take();
    bool wok = f.write((const uint8_t *)&hdr, sizeof(hdr)) == sizeof(hdr);
    sd_spi_release();

    const uint8_t *src = (const uint8_t *)rgb565;
    const uint32_t CHUNK = 32 * 1024;
    for (uint32_t off = 0; wok && off < data_size; off += CHUNK) {
      uint32_t n = (data_size - off < CHUNK) ? (data_size - off) : CHUNK;
      sd_spi_take();
      wok = f.write(src + off, n) == n;
      sd_spi_release();
    }

    sd_spi_take();
    f.close();
    if (!wok) sd_dev_fs().remove(tmp_sd);
    bool renamed = wok && sd_dev_fs().rename(tmp_sd, dst_sd);
    sd_spi_release();

    if (!wok) {
      SLog.printf("[png2bin] FAIL: short write %s\n", tmp_path);
      return "sd";
    }
    if (!renamed) {
      SLog.printf("[png2bin] FAIL: rename %s -> %s\n", tmp_sd, dst_sd);
      return "sd";
    }
  } else {
    // LittleFS target (L:): internal flash, no SPI-bus lock.
    MeshpunkFile mf = meshpunk_open(tmp_path, "w", false);
    if (!mf.valid) {
      SLog.printf("[png2bin] FAIL: open tmp %s\n", tmp_path);
      return "sd";
    }
    size_t hw = mf.file.write((const uint8_t *)&hdr, sizeof(hdr));
    size_t dw = mf.file.write((const uint8_t *)rgb565, data_size);
    meshpunk_close(mf);

    const char *tmp_l = (tmp_path[1] == ':') ? tmp_path + 2 : tmp_path;
    const char *dst_l = (dst_path[1] == ':') ? dst_path + 2 : dst_path;
    if (hw != sizeof(hdr) || dw != data_size) {
      SLog.printf("[png2bin] FAIL: short write hdr=%u/%u data=%u/%u\n",
                    (unsigned)hw, (unsigned)sizeof(hdr), (unsigned)dw, (unsigned)data_size);
      LittleFS.remove(tmp_l);
      return "sd";
    }
    if (!LittleFS.rename(tmp_l, dst_l)) {
      SLog.printf("[png2bin] FAIL: rename %s -> %s\n", tmp_l, dst_l);
      return "sd";
    }
  }

  return nullptr;
}

// _png_to_bin(src_path, dst_path) -> bool
// Decodes a PNG file and writes an LVGL RGB565 .bin file.
// Paths use S:/L: prefix convention (meshpunk_fs).
// On success the source PNG is deleted — the .bin fully replaces it.
static int lua_png_to_bin(lua_State *L) {
  const char *src_path = luaL_checkstring(L, 1);
  const char *dst_path = luaL_checkstring(L, 2);

  uint32_t png_size = 0;
  void *png_data = meshpunk_read_all(src_path, &png_size, false);
  if (!png_data) {
    SLog.println("[png2bin] FAIL: meshpunk_read_all returned NULL");
    lua_pushboolean(L, 0);
    return 1;
  }

  // Runs on the LVGL thread, so the cache-drop fallback is allowed.
  bool ok = png_buf_to_bin((const uint8_t *)png_data, png_size, dst_path,
                           true) == nullptr;
  heap_caps_free(png_data);

  if (ok) {
    // Conversion landed — the source PNG is dead weight now, so consume it.
    if ((src_path[0] == 'S' || src_path[0] == 's') && src_path[1] == ':') {
      sd_spi_take();
      sd_dev_fs().remove(src_path + 2);
      sd_spi_release();
    } else if ((src_path[0] == 'L' || src_path[0] == 'l') && src_path[1] == ':') {
      LittleFS.remove(src_path + 2);
    }
  }

  lua_pushboolean(L, ok ? 1 : 0);
  return 1;
}

// ---------------------------------------------------------------------------
// Core-1 tile fetch worker
// ---------------------------------------------------------------------------
// The whole download→decode→convert→write pipeline runs on a Core-1 task so
// the LVGL/Lua thread never blocks on the network. Lua submits requests with
// _tile_fetch_start() and collects results with _tile_fetch_poll().

// The worker's download buffer (PSRAM, Core-1 only): taken at its first
// fetch (do_tile_fetch), freed when the worker ends (tile_scratch_free). OSM
// raster tiles run 10-40KB typical, ~100KB worst-case urban — 256KB clears
// any real tile and is small next to the 8MB pool.
static uint8_t *s_tile_png_buf = nullptr;
static const uint32_t TILE_PNG_BUF_SIZE = 256 * 1024;

// The tile scratch buffers (s_tile_png_buf, s_rgb565_buf) go back to the
// heap. Called by the worker task as it ends, and by _tile_fetch_close() on
// the Lua thread when no worker runs; the convert mutex keeps the free and
// a conversion apart.
static void tile_scratch_free() {
  if (s_tile_png_buf) {
    heap_caps_free(s_tile_png_buf);
    s_tile_png_buf = nullptr;
  }
  ConvertLock lock(s_convert_mutex);
  if (s_rgb565_buf) {
    heap_caps_free(s_rgb565_buf);
    s_rgb565_buf = nullptr;
  }
}

// Worker-owned keep-alive client (never share an HTTPClient across cores —
// _wifi_download_file's client stays on Core 0). Closed after 10s of queue
// idle to free the TLS buffers (~45KB internal RAM).
static HTTPClient *s_tile_http = nullptr;

static void tile_http_close() {
  if (!s_tile_http) return;
  s_tile_http->setReuse(false);
  s_tile_http->end();
  delete s_tile_http;
  s_tile_http = nullptr;
}

static bool tile_http_open(const char *url) {
  if (!s_tile_http) {
    s_tile_http = new HTTPClient();
    s_tile_http->setUserAgent("meshpunk/1.0");
    s_tile_http->setReuse(true);
  }
  return s_tile_http->begin(url);
}

// Runs on the worker task. Returns nullptr on success or a stage string:
// "wifi" | "http" | "truncated" (network — count toward connection-loss
// detection) or "size" | "oom" | "frag" | "decode" | "sd" (local).
static const char *do_tile_fetch(const char *url, const char *bin_path) {
  if (!net_is_up()) {
    tile_http_close();
    return "wifi";
  }

  if (!s_tile_png_buf) {
    s_tile_png_buf = (uint8_t *)heap_caps_malloc(TILE_PNG_BUF_SIZE,
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_tile_png_buf) {
      SLog.printf("[tile] FAIL: download buffer (%u B of PSRAM in one block; the largest free block is %u B)\n",
                  (unsigned)TILE_PNG_BUF_SIZE,
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
      return "oom";
    }
  }

  if (!tile_http_open(url)) {
    tile_http_close();
    return "http";
  }

  int httpCode = s_tile_http->GET();

  // Negative code on a kept-alive client usually means the server closed the
  // idle socket — rebuild the connection and retry once.
  if (httpCode < 0) {
    tile_http_close();
    if (tile_http_open(url)) {
      httpCode = s_tile_http->GET();
    }
  }

  if (httpCode != 200) {
    s_tile_http->end();
    return "http";
  }

  int len = s_tile_http->getSize();
  if (len > (int)TILE_PNG_BUF_SIZE) {
    tile_http_close();  // body left unread — framing is unusable
    return "size";
  }

  WiFiClient *stream = s_tile_http->getStreamPtr();
  uint32_t total = 0;
  uint32_t deadline = millis() + 20000;  // hard stop for stalled transfers
  while (len > 0 || len == -1) {
    if ((int32_t)(millis() - deadline) >= 0) break;
    int avail = stream->available();
    if (avail <= 0) {
      if (!s_tile_http->connected()) break;
      vTaskDelay(pdMS_TO_TICKS(1));
      continue;
    }
    uint32_t space = TILE_PNG_BUF_SIZE - total;
    if (space == 0) break;  // length-less response outgrew the buffer
    int toRead = (avail < (int)space) ? avail : (int)space;
    int rd = stream->read(s_tile_png_buf + total, toRead);   // a block read (see _wifi_download_file)
    if (rd <= 0) break;
    total += rd;
    if (len > 0) len -= rd;
  }

  if (len > 0) {
    // Short read: deadline hit or connection lost mid-body — the keep-alive
    // framing is unusable, drop the socket.
    tile_http_close();
    return "truncated";
  }

  if (len == -1) {
    // No Content-Length: body was read until close/stall, so this connection
    // can't be trusted for another request.
    tile_http_close();
  } else {
    s_tile_http->end();  // keeps the socket alive when the server allows reuse
  }

  if (total == 0) return "http";

  // Never allow the LVGL cache drop from this thread; on "frag" the Lua side
  // drops the cache on the LVGL thread and retries.
  return png_buf_to_bin(s_tile_png_buf, total, bin_path, false);
}

struct TileFetchReq {
  char url[128];
  char bin_path[112];
  char key[32];
};

struct TileFetchRes {
  char key[32];
  bool ok;
  char stage[12];
};

static QueueHandle_t s_tile_req_q = nullptr;
static QueueHandle_t s_tile_res_q = nullptr;
static TaskHandle_t s_tile_task_handle = nullptr;
// True from a Map close (_tile_fetch_close) to the next _tile_fetch_start: no
// tile is wanted, and the worker ends at its next idle wake. s_tile_mutex
// orders the worker's end with _tile_fetch_start: a fetch queued while the
// worker ends always gets a worker.
static bool s_tile_map_closed = false;
static SemaphoreHandle_t s_tile_mutex = nullptr;

// The tile fetch's two queues and two mutexes, made once in setup(), in PSRAM:
// tasks alone use them (the Lua thread and the tile worker), no interrupt
// handler. A tile session then takes and returns internal RAM for the worker
// and its HTTPS client only.
static void tile_fetch_init() {
  s_convert_mutex = xSemaphoreCreateMutexWithCaps(MALLOC_CAP_SPIRAM);
  s_tile_mutex    = xSemaphoreCreateMutexWithCaps(MALLOC_CAP_SPIRAM);
  s_tile_req_q    = xQueueCreateWithCaps(4, sizeof(TileFetchReq), MALLOC_CAP_SPIRAM);
  s_tile_res_q    = xQueueCreateWithCaps(8, sizeof(TileFetchRes), MALLOC_CAP_SPIRAM);
  if (!s_convert_mutex || !s_tile_mutex || !s_tile_req_q || !s_tile_res_q)
    SLog.println("[tile] FAIL: no PSRAM for the tile fetch queues and mutexes");
}

static void tile_fetch_task(void *param) {
  SLog.printf("[TASK] tile_fetch starting on core=%d\n", xPortGetCoreID());
  for (;;) {
    TileFetchReq req;
    bool got = (xQueueReceive(s_tile_req_q, &req, pdMS_TO_TICKS(10000)) == pdTRUE);

    if (!got || req.url[0] == '\0') {
      // An idle wake: 10s with no work, or the empty-url sentinel that
      // _tile_fetch_close posts. The keep-alive socket goes (frees the TLS
      // buffers).
      tile_http_close();
      // After a Map close the worker ends here: the tile scratch buffers
      // (384KB of PSRAM) go back to the heap and the task deletes itself,
      // which frees its 16KB INTERNAL stack, internal RAM that a heavy app
      // launched after the Map (Doom) needs for its own task stack.
      // _tile_fetch_start creates a worker again for the next fetch.
      xSemaphoreTake(s_tile_mutex, portMAX_DELAY);
      bool end = s_tile_map_closed;
      if (end) {
        tile_scratch_free();
        s_tile_task_handle = nullptr;
      }
      xSemaphoreGive(s_tile_mutex);
      if (end) vTaskDelete(NULL);   // frees our stack; never returns
      continue;
    }

    TileFetchRes res;
    memset(&res, 0, sizeof(res));
    strlcpy(res.key, req.key, sizeof(res.key));
    const char *stage = do_tile_fetch(req.url, req.bin_path);
    res.ok = (stage == nullptr);
    if (stage) strlcpy(res.stage, stage, sizeof(res.stage));

    // Result queue (8) is deeper than request queue (4) + 1 in flight, and
    // the Map app polls every tick — this never blocks in practice.
    xQueueSend(s_tile_res_q, &res, portMAX_DELAY);
  }
}

// _tile_fetch_start(url, bin_path, key) -> bool
// Queue a tile for the Core-1 fetch worker. Returns false when the worker
// queue is full — keep the item and retry on a later tick. Results are
// collected with _tile_fetch_poll(), matched by key.
static int lua_tile_fetch_start(lua_State *L) {
  const char *url = luaL_checkstring(L, 1);
  const char *bin_path = luaL_checkstring(L, 2);
  const char *key = luaL_checkstring(L, 3);

  TileFetchReq req;
  memset(&req, 0, sizeof(req));
  if (strlen(url) >= sizeof(req.url) || strlen(bin_path) >= sizeof(req.bin_path)
      || strlen(key) >= sizeof(req.key)) {
    lua_pushboolean(L, 0);
    return 1;
  }
  strlcpy(req.url, url, sizeof(req.url));
  strlcpy(req.bin_path, bin_path, sizeof(req.bin_path));
  strlcpy(req.key, key, sizeof(req.key));

  // Under the mutex the worker ends under: a worker that is ending either
  // finds s_tile_map_closed cleared here and keeps serving, or has cleared
  // s_tile_task_handle, and a worker is created here for the queued fetch.
  xSemaphoreTake(s_tile_mutex, portMAX_DELAY);
  s_tile_map_closed = false;
  bool queued = (xQueueSend(s_tile_req_q, &req, 0) == pdTRUE);
  if (!s_tile_task_handle) {
    // Priority 1: below mesh_task (2) so radio servicing always preempts
    // TLS/decode work; same tier as gps_task. 16KB stack — the TLS
    // handshake is the deep part.
    xTaskCreatePinnedToCore(tile_fetch_task, "tile_fetch", HEAP_FIT(16 * 1024),
                            nullptr, 1, &s_tile_task_handle, 1);
  }
  xSemaphoreGive(s_tile_mutex);

  lua_pushboolean(L, queued ? 1 : 0);
  return 1;
}

// _tile_fetch_close(): the Map closes. Its queued fetches and unread results
// go, and the Core-1 tile worker ends at its next idle wake: it closes its
// keep-alive HTTPS/TLS client, frees the tile scratch buffers and deletes
// itself, which frees its 16KB INTERNAL stack (an ELF module like Doom needs
// that internal RAM for its own task). The client and the task are
// worker-owned — never touched from Core 0 — so this sets s_tile_map_closed
// and posts an empty-url sentinel that wakes an idle worker. With no worker
// running, the scratch buffers are freed here. The next _tile_fetch_start
// clears s_tile_map_closed and creates a worker. Called by the Map on close.
static int lua_tile_fetch_close(lua_State *L) {
  xSemaphoreTake(s_tile_mutex, portMAX_DELAY);
  xQueueReset(s_tile_req_q);
  xQueueReset(s_tile_res_q);
  s_tile_map_closed = true;
  if (s_tile_task_handle) {
    TileFetchReq req;
    memset(&req, 0, sizeof(req));  // url[0] == '\0' = wake sentinel
    xQueueSend(s_tile_req_q, &req, 0);
  } else {
    tile_scratch_free();
  }
  xSemaphoreGive(s_tile_mutex);
  return 0;
}

// _tile_fetch_poll() -> key, ok, stage | nil
// Pop one completed fetch; call in a loop until nil. stage is "" on success.
static int lua_tile_fetch_poll(lua_State *L) {
  TileFetchRes res;
  if (xQueueReceive(s_tile_res_q, &res, 0) != pdTRUE) {
    lua_pushnil(L);
    return 1;
  }
  lua_pushstring(L, res.key);
  lua_pushboolean(L, res.ok ? 1 : 0);
  lua_pushstring(L, res.stage);
  return 3;
}

// _lvgl_image_cache_drop([src]) -> nil
// Evict decoded image(s) from LVGL's image cache to free PSRAM. With no/nil
// argument, drops the entire cache. With a path string (e.g. an "S:/...bin"
// tile), drops just that image (matched by string). Used by the Map app to
// release off-screen and stale-zoom tiles so decoded tiles don't accumulate
// and fragment PSRAM.
static int lua_lvgl_image_cache_drop(lua_State *L) {
  if (lua_isnoneornil(L, 1)) {
    lv_image_cache_drop(NULL);
  } else {
    const char *src = luaL_checkstring(L, 1);
    lv_image_cache_drop(src);
  }
  return 0;
}

// ── Map tile pool (16 independent 128KB slots) ──────────────────────────────
// The map shows a 4x4 = 16 grid. Instead of 16 LVGL Image widgets each loading a
// .bin FILE (which LVGL decodes into a SCATTERED 128KB image-cache buffer per
// tile — the prime PSRAM fragmenter), we keep 16 fixed 128KB slot buffers and
// display each tile via an in-memory RGB565 lv_image_dsc that LVGL draws DIRECTLY
// (use_directly path, lv_bin_decoder.c — no copy, no cache buffer). The 16 grid
// widgets map 1:1 to slots (slot = grid index). Allocated when the map opens,
// freed on close (lua_tile_pool_free) once the widgets are hidden.
// PER-SLOT, NOT ONE CONTIGUOUS 2MB BLOCK (2026-07-13): a single 2MB alloc is
// the most fragmentation-sensitive demand in the firmware — persistent session
// churn (TLS, caches, mesh buffers) bisects the big free region, and the
// re-alloc on a second Map open fails (hw-confirmed: 2047KB hole vs 2048KB
// need). Each slot only needs 128KB contiguous, which succeeds even on a
// heavily fragmented heap (worst observed mid-session largest block: 335KB).
#define TILE_POOL_SLOTS      16
#define TILE_POOL_SLOT_BYTES (256 * 256 * 2)   // 131072 (RGB565)
static uint8_t *s_tile_slots[TILE_POOL_SLOTS] = {nullptr};
static lv_image_dsc_t s_tile_dsc[TILE_POOL_SLOTS];

// Fill any missing slots; true when all 16 are present.
static bool tile_slots_fill(void) {
  bool ok = true;
  for (int i = 0; i < TILE_POOL_SLOTS; i++) {
    if (!s_tile_slots[i])
      s_tile_slots[i] = (uint8_t *)heap_caps_malloc(TILE_POOL_SLOT_BYTES,
                                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_tile_slots[i]) ok = false;
  }
  return ok;
}

// _tile_pool_alloc() -> bool. Fill any missing slots; on failure reclaim the
// emoji glyph cache + image cache (freeable churn) and retry the missing ones.
// All-or-nothing: a partial set is freed so ~1.9MB is never held uselessly.
static int lua_tile_pool_alloc(lua_State *L) {
  bool complete = true;
  for (int i = 0; i < TILE_POOL_SLOTS; i++)
    if (!s_tile_slots[i]) { complete = false; break; }
  if (!complete) {
    SLog.printf("[tile_pool] pre-alloc: psram free=%uKB largest=%uKB (need %ux%uKB)\n",
                (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024),
                (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) / 1024),
                (unsigned)TILE_POOL_SLOTS, (unsigned)(TILE_POOL_SLOT_BYTES / 1024));
    if (!tile_slots_fill()) {
      // Clear emoji glyphs first (lv_image_cache_drop never touches that
      // cache), then drop the image cache so no decoder entry dangles at a
      // freed glyph dsc, then repaint so freed visible glyphs re-decode.
      emoji_font_cache_clear();
      lv_image_cache_drop(NULL);
      lv_obj_invalidate(lv_screen_active());
      if (!tile_slots_fill()) {
        for (int i = 0; i < TILE_POOL_SLOTS; i++) {
          if (s_tile_slots[i]) { heap_caps_free(s_tile_slots[i]); s_tile_slots[i] = nullptr; }
        }
        SLog.println("[tile_pool] alloc FAILED");
        lua_pushboolean(L, 0);
        return 1;
      }
    }
    lv_memzero(s_tile_dsc, sizeof(s_tile_dsc));
    SLog.printf("[tile_pool] allocated %ux%uKB; psram now free=%uKB largest=%uKB\n",
                (unsigned)TILE_POOL_SLOTS, (unsigned)(TILE_POOL_SLOT_BYTES / 1024),
                (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024),
                (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) / 1024));
  }
  lua_pushboolean(L, 1);
  return 1;
}

// _tile_pool_free(). Caller MUST hide/clear the tile widgets first so nothing
// draws from slot memory after it's freed. Drops the image cache (in case a
// descriptor was cached pointing at slot data) then frees every slot.
static int lua_tile_pool_free(lua_State *L) {
  if (s_tile_slots[0]) {
    lv_image_cache_drop(NULL);
    for (int i = 0; i < TILE_POOL_SLOTS; i++) {
      if (s_tile_slots[i]) { heap_caps_free(s_tile_slots[i]); s_tile_slots[i] = nullptr; }
    }
    lv_memzero(s_tile_dsc, sizeof(s_tile_dsc));
  }
  return 0;
}

// _tile_show(widget, slot1based, sd_path) -> bool. Loads a tile file into the
// slot's buffer and points the widget's image src at the in-memory descriptor
// for that slot. Two formats: an LVGL RGB565 .bin (header + data, read straight
// into the slot) or a 256x256 PNG (staged in the slot's tail, decoded back
// into the slot). Chunked SD reads releasing the SPI bus between chunks (like
// png2bin's write) so it never stalls the flush/radio.
static int lua_tile_show(lua_State *L) {
  luavgl_obj_t *lobj = (luavgl_obj_t *)lua_touserdata(L, 1);
  if (!lobj || !lobj->obj) { lua_pushboolean(L, 0); return 1; }
  lv_obj_t *img = lobj->obj;
  int slot = (int)luaL_checkinteger(L, 2) - 1;     // 1-based Lua -> 0-based
  const char *path = luaL_checkstring(L, 3);
  if (slot < 0 || slot >= TILE_POOL_SLOTS || !s_tile_slots[slot]) { lua_pushboolean(L, 0); return 1; }

  uint8_t *dst = s_tile_slots[slot];
  uint8_t head[24];   // .bin header, or PNG signature + IHDR through byte 23
  lv_image_header_t hdr;
  uint32_t data_size = 0;

  sd_spi_take();
  File f = sd_dev_fs().open(path, "r");
  bool ok = f && (f.read(head, sizeof(hdr)) == (int)sizeof(hdr));
  sd_spi_release();
  if (!f) { lua_pushboolean(L, 0); return 1; }

  static const uint8_t PNG_SIG[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
  if (ok && memcmp(head, PNG_SIG, sizeof(PNG_SIG)) == 0) {
    // PNG tile. IHDR width/height are big-endian u32s at bytes 16..23 —
    // checked before the bulk read so a wrong-size pack never costs a decode.
    uint32_t fsize = 0;
    int more = (int)sizeof(head) - (int)sizeof(hdr);
    sd_spi_take();
    ok = f.read(head + sizeof(hdr), more) == more;
    fsize = f.size();
    sd_spi_release();

    uint32_t pw = ((uint32_t)head[16] << 24) | ((uint32_t)head[17] << 16) |
                  ((uint32_t)head[18] << 8)  | head[19];
    uint32_t ph = ((uint32_t)head[20] << 24) | ((uint32_t)head[21] << 16) |
                  ((uint32_t)head[22] << 8)  | head[23];
    if (ok && (pw != 256 || ph != 256)) {
      SLog.printf("[tile_show] refuse %s: %ux%u (need 256x256)\n",
                  path, (unsigned)pw, (unsigned)ph);
      ok = false;
    }
    if (ok && (fsize < sizeof(head) || fsize > TILE_POOL_SLOT_BYTES)) {
      SLog.printf("[tile_show] refuse %s: %u bytes (cap %u)\n",
                  path, (unsigned)fsize, (unsigned)TILE_POOL_SLOT_BYTES);
      ok = false;
    }
    // The compressed PNG is staged in the TAIL of the destination slot — no
    // separate buffer. The decode consumes the input completely before
    // png_decode_565's pack loop writes the slot from the front, so the pack
    // overwriting the staging region is safe.
    uint8_t *stage_in = nullptr;
    if (ok) {
      stage_in = dst + (TILE_POOL_SLOT_BYTES - fsize);
      memcpy(stage_in, head, sizeof(head));
      uint32_t off = sizeof(head);
      while (ok && off < fsize) {
        uint32_t n = (fsize - off < 32768u) ? (fsize - off) : 32768u;
        sd_spi_take();
        int rd = f.read(stage_in + off, n);
        sd_spi_release();
        if (rd != (int)n) ok = false;
        off += n;
      }
    }
    sd_spi_take(); f.close(); sd_spi_release();
    if (!ok) { lua_pushboolean(L, 0); return 1; }

    unsigned w = 0, h = 0;
    const char *stage = png_decode_565(stage_in, fsize, (uint16_t *)dst,
                                       TILE_POOL_SLOT_BYTES, true, &w, &h);
    if (stage || w != 256 || h != 256) {
      SLog.printf("[tile_show] png FAIL %s stage=%s %ux%u\n",
                  path, stage ? stage : "(dims)", w, h);
      lua_pushboolean(L, 0);
      return 1;
    }
    lv_memzero(&hdr, sizeof(hdr));
    hdr.magic  = LV_IMAGE_HEADER_MAGIC;
    hdr.cf     = LV_COLOR_FORMAT_RGB565;
    hdr.w      = w;
    hdr.h      = h;
    hdr.stride = (uint16_t)(w * 2);
    data_size  = (uint32_t)hdr.stride * h;
  } else {
    // RGB565 .bin: header + data read straight into the slot.
    memcpy(&hdr, head, sizeof(hdr));
    if (ok && (hdr.magic != LV_IMAGE_HEADER_MAGIC || hdr.cf != LV_COLOR_FORMAT_RGB565)) ok = false;
    data_size = ok ? (uint32_t)hdr.stride * hdr.h : 0;
    if (data_size == 0 || data_size > TILE_POOL_SLOT_BYTES) ok = false;

    uint32_t off = 0;
    while (ok && off < data_size) {
      uint32_t n = (data_size - off < 32768u) ? (data_size - off) : 32768u;
      sd_spi_take();
      int rd = f.read(dst + off, n);
      sd_spi_release();
      if (rd != (int)n) ok = false;
      off += n;
    }
    sd_spi_take(); f.close(); sd_spi_release();
    if (!ok) { lua_pushboolean(L, 0); return 1; }
  }

  lv_image_dsc_t *d = &s_tile_dsc[slot];
  d->header    = hdr;
  d->data      = dst;
  d->data_size = data_size;

  // Re-point the widget at this slot's (just-updated) descriptor and force a
  // redraw. set_src to the same pointer is a no-op, so clear first; the
  // descriptor is used directly (no decode copy), so this is cheap.
  lv_image_set_src(img, NULL);
  lv_image_set_src(img, d);
  lv_obj_invalidate(img);
  lua_pushboolean(L, 1);
  return 1;
}

// _tile_point(widget, slot1based) -> bool. Point a grid widget at a slot's
// EXISTING descriptor — no disk read, no decode. Used when a pan re-bases the
// grid and a still-visible tile's pixels already sit in a slot. Fails when
// the slot holds no loaded tile.
static int lua_tile_point(lua_State *L) {
  luavgl_obj_t *lobj = (luavgl_obj_t *)lua_touserdata(L, 1);
  if (!lobj || !lobj->obj) { lua_pushboolean(L, 0); return 1; }
  lv_obj_t *img = lobj->obj;
  int slot = (int)luaL_checkinteger(L, 2) - 1;     // 1-based Lua -> 0-based
  if (slot < 0 || slot >= TILE_POOL_SLOTS || !s_tile_slots[slot]) { lua_pushboolean(L, 0); return 1; }
  lv_image_dsc_t *d = &s_tile_dsc[slot];
  if (!d->data) { lua_pushboolean(L, 0); return 1; }

  lv_image_set_src(img, NULL);
  lv_image_set_src(img, d);
  lv_obj_invalidate(img);
  lua_pushboolean(L, 1);
  return 1;
}

// Streaming chunk reader for SD sources: same pattern as lua_file_chunk_reader
// (top of this file), but takes the SPI bus only INSIDE each read — the
// parser's own Lua allocations between chunks never hold the bus, and the
// mesh task gets radio time throughout a large compile.
struct LuaSDChunkReader {
  File file;
  char buf[1024];
};

static const char *lua_sd_chunk_reader(lua_State *L, void *ud, size_t *size) {
  (void)L;
  LuaSDChunkReader *st = (LuaSDChunkReader *)ud;
  sd_spi_take();
  size_t n = st->file.read((uint8_t *)st->buf, sizeof(st->buf));
  sd_spi_release();
  if (n == 0) {
    *size = 0;
    return NULL;
  }
  *size = n;
  return st->buf;
}

// Load and execute a Lua file from the SD card
// Usage: _dofile_sd("/meshpunk/apps/myapp/main.lua")
// This is needed because dofile/loadfile only read from LittleFS.
// Streams the source to lua_load() in 1KB blocks — the old whole-file malloc
// held the entire source contiguously (the same slurp pattern the require()
// searcher dropped in the "lua large file bug" fix, d20dcb3).
static int lua_dofile_sd(lua_State *L) {
  const char *path = luaL_checkstring(L, 1);

  if (!sd_mounted) {
    lua_pushnil(L);
    lua_pushstring(L, "SD card not mounted");
    return 2;
  }

  LuaSDChunkReader rdr;
  sd_spi_take();
  rdr.file = sd_dev_fs().open(path);
  if (!rdr.file || rdr.file.isDirectory()) {
    if (rdr.file) rdr.file.close();
    sd_spi_release();
    lua_pushnil(L);
    lua_pushfstring(L, "Cannot open SD file: %s", path);
    return 2;
  }
  size_t size = rdr.file.size();
  sd_spi_release();

  SLog.printf("[FS] _dofile_sd: loading %s (%d bytes)\n", path, (int)size);

  // Count extra args (everything after the path on the stack)
  int nargs = lua_gettop(L) - 1;

  // lua_load returns a status instead of raising, so the file always closes.
  int status = lua_load(L, lua_sd_chunk_reader, &rdr, path, NULL);
  sd_spi_take();
  rdr.file.close();
  sd_spi_release();

  if (status != LUA_OK) {
    SLog.printf("[FS] _dofile_sd: load error: %s\n", lua_tostring(L, -1));
    return lua_error(L);
  }

  // Stack: [path, arg1, arg2, ..., chunk]
  // Move chunk to position 2 (after path), then remove path
  lua_insert(L, 2);
  lua_remove(L, 1);
  // Stack: [chunk, arg1, arg2, ...]

  if (lua_pcall(L, nargs, LUA_MULTRET, 0) != LUA_OK) {
    SLog.printf("[FS] _dofile_sd: exec error: %s\n", lua_tostring(L, -1));
    return lua_error(L);
  }

  return lua_gettop(L); // return whatever the script returned
}

// ── Lua PSRAM arena (ELF-launch fragmentation fix) ──────────────────────────
// Lua lives in its OWN multi_heap arena (not the shared PSRAM heap), placed above a
// deliberate free GAP. The gap is a sacrificial low region: ESP-IDF's TLSF heap
// serves a small request from the smallest-size-class free block (the gap), so the
// mesh / tile-decode / ESP-IDF churn we can't redirect carves from the gap instead
// of fragmenting the big block a heavy ELF needs. The arena is freed wholesale at
// ELF launch (luaTearDown), coalescing up into one large clean block for the module.
// lua_psram_alloc runs only on Core 0 (Lua is single-threaded) -> no lock needed.
#define LUA_GAP_BYTES      (1024u * 1024u)        // sacrificial: mesh + tile-decode + emoji churn
#define MAIN_HEAP_RESERVE  (3584u * 1024u)        // kept free for the Map (tile pool + canvases) + slack
#define LUA_ARENA_MIN      (1536u * 1024u)        // floor if PSRAM is tight (overflow spills to the gap)
#define LUA_ARENA_MAX      (3u * 1024u * 1024u)   // ceiling: Lua won't need more; don't starve the Map
// Collector pacing for the fixed-size arena (applied in setupLuaVGL). PAUSE: a
// new cycle starts when the heap reaches this percentage of the bytes the last
// cycle marked live (Lua default 250). STEPMUL: collector work per allocated
// byte (Lua default 200). Lua stores both in a 5-significant-bit format: 112
// encodes as 112.5%, 400 as 400%.
#define LUA_GC_PAUSE       112
#define LUA_GC_STEPMUL     400
static_assert(LV_MEM_SMALL_POOL_BYTES < LUA_GAP_BYTES,
              "LVGL's small-block pool is carved out of LUA_GAP_BYTES (lua_arena_create)");
static multi_heap_handle_t s_lua_heap = NULL;
static uintptr_t s_lua_arena_base = 0;
static size_t    s_lua_arena_size = 0;

// Lua allocations that missed the arena and fell back to the shared PSRAM heap
// (cumulative since boot). A growing number means Lua's live set exceeds the
// arena — exactly the fragmentation the arena exists to prevent — so it's
// surfaced in the mesh task's periodic [HEAP] line rather than failing silently.
// Written on Core 0 (Lua alloc), read on Core 1 (log); aligned 32-bit, no lock.
volatile uint32_t g_lua_arena_spill_count = 0;

// Bytes Lua holds through lua_psram_alloc (arena + spilled) and the free bytes
// inside the arena, republished on every allocator call for the same [HEAP]
// line. Written on Core 0, read on Core 1, like the spill counter.
volatile uint32_t g_lua_heap_bytes = 0;
volatile uint32_t g_lua_arena_free_bytes = 0;

static inline bool lua_in_arena(void *p) {
  return s_lua_arena_base && (uintptr_t)p >= s_lua_arena_base &&
         (uintptr_t)p < s_lua_arena_base + s_lua_arena_size;
}

// ── Small-block strip ───────────────────────────────────────────────────────
// STRIP_HOLES free PSRAM blocks kept apart by small allocated blocks.
// small_strip_create() makes them once, in setup() right before the first
// luaBringUp(), at the start of the free space that the theme fonts, the gap
// and the Lua arena are then allocated from. Each hole is what is left of a
// block requested with STRIP_BLOCK_REQUEST bytes once that block is shrunk to
// 4: 256 bytes behind a 16-byte block where the heap adds its 12 poison
// bytes to a block (CONFIG_HEAP_POISONING_LIGHT, the S3 boards), 248 bytes
// behind a 12-byte block where it does not (the T-Display P4). Consecutive
// blocks are 4 bytes apart.
// TLSF serves a request from the smallest free block that fits it, so a PSRAM
// request of up to 244 bytes is served from one of these holes while one has
// room for it. The WiFi and GDMA drivers allocate objects of 40 to 184 bytes
// from PSRAM when WiFi connects and around a module's start and exit (a GDMA
// channel, the WiFi connection manager's records).
#define STRIP_HOLES         32
#define STRIP_BLOCK_REQUEST 264u

static uint32_t s_strip_bytes = 0;   // the address range the strip occupies

// The address a 1 MiB PSRAM block gets now: TLSF splits it off the start of
// the smallest free block that fits it. 0 when no block that large is free.
static uintptr_t psram_big_block_start() {
  void *probe = heap_caps_malloc(1024 * 1024, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (probe) heap_caps_free(probe);
  return (uintptr_t)probe;
}

static void small_strip_create() {
  void *fence[STRIP_HOLES + 1];
  const uintptr_t before = psram_big_block_start();
  // STRIP_HOLES + 1 blocks, one after the other.
  int n = 0;
  while (n <= STRIP_HOLES) {
    fence[n] = heap_caps_malloc(STRIP_BLOCK_REQUEST, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!fence[n]) break;
    n++;
  }
  // Shrunk in place, each leaves the rest of its block free behind it; the
  // next block keeps that hole apart from the one after it. The bytes freed
  // behind the last block merge with the free space there.
  int moved = 0;
  for (int i = 0; i < n; i++) {
    void *p = heap_caps_realloc(fence[i], 4, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p != fence[i]) moved++;
    if (p) fence[i] = p;
  }
  const uintptr_t after = psram_big_block_start();
  if (before && after > before) s_strip_bytes = (uint32_t)(after - before);
  if (n == STRIP_HOLES + 1 && moved == 0) {
    SLog.printf("[strip] %d holes, one every %u bytes from 0x%08X, %u bytes in all\n",
                STRIP_HOLES, (unsigned)((uintptr_t)fence[1] - (uintptr_t)fence[0]),
                (unsigned)(uintptr_t)fence[0], (unsigned)s_strip_bytes);
  } else {
    SLog.printf("[strip] FAIL: %d of %d blocks allocated, %d moved by the shrink\n",
                n, STRIP_HOLES + 1, moved);
  }
}

// Create the arena above a free gap (spacer trick — heap_caps_malloc can't take an
// address). Sized dynamically: grab as much as Lua can use, leaving MAIN_HEAP_RESERVE
// free for the Map's big buffers. Call at boot + each bring-up, BEFORE lua_newstate.
// LVGL's small-block pool (lv_mem_psram.c) and the small-block strip are part
// of LUA_GAP_BYTES: both were allocated at boot, lower in PSRAM, and the gap
// left free here is LUA_GAP_BYTES less their sizes.
static void lua_arena_create() {
  if (s_lua_heap) return;
  const size_t gap = LUA_GAP_BYTES - lv_mem_small_pool_size() - s_strip_bytes;
  void *spacer = heap_caps_malloc(gap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  size_t avail = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);  // block ABOVE the spacer
  size_t want  = (avail > MAIN_HEAP_RESERVE + LUA_ARENA_MIN) ? (avail - MAIN_HEAP_RESERVE)
                                                             : LUA_ARENA_MIN;
  if (want > LUA_ARENA_MAX) want = LUA_ARENA_MAX;
  void *blk = heap_caps_malloc(want, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (spacer) heap_caps_free(spacer);   // leave the GAP free below the arena
  if (!blk) {
    SLog.printf("[lua_arena] create FAILED (want %uKB, avail %uKB) -> Lua uses main heap\n",
                (unsigned)(want / 1024), (unsigned)(avail / 1024));
    return;
  }
  s_lua_heap = multi_heap_register(blk, want);
  if (!s_lua_heap) { heap_caps_free(blk); return; }
  s_lua_arena_base = (uintptr_t)blk;
  s_lua_arena_size = want;
  SLog.printf("[lua_arena] %uKB @0x%08X (gap %uKB reserve %uKB avail %uKB); psram largest now %uKB\n",
              (unsigned)(want / 1024), (unsigned)(uintptr_t)blk,
              (unsigned)(gap / 1024), (unsigned)(MAIN_HEAP_RESERVE / 1024),
              (unsigned)(avail / 1024),
              (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) / 1024));
}

// Free the whole arena back to the main heap. Call AFTER lua_close (so every arena
// object is already freed); the block coalesces up into the big region for the ELF.
static void lua_arena_destroy() {
  if (!s_lua_heap) return;
  void *blk = (void *)s_lua_arena_base;
  s_lua_heap = NULL;
  s_lua_arena_base = 0;
  s_lua_arena_size = 0;
  g_lua_arena_free_bytes = 0;
  heap_caps_free(blk);
  SLog.printf("[lua_arena] freed; psram largest now %uKB\n",
              (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) / 1024));
}

// PSRAM allocator for Lua. Routes through the arena (multi_heap) when it exists,
// falling back to the shared PSRAM heap (small Lua objects -> TLSF puts them in the
// gap). osize is Lua's valid old size (only when ptr != NULL) for cross-heap memcpy.
static void *lua_psram_route(void *ud, void *ptr, size_t osize, size_t nsize) {
    (void)ud;
    if (nsize == 0) {                       // free
        if (ptr) {
            if (lua_in_arena(ptr)) multi_heap_free(s_lua_heap, ptr);
            else                   heap_caps_free(ptr);
        }
        return NULL;
    }
    if (s_lua_heap) {
        bool was_in = lua_in_arena(ptr);    // ptr==NULL -> false
        void *p = multi_heap_realloc(s_lua_heap, was_in ? ptr : NULL, nsize);
        if (p) {
            if (ptr && !was_in) {           // pulled a prior fallback obj into the arena
                memcpy(p, ptr, osize < nsize ? osize : nsize);
                heap_caps_free(ptr);
            }
            return p;
        }
        // Arena full -> fall back to the shared heap (small objs land in the gap).
        g_lua_arena_spill_count++;
        void *q = heap_caps_realloc(was_in ? NULL : ptr, nsize, MALLOC_CAP_SPIRAM);
        if (q && was_in) {                  // moved an arena obj out -> copy + free old
            memcpy(q, ptr, osize < nsize ? osize : nsize);
            multi_heap_free(s_lua_heap, ptr);
        }
        return q;
    }
    // No arena (pre-create / create failed): plain shared-heap realloc.
    return heap_caps_realloc(ptr, nsize, MALLOC_CAP_SPIRAM);
}

// The lua_Alloc given to lua_newstate: routes the request, then republishes the
// [HEAP] figures. For a new block (ptr == NULL) Lua passes an object-type tag
// in osize, not a size.
static void *lua_psram_alloc(void *ud, void *ptr, size_t osize, size_t nsize) {
    void *r = lua_psram_route(ud, ptr, osize, nsize);
    if (nsize == 0) {
        if (ptr) g_lua_heap_bytes -= osize;
    } else if (r) {
        g_lua_heap_bytes += nsize - (ptr ? osize : 0);
    }
    g_lua_arena_free_bytes = s_lua_heap ? multi_heap_free_size(s_lua_heap) : 0;
    return r;
}


// lvgl.Font(name, size) — luavgl's font-extension hook. "ui" (alias "theme")
// resolves to the ui role, "text" to the text role — both emoji-wrapped at
// any size (see theme_font.cpp). Anything else returns NULL so luavgl's
// builtin resolution raises its normal "cannot create font" error.
static const lv_font_t *meshpunk_make_font(const char *name, int size, int weight) {
  (void)weight;
  if (!name) return NULL;
  if (strcasecmp(name, "ui") == 0 || strcasecmp(name, "theme") == 0)
    return theme_font_sized(THEME_FONT_UI, size);
  if (strcasecmp(name, "text") == 0)
    return theme_font_sized(THEME_FONT_TEXT, size);
  return NULL;
}

// "ui"/"text" role-string parse shared by the font bindings. Returns false on
// anything else (the binding then reports failure to Lua).
static bool parse_font_role(const char *s, theme_font_role_t *out) {
  if (!s) return false;
  if (strcasecmp(s, "ui") == 0)   { *out = THEME_FONT_UI;   return true; }
  if (strcasecmp(s, "text") == 0) { *out = THEME_FONT_TEXT; return true; }
  return false;
}

// _gblink_status() -> int. T-Deck peer-link status for Lua launchers:
// 0 none, 1 cable session up, 2 session + peer's game attached (low 2 bits);
// bit 0x4 = this deck is the USB-host side. The GameBoy launcher uses >0 to
// warn that launching will pause the mesh radio for the linked session.
static int lua_gblink_status(lua_State *Ls) {
  lua_pushinteger(Ls, tdeck_link_status());
  return 1;
}

// ── USB drive mode bindings (usb_msc_dev.cpp; Tools/"USB Drive" app) ────────
static int lua_usbdrive_start(lua_State *Ls) {
  lua_pushboolean(Ls, usbdrive_start() ? 1 : 0);
  return 1;
}
static int lua_usbdrive_stop(lua_State *Ls) {
  usbdrive_stop();
  return 0;
}
static int lua_usbdrive_ping(lua_State *Ls) {
  usbdrive_ping();
  return 0;
}
static int lua_usbdrive_status(lua_State *Ls) {
  UsbDriveStatus st;
  usbdrive_status(&st);
  lua_newtable(Ls);
  lua_pushboolean(Ls, st.active);        lua_setfield(Ls, -2, "active");
  lua_pushboolean(Ls, st.connected);     lua_setfield(Ls, -2, "connected");
  lua_pushboolean(Ls, st.ejected);       lua_setfield(Ls, -2, "ejected");
  lua_pushboolean(Ls, st.host_latched);  lua_setfield(Ls, -2, "host_latched");
  lua_pushinteger(Ls, (lua_Integer)st.reads);  lua_setfield(Ls, -2, "reads");
  lua_pushinteger(Ls, (lua_Integer)st.writes); lua_setfield(Ls, -2, "writes");
  lua_pushnumber(Ls, (lua_Number)st.bytes);    lua_setfield(Ls, -2, "bytes");
  lua_pushstring(Ls, st.fail ? st.fail : "");  lua_setfield(Ls, -2, "fail");
  return 1;
}

void setupLuaVGL() {
  // (Runtime TTF fonts are initialized in luaBringUp(), BEFORE the Lua arena —
  // the ~430KB buffers must land below the gap, not inside it. See luaBringUp.)

  // Create Lua state with PSRAM allocator (5.5 needs an explicit string-hash
  // seed; esp_random() is the hardware TRNG)
  L = lua_newstate(lua_psram_alloc, NULL, esp_random());
  if (!L) {
    SLog.println("Failed to create Lua state");
    return;
  }

  // Collector pacing (LUA_GC_PAUSE / LUA_GC_STEPMUL, defined with the arena).
  lua_gc(L, LUA_GCPARAM, LUA_GCPPAUSE, LUA_GC_PAUSE);
  lua_gc(L, LUA_GCPARAM, LUA_GCPSTEPMUL, LUA_GC_STEPMUL);

  // Open standard Lua libraries
  luaL_openlibs(L);

  // Initialize LuaVGL
  luaL_requiref(L, "lvgl", luaopen_lvgl, 1);
  lua_pop(L, 1);
  luavgl_set_font_extension(L, meshpunk_make_font, NULL);

  // The OSK's keyboard widget (lvgl.PunkKeyboard / obj:PunkKeyboard{}). Must
  // follow luaopen_lvgl: it chains onto luavgl's buttonmatrix metatable.
  punk_keyboard_lua_register(L);

  // T-Deck peer link (gblink)
  lua_register(L, "_gblink_status", lua_gblink_status);

  // USB drive mode (share the SD card with a PC)
  lua_register(L, "_usbdrive_start", lua_usbdrive_start);
  lua_register(L, "_usbdrive_stop", lua_usbdrive_stop);
  lua_register(L, "_usbdrive_ping", lua_usbdrive_ping);
  lua_register(L, "_usbdrive_status", lua_usbdrive_status);

  // Register WiFi functions: the station's control and status bindings
  // (radio/wifi_station.h), then the network transfers.
  wifi_station_lua_register(L);
  lua_register(L, "_wifi_fetch", lua_wifi_fetch);
  lua_register(L, "_wifi_download_file", lua_wifi_download_file);
  lua_register(L, "_wifi_download_end", lua_wifi_download_end);
  lua_register(L, "_eth_get_enabled", lua_eth_get_enabled);
  lua_register(L, "_eth_set_enabled", lua_eth_set_enabled);
  lua_register(L, "_inflate", lua_inflate);

  // Mesh bridge: the _mesh_* surface is the active protocol's
  // (proto_slot_lua_open below registers it last); the stub block first, so
  // a stale app's call gets (nil, reason) under any protocol.
  lua_register(L, "_mesh_pkt_capture", lua_mesh_pkt_capture);
  lua_register(L, "_mesh_pkt_poll", lua_mesh_pkt_poll);
  // Universal names: capture is protocol-agnostic (rcap), so the Packets app
  // works under any protocol. The _mesh_* names above stay as aliases
  // until the shipped app is republished.
  lua_register(L, "_pkt_capture", lua_mesh_pkt_capture);
  lua_register(L, "_pkt_poll", lua_mesh_pkt_poll);

  // Unread counters (C-side so they survive Lua teardown during ELF runs)
  lua_register(L, "_mesh_unread_total", lua_mesh_unread_total);

  // Notification history (C-side generic store, survives Lua teardown)
  lua_register(L, "_notify_log_unseen", lua_notify_log_unseen);
  lua_register(L, "_notify_log_get", lua_notify_log_get);
  lua_register(L, "_notify_log_seen", lua_notify_log_seen);
  lua_register(L, "_notify_log_clear", lua_notify_log_clear);
  // Post a notification from Lua: bell-log record + melody/blink under the
  // user's notification settings (same path the mesh RX handlers use).
  lua_register(L, "_notify_post", [](lua_State *L) -> int {
    notify_post(luaL_checkstring(L, 1));
    return 0;
  });

  // The battery's last reading (power/battery.h): millivolts (0 = no
  // measurement), the percent the firmware works with (nil without a
  // measurement), outside power seen (how the board tells it:
  // _device_caps().outside_power; false where it cannot).
  lua_register(L, "_get_battery_mv", [](lua_State *L) -> int {
    lua_pushinteger(L, battery_mv());
    const int pct = battery_pct();
    if (pct >= 0) lua_pushinteger(L, pct);
    else          lua_pushnil(L);
    lua_pushboolean(L, battery_external());
    return 3;
  });

  // The battery limits in percent (power/battery.h): warn at, power off at
  // (0 = never). _set answers true, or false and what is wrong.
  lua_register(L, "_battery_limits_get", [](lua_State *L) -> int {
    int warn = 0;   // one declaration a line: lua_register is a macro
    int off = 0;
    battery_limits(&warn, &off);
    lua_pushinteger(L, warn);
    lua_pushinteger(L, off);
    return 2;
  });
  lua_register(L, "_battery_limits_set", [](lua_State *L) -> int {
    const char* why = battery_set_limits((int)luaL_checkinteger(L, 1),
                                         (int)luaL_checkinteger(L, 2));
    if (why) {
      lua_pushboolean(L, false);
      lua_pushstring(L, why);
      return 2;
    }
    firmware_prefs_save();
    lua_pushboolean(L, true);
    return 1;
  });

  // Device capability table for Lua (apps adapt per board; input specifics
  // come from _input_caps in the input layer).
  lua_register(L, "_device_caps", [](lua_State *L) -> int {
    lua_newtable(L);
    lua_pushstring(L, MESHPUNK_BOARD_NAME);        lua_setfield(L, -2, "name");
    // The build target of the ELF modules this CPU loads, and the SoC: the
    // App Library's `requires` tokens and `files_<target>` lists.
    lua_pushstring(L, ELF_HOST_ARCH);              lua_setfield(L, -2, "arch");
    lua_pushstring(L, MESHPUNK_CHIP_NAME);         lua_setfield(L, -2, "chip");
    lua_pushinteger(L, display_dev_width());       lua_setfield(L, -2, "screen_w");
    lua_pushinteger(L, display_dev_height());      lua_setfield(L, -2, "screen_h");
    lua_pushinteger(L, display_dev_orientation()); lua_setfield(L, -2, "orientation");
    switch (audio_dev_kind()) {
      case AUDIO_DEV_I2S:    lua_pushstring(L, "i2s");    break;
      case AUDIO_DEV_BUZZER: lua_pushstring(L, "buzzer"); break;
      default:               lua_pushstring(L, "none");   break;
    }
    lua_setfield(L, -2, "audio");
    lua_pushboolean(L, battery_pct() >= 0);          lua_setfield(L, -2, "battery");
    // absent = the board cannot tell outside power, else how it does:
    // "sensor", "voltage" or "learning" (power/power_dev.h)
    const char* ext_kind = power_dev_external_power_kind();
    if (ext_kind) { lua_pushstring(L, ext_kind); lua_setfield(L, -2, "outside_power"); }
    lua_pushboolean(L, power_dev_usb_port_power()); lua_setfield(L, -2, "usb_power");
    lua_pushboolean(L, ethernet_available());      lua_setfield(L, -2, "eth");
    // absent = no microphone; "usb" = none on the board, and the build takes
    // USB microphones
    switch (mic_hw_kind()) {
      case MIC_DEV_ES7210: lua_pushstring(L, "es7210"); lua_setfield(L, -2, "mic"); break;
      case MIC_DEV_ES8311: lua_pushstring(L, "es8311"); lua_setfield(L, -2, "mic"); break;
      case MIC_DEV_ES7243E: lua_pushstring(L, "es7243e"); lua_setfield(L, -2, "mic"); break;
      default:
        if (usbmic_supported()) { lua_pushstring(L, "usb"); lua_setfield(L, -2, "mic"); }
        break;
    }
    lua_pushboolean(L, usbmic_supported());        lua_setfield(L, -2, "usb_mic");
    // absent = no camera; "usb" = no sensor, and the build takes USB cameras
    if (cam_hw_kind() == CAM_DEV_OV2710) {
      lua_pushstring(L, "ov2710");                  lua_setfield(L, -2, "camera");
    } else if (cam_usb_supported()) {
      lua_pushstring(L, "usb");                     lua_setfield(L, -2, "camera");
    }
    // The plugin loader's ABI version (plugin/plugin_abi.h).
    lua_pushinteger(L, PLUGIN_ABI_VERSION);         lua_setfield(L, -2, "plugin");
    lua_pushboolean(L, radio_hal_antenna_switch()); lua_setfield(L, -2, "antenna_switch");
    lua_pushstring(L, proto_slot_active(lora_slot())); lua_setfield(L, -2, "lora_proto");
    return 1;
  });

  // The file the ELF loader opens for `path` on this CPU: "<x>.elf" becomes
  // "<x>.rv32.elf" on the T-Display P4 (elf_arch_path), the path itself
  // elsewhere. Launchers check that file exists before offering a launch.
  // Usage: local file = _elf_arch_path(app_dir .. "/nes.app.elf")
  lua_register(L, "_elf_arch_path", [](lua_State *L) -> int {
    // lua_register is a macro: one declaration per line, commas only inside
    // parentheses.
    char out[512];
    elf_arch_path(luaL_checkstring(L, 1), out, sizeof(out));
    lua_pushstring(L, out);
    return 1;
  });

  // ── Protocol slots (radio/proto_slot.h), one surface for every slot ──────
  // Registered before the LoRa slot's Lua surface opens below, so a
  // protocol cannot bind these names (proto_slot_lua_bind skips a name that
  // is already a global).
  // _proto_slots() -> { { slot, label, saved, active, running, live, chip, abi, needs }, ... }
  // in registration order. slot, label, saved, active: strings ("none" for
  // an empty slot's active); running: the protocol runs; live: true for
  // every slot (a new choice runs without a restart; the key stays for apps
  // written when the LoRa slot's choice took one); chip: false when the
  // slot's chip did not answer at boot (ProtoSlotDesc.present), else true;
  // abi: the newest module ABI version the slot loads (an app checks it
  // before it offers a protocol that needs a newer one); needs: the
  // "<slot>:<id>[@<build>]" of the protocol the slot's protocol depends on
  // (ProtoOps.needs), nil when none.
  // Usage: for _, s in ipairs(_proto_slots()) do ... end
  lua_register(L, "_proto_slots", [](lua_State *L) -> int {
    const int n = proto_slot_count();
    lua_createtable(L, n, 0);
    for (int i = 0; i < n; i++) {
      ProtoSlot* ps = proto_slot_at(i);
      const ProtoSlotDesc* pd = proto_slot_desc(ps);
      lua_createtable(L, 0, 9);
      lua_pushstring(L, pd->slot);                 lua_setfield(L, -2, "slot");
      lua_pushstring(L, pd->label);                lua_setfield(L, -2, "label");
      lua_pushstring(L, proto_slot_saved(ps));     lua_setfield(L, -2, "saved");
      lua_pushstring(L, proto_slot_active(ps));    lua_setfield(L, -2, "active");
      lua_pushboolean(L, proto_slot_running(ps));  lua_setfield(L, -2, "running");
      lua_pushboolean(L, 1);                       lua_setfield(L, -2, "live");
      lua_pushboolean(L, !pd->present || pd->present()); lua_setfield(L, -2, "chip");
      lua_pushinteger(L, (lua_Integer)pd->abi_max); lua_setfield(L, -2, "abi");
      const ProtoOps* po = proto_slot_ops(ps);
      if (po && po->needs) { lua_pushstring(L, po->needs); lua_setfield(L, -2, "needs"); }
      lua_rawseti(L, -2, i + 1);
    }
    return 1;
  });

  // _proto_list(slot) -> { { id = "<id>", builtin = <bool> }, ... }: the ids
  // proto_slot_list gives for the slot (its built-ins, then the folders under
  // the slot's dir that hold a module for this CPU), without "none". The
  // engine leaves out a built-in "none"; a module folder named "none" is
  // left out here. nil when the device has no slot of that name.
  // Usage: local rows = _proto_list("ble")
  lua_register(L, "_proto_list", [](lua_State *L) -> int {
    ProtoSlot* ps = proto_slot_find(luaL_checkstring(L, 1));
    if (!ps) { lua_pushnil(L); return 1; }
    // (lua_register is a macro: a comma outside parentheses would split its
    // third argument, so ctx is filled by assignment.)
    struct ListCtx { lua_State* L; int n; };
    ListCtx ctx;
    ctx.L = L;
    ctx.n = 0;
    lua_newtable(L);
    proto_slot_list(ps, [](const char* id, bool builtin, void* p) {
      ListCtx* c = (ListCtx*)p;
      if (strcmp(id, "none") == 0) return;
      lua_newtable(c->L);
      lua_pushstring(c->L, id);        lua_setfield(c->L, -2, "id");
      lua_pushboolean(c->L, builtin);  lua_setfield(c->L, -2, "builtin");
      lua_rawseti(c->L, -2, ++c->n);
    }, &ctx);
    return 1;
  });

  // _proto_set(slot, id [, persist [, app]]) -> ok [, reason].
  // proto_slot_apply with persist (default true). The WiFi, BLE and keyboard
  // slots switch now; a refusal changes nothing and names why. The LoRa slot
  // switches with the Lua session down: an accepted choice gives true,
  // "switching", and the switch runs at the top of the next loop() pass
  // (this session ends there; _proto_switch_take() in the next one gives
  // the result and `app`, a string kept with the request). It is refused
  // with "busy: USB drive or link session" while either owns the hardware.
  // ok and persist: the settings file is saved (for the LoRa slot when the
  // switch has run). persist false: the saved choice and the settings file
  // stay as they are. An unknown slot name: false, "no such slot". An id
  // that is not 1 to 23 characters of [a-z0-9_]: false, "invalid id".
  // Usage: local ok, why = _proto_set("ble", "none", false)
  //        local ok, why = _proto_set("lora", "mtlite", true, "Settings/Lora")
  lua_register(L, "_proto_set", [](lua_State *L) -> int {
    ProtoSlot* ps = proto_slot_find(luaL_checkstring(L, 1));
    const char* id = luaL_checkstring(L, 2);
    bool persist = lua_isnoneornil(L, 3) ? true : (bool)lua_toboolean(L, 3);
    const char* app = lua_type(L, 4) == LUA_TSTRING ? lua_tostring(L, 4) : nullptr;
    if (!ps) {
      lua_pushboolean(L, 0);
      lua_pushstring(L, "no such slot");
      return 2;
    }
    if (proto_slot_desc(ps)->lua_down && (usbdrive_active() || mesh_task_paused)) {
      lua_pushboolean(L, 0);
      lua_pushstring(L, "busy: USB drive or link session");
      return 2;
    }
    const char* reason = nullptr;
    bool ok = proto_slot_apply(ps, id, persist, &reason, app);
    const bool waits = ok && reason && strcmp(reason, "switching") == 0;
    if (ok && persist && !waits) {
      firmware_prefs_save();
      SLog.printf("[PROTO] %s slot: saved choice '%s'\n",
                  proto_slot_desc(ps)->slot, proto_slot_saved(ps));
    }
    lua_pushboolean(L, ok);
    if (reason) { lua_pushstring(L, reason); return 2; }
    return 1;
  });

  // _proto_switch_take() -> nil, or { slot, id, ok, reason, app }: the result
  // of the last LoRa switch _proto_set asked for, once. ok: the protocol id
  // runs; reason: why not ("" when ok); app: what _proto_set was handed (""
  // for none).
  // Usage: local r = _proto_switch_take()
  lua_register(L, "_proto_switch_take", [](lua_State *L) -> int {
    ProtoSwitchResult r;
    if (!proto_slot_switch_take(&r)) { lua_pushnil(L); return 1; }
    lua_createtable(L, 0, 5);
    lua_pushstring(L, r.slot);    lua_setfield(L, -2, "slot");
    lua_pushstring(L, r.id);      lua_setfield(L, -2, "id");
    lua_pushboolean(L, r.ok);     lua_setfield(L, -2, "ok");
    lua_pushstring(L, r.reason);  lua_setfield(L, -2, "reason");
    lua_pushstring(L, r.app);     lua_setfield(L, -2, "app");
    return 1;
  });

  // Antenna switch on boards with one (_device_caps().antenna_switch — the
  // T-Display P4's SKY13453: the internal antenna or the MMCX connector). No
  // argument reads the selection; a boolean argument (true = external) moves
  // the switch at once and persists the choice (firmware pref antenna=). The
  // write is refused while a transmission is on the air; the third result
  // names the reason.
  // Usage: local external = _radio_antenna()              -- read
  //        local ok, external, why = _radio_antenna(true)  -- write
  lua_register(L, "_radio_antenna", [](lua_State *L) -> int {
    if (lua_gettop(L) >= 1 && !lua_isnil(L, 1)) {
      const char* why = radio_hal_set_antenna(lua_toboolean(L, 1));
      if (!why) firmware_prefs_save();
      lua_pushboolean(L, why == nullptr);
      lua_pushboolean(L, radio_hal_antenna_external());
      lua_pushstring(L, why ? why : "");
      return 3;
    }
    lua_pushboolean(L, radio_hal_antenna_external());
    return 1;
  });

  // Firmware update channel (Settings/Firmware). No argument reads it; a
  // string argument persists it and takes effect on the next check — unlike
  // the protocol choice there is nothing to reload, the channel only decides
  // which GitHub repo _ota_check polls. Returns the sanitized id actually
  // stored; anything that is not a known channel becomes "stable".
  // Usage: local id = _ota_channel()        -- read
  //        local id = _ota_channel("dev")   -- write
  lua_register(L, "_ota_channel", [](lua_State *L) -> int {
    if (lua_gettop(L) >= 1 && !lua_isnil(L, 1)) {
      const char* id = luaL_checkstring(L, 1);
      ota_channel_set_requested(id);
      firmware_prefs_save();
      SLog.printf("[OTA] update channel set to '%s'\n", ota_channel_requested());
    }
    lua_pushstring(L, ota_channel_requested());
    return 1;
  });

  // Register Storage bridge functions
  lua_register(L, "_storage_get_info", lua_storage_get_info);
  lua_register(L, "_storage_set_use_sd", lua_storage_set_use_sd);
  lua_register(L, "_storage_set_wear_protect", lua_storage_set_wear_protect);

  // Message / routing history retention, in days (0 = unlimited). Drives the
  // routing-log prune and (Phase 4) the text-log age prune.
  lua_register(L, "_msg_retain_get", [](lua_State *L) -> int {
    lua_pushinteger(L, msg_retain_days);
    return 1;
  });
  lua_register(L, "_msg_retain_set", [](lua_State *L) -> int {
    int v = (int)luaL_checkinteger(L, 1);
    if (v < 0) v = 0;
    if (v > 3650) v = 3650;
    msg_retain_days = (uint16_t)v;
    mstore::set_retain_days(msg_retain_days);
    firmware_prefs_save();
    lua_pushboolean(L, 1);
    return 1;
  });

  // ── Universal store surface (_store_*) ─────────────────────────────
  // Name/peer-keyed readers over mstore; work under EVERY protocol.
  // Lock contract: readers run WITHOUT MESH_LOCK (mstore does its own SD
  // locking; lua pushes must not longjmp with the mesh lock held); the unread
  // counters take MESH_LOCK like every other unread accessor.
  lua_register(L, "_store_summaries", [](lua_State *L) -> int {
    // No channel table at the store layer — DM threads only. A protocol that
    // owns a channel list overrides this (the meshcore package does).
    return mstore::push_msg_summaries(L, nullptr, 0);
  });
  lua_register(L, "_store_channel_msgs", [](lua_State *L) -> int {
    const char* name = luaL_checkstring(L, 1);
    int max = (int)luaL_optinteger(L, 2, 0);
    return mstore::push_channel_messages(L, name, max);
  });
  lua_register(L, "_store_dm_msgs", [](lua_State *L) -> int {
    const char* peer = luaL_checkstring(L, 1);
    int max = (int)luaL_optinteger(L, 2, 0);
    return mstore::push_dm_messages(L, peer, max);
  });
  lua_register(L, "_store_dm_threads", [](lua_State *L) -> int {
    return mstore::push_dm_thread_names(L);
  });
  // The optional fifth argument is our node name: our own messages on the page
  // then carry `repeats` and `outcome` (mesh_store.h push_chat_page).
  lua_register(L, "_store_chat_page_channel", [](lua_State *L) -> int {
    const char* name = luaL_checkstring(L, 1);
    int mode        = (int)luaL_optinteger(L, 2, 0);
    uint32_t cursor = (uint32_t)luaL_optinteger(L, 3, 0);
    int count       = (int)luaL_optinteger(L, 4, 20);
    const char* me  = luaL_optstring(L, 5, nullptr);
    return mstore::push_chat_page(L, true, name, mode, cursor, count, me);
  });
  lua_register(L, "_store_chat_page_dm", [](lua_State *L) -> int {
    const char* peer = luaL_checkstring(L, 1);
    int mode        = (int)luaL_optinteger(L, 2, 0);
    uint32_t cursor = (uint32_t)luaL_optinteger(L, 3, 0);
    int count       = (int)luaL_optinteger(L, 4, 20);
    const char* me  = luaL_optstring(L, 5, nullptr);
    return mstore::push_chat_page(L, false, peer, mode, cursor, count, me);
  });
  lua_register(L, "_store_unread_channel", [](lua_State *L) -> int {
    const char* name = luaL_checkstring(L, 1);
    MESH_LOCK(); uint16_t n = mstore::unread_channel(name); MESH_UNLOCK();
    lua_pushinteger(L, n); return 1;
  });
  lua_register(L, "_store_unread_dm", [](lua_State *L) -> int {
    const char* name = luaL_checkstring(L, 1);
    MESH_LOCK(); uint16_t n = mstore::unread_dm(name); MESH_UNLOCK();
    lua_pushinteger(L, n); return 1;
  });
  lua_register(L, "_store_unread_clear_channel", [](lua_State *L) -> int {
    const char* name = luaL_checkstring(L, 1);
    MESH_LOCK(); mstore::unread_clear_channel(name); MESH_UNLOCK();
    return 0;
  });
  lua_register(L, "_store_unread_clear_dm", [](lua_State *L) -> int {
    const char* name = luaL_checkstring(L, 1);
    MESH_LOCK(); mstore::unread_clear_dm(name); MESH_UNLOCK();
    return 0;
  });
  lua_register(L, "_store_unread_total", lua_mesh_unread_total);
  // Routing store readers (Map replay/meshprint) — pure mstore, name-keyed.
  lua_register(L, "_store_routing_query", [](lua_State *L) -> int {
    const char *sender = lua_isnoneornil(L, 1) ? nullptr : luaL_checkstring(L, 1);
    uint32_t since = (uint32_t)luaL_optinteger(L, 2, 0);
    uint32_t until = (uint32_t)luaL_optinteger(L, 3, 0);
    return mstore::push_routing_query(L, sender, since, until);
  });
  lua_register(L, "_store_routing_senders", [](lua_State *L) -> int {
    const char *query = lua_isnoneornil(L, 1) ? nullptr : luaL_checkstring(L, 1);
    int max = (int)luaL_optinteger(L, 2, 64);
    return mstore::push_routing_senders(L, query, max);
  });
  // Retention cap — mstore-direct, registered under both names.
  lua_register(L, "_store_set_max_messages", lua_mesh_set_max_messages);

  // ── Map node sources (universal) ───────────────────────────────────
  // Node positions per protocol, read from FILES — so the Map can draw both
  // protocols at once, no matter which protocol is running this boot.
  //   _map_nodes("meshcore") -> contacts.bin + contacts_arch.bin (143-byte
  //     records, last record per pubkey wins; gps stored in 1e-6 degrees)
  //   _map_nodes("<proto>")  -> <prefix>/<proto>/peers text records
  //     (lat/lon in 1e-7 degrees, ptime = our clock when heard)
  // Each entry: { name, lat, lon, heard } — only nodes WITH a position.
  lua_register(L, "_map_nodes", lua_map_nodes);

  // ── Universal protocol-ops surface (_lora_proto_*) ─────────────────
  // The generic TX/peers/config surface over the active protocol's vtable
  // (ABI: called on Core 0 under MESH_LOCK).
  lua_register(L, "_lora_proto_send_channel", [](lua_State *L) -> int {
    const char* name = luaL_checkstring(L, 1);
    const char* text = luaL_checkstring(L, 2);
    const LoraProtoOps* ops = lora_slot_ops();
    bool ok = false;
    if (ops->send_channel_text) {
      MESH_LOCK(); ok = ops->send_channel_text(name, text); MESH_UNLOCK();
    }
    lua_pushboolean(L, ok); return 1;
  });
  lua_register(L, "_lora_proto_send_text", [](lua_State *L) -> int {
    const char* peer = luaL_checkstring(L, 1);
    const char* text = luaL_checkstring(L, 2);
    const LoraProtoOps* ops = lora_slot_ops();
    bool ok = false;
    if (ops->send_text) {
      MESH_LOCK(); ok = ops->send_text(peer, text); MESH_UNLOCK();
    }
    lua_pushboolean(L, ok); return 1;
  });
  lua_register(L, "_lora_proto_peers", [](lua_State *L) -> int {
    int max = (int)luaL_optinteger(L, 1, 64);
    if (max < 1) max = 1;
    if (max > 128) max = 128;
    const LoraProtoOps* ops = lora_slot_ops();
    lua_newtable(L);
    if (!ops->get_peers) return 1;
    LoraProtoPeer* rows = (LoraProtoPeer*)heap_caps_malloc(
        sizeof(LoraProtoPeer) * max, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!rows) return 1;
    MESH_LOCK();
    int n = ops->get_peers(rows, max);
    MESH_UNLOCK();
    for (int i = 0; i < n; i++) {
      lua_newtable(L);
      lua_pushstring(L, rows[i].id);              lua_setfield(L, -2, "id");
      lua_pushstring(L, rows[i].name);            lua_setfield(L, -2, "name");
      lua_pushinteger(L, rows[i].last_heard);     lua_setfield(L, -2, "last_heard");
      lua_pushnumber(L, rows[i].snr);             lua_setfield(L, -2, "snr");
      lua_pushnumber(L, rows[i].rssi);            lua_setfield(L, -2, "rssi");
      lua_rawseti(L, -2, i + 1);
    }
    heap_caps_free(rows);
    return 1;
  });
  // Optional trailing protocol id: matching the ACTIVE protocol goes through
  // its vtable (live validation and effects); any other id edits that
  // protocol's own cfg/notify files, which it re-validates at its next boot.
  // This is why settings apps are never gated on the active protocol.
  lua_register(L, "_lora_proto_config_get", [](lua_State *L) -> int {
    const char* key = luaL_checkstring(L, 1);
    const char* id  = luaL_optstring(L, 2, NULL);
    // Sized for the largest value a protocol serves: an 8-channel network URL
    // (base64url ChannelSet) runs ~600 chars.
    char buf[768];
    int n = 0;
    if (id && strcmp(id, proto_slot_active(lora_slot())) != 0) {
      n = lora_proto_offline_config_get(id, key, buf, sizeof(buf));
    } else {
      const LoraProtoOps* ops = lora_slot_ops();
      if (ops->get_config) {
        MESH_LOCK(); n = ops->get_config(key, buf, sizeof(buf)); MESH_UNLOCK();
      }
    }
    if (n <= 0) { lua_pushnil(L); return 1; }
    if (n > (int)sizeof(buf)) n = sizeof(buf);
    lua_pushlstring(L, buf, (size_t)n);
    return 1;
  });
  lua_register(L, "_lora_proto_config_set", [](lua_State *L) -> int {
    const char* key = luaL_checkstring(L, 1);
    const char* val = luaL_checkstring(L, 2);
    const char* id  = luaL_optstring(L, 3, NULL);
    bool ok = false;
    if (id && strcmp(id, proto_slot_active(lora_slot())) != 0) {
      ok = lora_proto_offline_config_set(id, key, val);
    } else {
      const LoraProtoOps* ops = lora_slot_ops();
      if (ops->set_config) {
        MESH_LOCK(); ok = ops->set_config(key, val); MESH_UNLOCK();
      }
    }
    lua_pushboolean(L, ok); return 1;
  });

  // ── Protocol-binding stubs ─────────────────────────────────────────
  // Every MeshCore-era protocol name gets a stub returning (nil, reason);
  // the LoRa slot's protocol replaces the names it serves when its Lua
  // surface opens below (proto_slot_lua_open). A stray call from a stale app
  // under any other protocol gets an error value, never a missing global.
  // _mesh_unread_total (topbar) and the
  // _mesh_pkt_* capture aliases are excluded — those are protocol-agnostic
  // and registered above.
  {
    static const char* kMeshcoreOnly[] = {
      "_mesh_archive_compact", "_mesh_archive_count", "_mesh_archive_read",
      "_mesh_ble_scope_active", "_mesh_chat_page_channel", "_mesh_chat_page_dm",
      "_mesh_clear_contacts", "_mesh_delete_public", "_mesh_drop_contacts_cache",
      "_mesh_export_contact", "_mesh_export_private_key", "_mesh_generate_identity",
      "_mesh_get_advert_loc", "_mesh_get_autoadd", "_mesh_get_autoadd_max_hops",
      "_mesh_get_channel_messages", "_mesh_get_channel_scope", "_mesh_get_channels",
      "_mesh_get_client_repeat", "_mesh_get_contact_paths", "_mesh_get_contacts",
      "_mesh_get_dm_messages", "_mesh_get_dm_threads", "_mesh_get_flood_scope",
      "_mesh_get_message_paths", "_mesh_get_msg_repeat", "_mesh_get_msg_summaries",
      "_mesh_get_node_info", "_mesh_get_num_contacts", "_mesh_get_path_hash_mode",
      "_mesh_get_repeat_status", "_mesh_get_rx_boost", "_mesh_get_rx_info",
      "_mesh_import_contact", "_mesh_import_private_key", "_mesh_is_connected",
      "_mesh_login", "_mesh_login_room", "_mesh_logout", "_mesh_public_deleted",
      "_mesh_readd_contact", "_mesh_remove_contact", "_mesh_reset_path",
      "_mesh_restore_public", "_mesh_routing_query", "_mesh_routing_senders",
      "_mesh_search_contact_names", "_mesh_send_advert", "_mesh_send_channel",
      "_mesh_send_command", "_mesh_send_direct", "_mesh_send_public",
      "_mesh_send_request", "_mesh_set_advert_loc", "_mesh_set_autoadd",
      "_mesh_set_autoadd_max_hops", "_mesh_set_channel", "_mesh_set_channel_scope",
      "_mesh_set_client_repeat", "_mesh_set_config", "_mesh_set_contact_favorite",
      "_mesh_set_contact_path", "_mesh_set_flood_scope", "_mesh_set_max_messages",
      "_mesh_set_msg_repeat", "_mesh_set_path_hash_mode", "_mesh_set_rx_boost",
      "_mesh_share_contact", "_mesh_unread_channel", "_mesh_unread_clear_channel",
      "_mesh_unread_clear_dm", "_mesh_unread_dm",
      nullptr
    };
    for (int i = 0; kMeshcoreOnly[i]; i++) {
      lua_register(L, kMeshcoreOnly[i], [](lua_State *L) -> int {
        lua_pushnil(L);
        lua_pushstring(L, "meshcore not active");
        return 2;
      });
    }
    SLog.println("[PROTO] protocol Lua stubs registered (nil, 'meshcore not active')");
  }

  // Per-channel notification mode, keyed by channel NAME (see notify.h):
  // 0 = off, 1 = mention-only (default), 2 = every message.
  // Default surface: the mode store is the active protocol's. Registered
  // before the LoRa slot's Lua surface opens below, so a protocol's own pair
  // replaces these (the meshcore package's, modules/meshcore/mclua_reg.inc);
  // without one, reads return the shared default and writes are dropped.
  lua_register(L, "_notify_channel_get", [](lua_State* L) -> int {
    luaL_checkstring(L, 1);
    lua_pushinteger(L, NOTIFY_CHAN_MENTION);
    return 1;
  });
  lua_register(L, "_notify_channel_set", [](lua_State* L) -> int {
    luaL_checkstring(L, 1);
    int mode = (int)luaL_checkinteger(L, 2);
    if (mode < 0 || mode > NOTIFY_CHAN_ALL) mode = NOTIFY_CHAN_MENTION;
    lua_pushinteger(L, mode);
    return 1;
  });

  // The LoRa slot's protocol registers its own Lua bindings here (a package
  // ships its Lua surface the way it ships its apps): they replace the
  // firmware's stubs and defaults registered above, and firmware bindings
  // registered below replace same-named ones of the protocol. Nothing is
  // registered for a protocol without a Lua surface.
  proto_slot_lua_open(lora_slot(), L);

  lua_register(L, "_emoji_preload", lua_emoji_preload);
  lua_register(L, "_emoji_compose", lua_emoji_compose);
  lua_register(L, "_emoji_decompose", lua_emoji_decompose);
  lua_register(L, "_emoji_blob_count", lua_emoji_blob_count);
  lua_register(L, "_emoji_blob_list", lua_emoji_blob_list);
  lua_register(L, "_emoji_font_reload", lua_emoji_font_reload);

  // Register Filesystem bridge functions
  lua_register(L, "_list_dir", lua_list_dir);
  // Unified drive-aware _fs_* family (fs_bridge.cpp) — used by lib/fileman.lua
  fs_bridge_register(L);

  // In-memory image buffers (_img_*, img_bridge.cpp) — used by lib/imgview.lua
  img_bridge_register(L);

  // USB-OTG host manager (_usb_*) — used by Tools/USB (also PHY boot self-heal)
  usb_manager_register_lua(L);

  // On-device firmware update (_ota_*, ota_update.cpp) — used by Settings/Firmware
  ota_register_lua(L);

  // Lua client TCP/TLS sockets (_tcp_open + handle methods, lua_net.cpp)
  lua_net_register_lua(L);

  // System
  // Returns false (refused) while a USB drive session or a link session (mesh
  // paused) owns the hardware, as _system_poweroff does; otherwise restarts.
  lua_register(L, "_system_reboot", [](lua_State *L) -> int {
    if (usbdrive_active() || mesh_task_paused) { lua_pushboolean(L, false); return 1; }
    SLog.println("[SYSTEM] Reboot requested from Lua");
    delay(100);
    meshpunk_persist_and_quiesce("restart");
    // Panel off first, as power-off and standby do: a restart that cuts the
    // T-Display P4's DSI stream mid-frame leaves its panel showing a solid
    // colour until the next boot initialises it.
    display_dev_sleep(true);
    ESP.restart();
    return 0;
  });

  // Power menu (topbar battery drop-down). Both defer to the top of loop():
  // the Lua caller returns and paints its farewell first, then the action
  // runs on a clean Core-0 stack. Both return false (refused) while a USB
  // drive session or a link session (mesh paused) owns the hardware.
  lua_register(L, "_system_poweroff", [](lua_State *L) -> int {
    if (usbdrive_active() || mesh_task_paused) { lua_pushboolean(L, false); return 1; }
    SLog.println("[SYSTEM] Power off requested from Lua");
    s_poweroff_request = true;
    lua_pushboolean(L, true);
    return 1;
  });
  lua_register(L, "_system_standby", [](lua_State *L) -> int {
    if (usbdrive_active() || mesh_task_paused) { lua_pushboolean(L, false); return 1; }
    SLog.println("[SYSTEM] Standby requested from Lua");
    s_standby_request = true;
    lua_pushboolean(L, true);
    return 1;
  });

  // Heap stats: free + largest contiguous block for PSRAM and internal RAM.
  // Returns: psram_free, psram_largest, internal_free, internal_largest (bytes).
  // The largest-block value is what matters for big single allocations (e.g. an
  // LVGL canvas buffer), since total free can be fragmented.
  lua_register(L, "_heap_info", [](lua_State *L) -> int {
    lua_pushinteger(L, (lua_Integer)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    lua_pushinteger(L, (lua_Integer)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
    lua_pushinteger(L, (lua_Integer)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    lua_pushinteger(L, (lua_Integer)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    return 4;
  });


  // RTC epoch seconds (seeded from GPS once at boot, then free-running)
  lua_register(L, "_rtc_time", [](lua_State *L) -> int {
    MESH_LOCK();
    lua_Integer t = (lua_Integer)host_rtc->getCurrentTime();
    MESH_UNLOCK();
    lua_pushinteger(L, t);
    return 1;
  });

  // Effective timezone offset in minutes (resolves "auto" to longitude-derived offset).
  lua_register(L, "_rtc_tz_offset_minutes", [](lua_State *L) -> int {
    lua_pushinteger(L, (lua_Integer)tz_effective_offset_minutes());
    return 1;
  });

  // Returns current TZ setting: "auto" or a stringified integer (minutes).
  lua_register(L, "_rtc_tz_get", [](lua_State *L) -> int {
    lua_pushstring(L, tz_setting_str.c_str());
    return 1;
  });

  // _rtc_tz_set("auto") | _rtc_tz_set(<minutes:int>)
  // Examples: _rtc_tz_set("auto")  _rtc_tz_set(-300)  _rtc_tz_set(330) -- India
  // Returns: ok:bool, effective_offset:int
  lua_register(L, "_rtc_tz_set", [](lua_State *L) -> int {
    if (lua_isstring(L, 1) && !lua_isnumber(L, 1)) {
      const char* v = lua_tostring(L, 1);
      if (v && strcasecmp(v, "auto") == 0) {
        tz_is_auto = true;
        tz_setting_str = "auto";
        firmware_prefs_save();
        lua_pushboolean(L, 1);
        lua_pushinteger(L, (lua_Integer)tz_effective_offset_minutes());
        return 2;
      }
      lua_pushboolean(L, 0);
      lua_pushinteger(L, 0);
      return 2;
    }
    if (lua_isnumber(L, 1)) {
      int32_t m = (int32_t)lua_tointeger(L, 1);
      if (m < -14 * 60 || m > 14 * 60) {
        lua_pushboolean(L, 0);
        lua_pushinteger(L, 0);
        return 2;
      }
      tz_is_auto = false;
      tz_manual_minutes = m;
      tz_setting_str = String(m);
      firmware_prefs_save();
      lua_pushboolean(L, 1);
      lua_pushinteger(L, (lua_Integer)tz_effective_offset_minutes());
      return 2;
    }
    lua_pushboolean(L, 0);
    lua_pushinteger(L, 0);
    return 2;
  });

  lua_register(L, "_dst_get", [](lua_State *L) -> int {
    lua_pushboolean(L, dst_enabled ? 1 : 0);
    return 1;
  });

  lua_register(L, "_dst_set", [](lua_State *L) -> int {
    dst_enabled = lua_toboolean(L, 1);
    firmware_prefs_save();
    lua_pushboolean(L, 1);
    return 1;
  });

  // _gps_sync_start() — triggers a new GPS sync if one isn't already running.
  // Returns true if started, false if a sync is currently in progress.
  lua_register(L, "_gps_sync_start", [](lua_State *L) -> int {
    if (!gps_sync_done) {
      lua_pushboolean(L, 0);
      return 1;
    }
    gps_notify_wake();
    lua_pushboolean(L, 1);
    return 1;
  });

  // _gps_sync_status() — returns done:bool, has_location:bool.
  // has_location reports THIS cycle's outcome; the carried-over last-known
  // position (which survives failed cycles) is exposed via _gps_info instead.
  lua_register(L, "_gps_sync_status", [](lua_State *L) -> int {
    lua_pushboolean(L, gps_sync_done ? 1 : 0);
    lua_pushboolean(L, gps_loc_fixed_this_cycle ? 1 : 0);
    return 2;
  });

  // _gps_info() — returns syncing:bool, got_fix:bool, has_location:bool,
  //               lat:number, lng:number, sats:int, hdop:number
  lua_register(L, "_gps_info", [](lua_State *L) -> int {
    lua_pushboolean(L, !gps_sync_done ? 1 : 0);
    lua_pushboolean(L, gps_time_fix_valid ? 1 : 0);
    lua_pushboolean(L, gps_location_valid_at_fix ? 1 : 0);
    lua_pushnumber(L, gps_lat_at_fix);
    lua_pushnumber(L, gps_lng_at_fix);
    lua_pushinteger(L, (lua_Integer)gps_sats_at_fix);
    lua_pushnumber(L, gps_hdop_at_fix / 100.0);
    return 7;
  });

  // _gps_state() — live sync-cycle state for the Settings status panel:
  //   state:int  0=standby  1=probing baud  2=waiting for time
  //              3=hunting location  4=finishing (fix landed, sat-count grace)
  //   elapsed_s:int  seconds since this cycle started
  //   hunt_s:int     seconds since the time fix (location-hunt clock)
  //   budget_s:int   this cycle's location-hunt budget
  //   time_fix:bool, loc_fix:bool — THIS cycle's outcomes (last cycle's when
  //   standby; both reset on cycle restart)
  // Unlocked cross-core reads, same policy as _gps_info: torn values are
  // harmless for a 1 Hz status display.
  lua_register(L, "_gps_state", [](lua_State *L) -> int {
    int state;
    if (gps_sync_done)                  state = 0;
    else if (!gps_baud_locked)          state = 1;
    else if (!gps_time_fix_valid)       state = 2;
    else if (!gps_loc_fixed_this_cycle) state = 3;
    else                                state = 4;
    uint32_t now = millis();
    lua_pushinteger(L, state);
    lua_pushinteger(L, (lua_Integer)((now - gps_sync_start_ms) / 1000UL));
    lua_pushinteger(L, (lua_Integer)(gps_time_fix_valid ? (now - gps_fix_acquired_ms) / 1000UL : 0));
    lua_pushinteger(L, (lua_Integer)(gps_loc_hunt_ms / 1000UL));
    lua_pushboolean(L, gps_time_fix_valid ? 1 : 0);
    lua_pushboolean(L, gps_loc_fixed_this_cycle ? 1 : 0);
    return 6;
  });

  lua_register(L, "_clock_fmt_get", [](lua_State *L) -> int {
    lua_pushstring(L, clock_fmt_str.c_str());
    return 1;
  });

  lua_register(L, "_clock_fmt_set", [](lua_State *L) -> int {
    const char *v = luaL_checkstring(L, 1);
    clock_fmt_str = (strcmp(v, "12") == 0) ? "12" : "24";
    firmware_prefs_save();
    lua_pushboolean(L, 1);
    return 1;
  });

  // ── UI Theme ───────────────────────────────────────────────────────────────
  // The selected theme id is persisted here; the palette it maps to is pushed
  // live to the LVGL theme via _theme_apply_palette, and its background is drawn
  // entirely in Lua (lib/theme + lib/background).
  lua_register(L, "_theme_pref_get", [](lua_State *L) -> int {
    lua_pushstring(L, theme_pref_str.c_str());
    return 1;
  });

  lua_register(L, "_theme_pref_set", [](lua_State *L) -> int {
    const char *v = luaL_checkstring(L, 1);
    // Idempotent: theme.apply() runs at every boot, so only touch flash when the
    // selection actually changed (avoids a needless write each power-on).
    if (theme_pref_str != v) {
      theme_pref_str = String(v);
      firmware_prefs_save();
    }
    lua_pushboolean(L, 1);
    return 1;
  });

  // _theme_apply_palette(scr, card, text, grey, accent, btn_text, highlight,
  //                      accent_text, dark)
  // Each color is a "#rrggbb"/"rrggbb" string or a 0xRRGGBB integer. Re-cascades
  // to every live widget (no reboot); a no-op on the C side if unchanged.
  lua_register(L, "_theme_apply_palette", [](lua_State *L) -> int {
    auto parse = [&](int idx) -> uint32_t {
      if (lua_type(L, idx) == LUA_TNUMBER) {
        return (uint32_t)lua_tointeger(L, idx) & 0xFFFFFFu;
      }
      const char *s = lua_tostring(L, idx);
      if (!s) return 0;
      if (*s == '#') s++;
      return (uint32_t)strtoul(s, nullptr, 16) & 0xFFFFFFu;
    };
    uint32_t scr         = parse(1);
    uint32_t card        = parse(2);
    uint32_t text        = parse(3);
    uint32_t grey        = parse(4);
    uint32_t accent      = parse(5);
    uint32_t btn_text    = parse(6);
    uint32_t highlight   = parse(7);
    uint32_t accent_text = parse(8);
    bool dark = lua_isnoneornil(L, 9) ? true : (lua_toboolean(L, 9) != 0);
    lv_theme_meshpunk_set_palette(scr, card, text, grey, accent, btn_text,
                                  highlight, accent_text, dark);
    lua_pushboolean(L, 1);
    return 1;
  });

  // _theme_palette_get() -> { scr, card, text, grey, accent, btn_text,
  //                           highlight, accent_text = "#rrggbb", dark = bool }
  // The palette last pushed by _theme_apply_palette, as text_color-ready
  // strings. Errors before the first apply — main.lua applies the saved theme
  // at boot before any app runs, so a live call always has one.
  lua_register(L, "_theme_palette_get", [](lua_State *L) -> int {
    // One declaration per line: lua_register is a macro, and a bare comma
    // outside parentheses would be read as a macro-argument separator.
    uint32_t scr = 0;
    uint32_t card = 0;
    uint32_t text = 0;
    uint32_t grey = 0;
    uint32_t accent = 0;
    uint32_t btn_text = 0;
    uint32_t highlight = 0;
    uint32_t accent_text = 0;
    bool dark = false;
    if (!lv_theme_meshpunk_get_palette(&scr, &card, &text, &grey, &accent,
                                       &btn_text, &highlight, &accent_text,
                                       &dark)) {
      return luaL_error(L, "no theme palette applied yet");
    }
    lua_createtable(L, 0, 9);
    auto put = [&](const char *key, uint32_t rgb) {
      char buf[8];
      snprintf(buf, sizeof(buf), "#%06x", (unsigned)rgb);
      lua_pushstring(L, buf);
      lua_setfield(L, -2, key);
    };
    put("scr", scr);
    put("card", card);
    put("text", text);
    put("grey", grey);
    put("accent", accent);
    put("btn_text", btn_text);
    put("highlight", highlight);
    put("accent_text", accent_text);
    lua_pushboolean(L, dark);
    lua_setfield(L, -2, "dark");
    return 1;
  });

  // _theme_font_set(role, path, px) -> bool. Theme-supplied runtime TTF for
  // one role ("ui"/"text"; drive-prefixed path; px 0 = default UI size).
  // Idempotent per path+size — themes re-apply on every show_background().
  // Failure keeps the role's current resolution.
  lua_register(L, "_theme_font_set", [](lua_State *L) -> int {
    theme_font_role_t role;
    if (!parse_font_role(luaL_checkstring(L, 1), &role)) {
      lua_pushboolean(L, 0);
      return 1;
    }
    const char *path = luaL_checkstring(L, 2);
    int px = (int)luaL_optinteger(L, 3, 0);
    lua_pushboolean(L, theme_font_set(role, path, px) ? 1 : 0);
    return 1;
  });
  // _theme_font_clear() — drop both theme font roles (back to the user/
  // bundled defaults). Called by lib/theme before every theme apply.
  lua_register(L, "_theme_font_clear", [](lua_State *L) -> int {
    theme_font_clear();
    return 0;
  });
  // _font_default_set(role, path) -> bool. The user's default font for a role
  // ("" or nil path = revert to the bundled Noto Sans). Persisted; a theme's
  // own font overrides it while that theme is active.
  lua_register(L, "_font_default_set", [](lua_State *L) -> int {
    theme_font_role_t role;
    if (!parse_font_role(luaL_checkstring(L, 1), &role)) {
      lua_pushboolean(L, 0);
      return 1;
    }
    const char *path = luaL_optstring(L, 2, "");
    if (!font_default_set(role, path)) {
      lua_pushboolean(L, 0);
      return 1;
    }
    if (role == THEME_FONT_UI) font_ui_pref = String(path);
    else                       font_text_pref = String(path);
    firmware_prefs_save();
    lua_pushboolean(L, 1);
    return 1;
  });
  // _font_default_get(role) -> path string ("" = bundled default).
  lua_register(L, "_font_default_get", [](lua_State *L) -> int {
    theme_font_role_t role;
    if (!parse_font_role(luaL_checkstring(L, 1), &role)) {
      lua_pushstring(L, "");
      return 1;
    }
    lua_pushstring(L, role == THEME_FONT_UI ? font_ui_pref.c_str()
                                            : font_text_pref.c_str());
    return 1;
  });

  lua_register(L, "_rtc_set_time", [](lua_State *L) -> int {
    lua_Integer ts = luaL_checkinteger(L, 1);
    if (ts < 0) {
      lua_pushboolean(L, 0);
      return 1;
    }
    bool ok = meshpunk_set_clock(CLOCK_TIER_MANUAL, (uint32_t)ts, "manual");
    if (ok) gps_manual_time_override = true;   // informational (Settings UI)
    lua_pushboolean(L, ok ? 1 : 0);
    return 1;
  });

  lua_register(L, "_rtc_manual_override_get", [](lua_State *L) -> int {
    lua_pushboolean(L, gps_manual_time_override ? 1 : 0);
    return 1;
  });

  lua_register(L, "_rtc_manual_override_clear", [](lua_State *L) -> int {
    gps_manual_time_override = false;
    // Drop the manual tier so the next source (GPS/phone/seed) wins again.
    if (clock_cur_tier >= CLOCK_TIER_MANUAL) clock_cur_tier = CLOCK_TIER_SEED;
    SLog.println("[RTC] Manual override cleared; GPS time updates re-enabled.");
    lua_pushboolean(L, 1);
    return 1;
  });

  // ── Sound ──────────────────────────────────────────────────────────────────
  sound_register_lua(L);
  mic_register_lua(L);
  cam_register_lua(L);
  plugin_register_lua(L);

  // ── Input (keyboard/trackball/touch policy + capture + emoji keymap) ──────
  input_ui_register_lua(L);

  // ── ELF module loader ─────────────────────────────────────────────────────
  elf_host_register_lua(L);

  // ── Keyboard backlight ────────────────────────────────────────────────────
  lua_register(L, "_kbd_set_brightness", [](lua_State* L) -> int {
    int v = luaL_checkinteger(L, 1);
    if (v < 0) v = 0; if (v > 255) v = 255;
    kbd_brightness = (uint8_t)v;
    input_dev_kbd_backlight(kbd_brightness);
    firmware_prefs_save();
    lua_pushinteger(L, kbd_brightness);
    return 1;
  });
  lua_register(L, "_kbd_get_brightness", [](lua_State* L) -> int {
    lua_pushinteger(L, kbd_brightness);
    return 1;
  });
  lua_register(L, "_kbd_set_brightness_temp", [](lua_State* L) -> int {
    int v = luaL_checkinteger(L, 1);
    if (v < 0) v = 0; if (v > 255) v = 255;
    input_dev_kbd_backlight((uint8_t)v);
    lua_pushinteger(L, v);
    return 1;
  });
  lua_register(L, "_kbd_is_timed_out", [](lua_State* L) -> int {
    lua_pushboolean(L, kbd_timed_out);
    return 1;
  });

  // ── Standby heartbeat (kbd backlight glow each drain window) ───────────
  lua_register(L, "_standby_heartbeat_get", [](lua_State* L) -> int {
    lua_pushboolean(L, standby_heartbeat);
    return 1;
  });
  lua_register(L, "_standby_heartbeat_set", [](lua_State* L) -> int {
    standby_heartbeat = lua_toboolean(L, 1);
    firmware_prefs_save();
    lua_pushboolean(L, standby_heartbeat);
    return 1;
  });
  lua_register(L, "_standby_heartbeat_secs_get", [](lua_State* L) -> int {
    lua_pushinteger(L, standby_heartbeat_secs);
    return 1;
  });
  lua_register(L, "_standby_heartbeat_secs_set", [](lua_State* L) -> int {
    int v = (int)luaL_checkinteger(L, 1);
    if (v < 5) v = 5;
    if (v > 600) v = 600;
    standby_heartbeat_secs = (uint16_t)v;
    firmware_prefs_save();
    lua_pushinteger(L, standby_heartbeat_secs);
    return 1;
  });
  lua_register(L, "_auto_standby_get", [](lua_State* L) -> int {
    lua_pushboolean(L, auto_standby);
    return 1;
  });
  lua_register(L, "_auto_standby_set", [](lua_State* L) -> int {
    auto_standby = lua_toboolean(L, 1);
    firmware_prefs_save();
    lua_pushboolean(L, auto_standby);
    return 1;
  });
  lua_register(L, "_auto_standby_mins_get", [](lua_State* L) -> int {
    lua_pushinteger(L, auto_standby_mins);
    return 1;
  });
  lua_register(L, "_auto_standby_mins_set", [](lua_State* L) -> int {
    int v = (int)luaL_checkinteger(L, 1);
    if (v < 1) v = 1;
    if (v > 600) v = 600;
    auto_standby_mins = (uint16_t)v;
    firmware_prefs_save();
    lua_pushinteger(L, auto_standby_mins);
    return 1;
  });

  // ── Notification preferences ────────────────────────────────────────────
  lua_register(L, "_notify_kbd_get", [](lua_State* L) -> int {
    lua_pushboolean(L, notify_kbd_enabled);
    return 1;
  });
  lua_register(L, "_notify_kbd_set", [](lua_State* L) -> int {
    notify_kbd_enabled = lua_toboolean(L, 1);
    firmware_prefs_save();
    lua_pushboolean(L, notify_kbd_enabled);
    return 1;
  });
  lua_register(L, "_notify_sound_get", [](lua_State* L) -> int {
    lua_pushboolean(L, notify_sound_enabled);
    return 1;
  });
  lua_register(L, "_notify_sound_set", [](lua_State* L) -> int {
    notify_sound_enabled = lua_toboolean(L, 1);
    firmware_prefs_save();
    lua_pushboolean(L, notify_sound_enabled);
    return 1;
  });
  // ── BLE ───────────────────────────────────────────────────────────────────
#if BLE_COMPANION_ENABLED
  lua_register(L, "_ble_is_connected", [](lua_State* L) -> int {
    lua_pushboolean(L, ble_transport_connected());
    return 1;
  });
  // The Bluetooth stack's bonds, every owner's (Settings > Ble):
  // { capacity, running = true, list = { { addr = "AA:BB:CC:DD:EE:FF", type,
  // owner, label, connected }, ... } }, or nil and "Bluetooth is off" while
  // no protocol has the stack up (the store answers nothing then).
  lua_register(L, "_ble_bonds", [](lua_State* L) -> int {
    BleBond bonds[16];
    const int n = ble_transport_stack_running() ? ble_transport_bond_list(bonds, 16) : -1;
    if (n < 0) {
      lua_pushnil(L);
      lua_pushstring(L, "Bluetooth is off");
      return 2;
    }
    lua_createtable(L, 0, 3);
    lua_pushinteger(L, ble_transport_bond_capacity());
    lua_setfield(L, -2, "capacity");
    lua_pushboolean(L, true);
    lua_setfield(L, -2, "running");
    lua_createtable(L, n, 0);
    for (int i = 0; i < n; i++) {
      static const char kDigits[] = "0123456789ABCDEF";
      char a[18];
      for (int k = 0; k < 6; k++) {
        const uint8_t b = bonds[i].addr[5 - k];
        a[3 * k] = kDigits[b >> 4];
        a[3 * k + 1] = kDigits[b & 0x0F];
        a[3 * k + 2] = (k < 5) ? ':' : '\0';
      }
      lua_createtable(L, 0, 5);
      lua_pushstring(L, a);
      lua_setfield(L, -2, "addr");
      lua_pushinteger(L, bonds[i].addr_type);
      lua_setfield(L, -2, "type");
      lua_pushstring(L, bonds[i].owner);
      lua_setfield(L, -2, "owner");
      lua_pushstring(L, bonds[i].label);
      lua_setfield(L, -2, "label");
      lua_pushboolean(L, bonds[i].connected);
      lua_setfield(L, -2, "connected");
      lua_rawseti(L, -2, i + 1);
    }
    lua_setfield(L, -2, "list");
    return 1;
  });
  // _ble_bond_forget(addr, type): the bond's keys deleted, a connection to it
  // ended, its label gone. true, or nil and the reason.
  lua_register(L, "_ble_bond_forget", [](lua_State* L) -> int {
    const char* text = luaL_checkstring(L, 1);
    const lua_Integer type = luaL_checkinteger(L, 2);
    uint8_t addr[6];
    const char* why = nullptr;
    if (!ble_transport_addr_parse(text, addr) || type < 0 || type > 3) why = "not a Bluetooth address";
    else if (!ble_transport_stack_running()) why = "Bluetooth is off";
    else if (!ble_transport_bond_delete(addr, (uint8_t)type)) why = "the bond was not removed";
    if (why) {
      lua_pushnil(L);
      lua_pushstring(L, why);
      return 2;
    }
    lua_pushboolean(L, true);
    return 1;
  });
  lua_register(L, "_ble_get_bond_clear", [](lua_State* L) -> int {
    lua_pushboolean(L, ble_bond_clear_pref);
    return 1;
  });
  lua_register(L, "_ble_set_bond_clear", [](lua_State* L) -> int {
    ble_bond_clear_pref = lua_toboolean(L, 1);
    firmware_prefs_save();
    lua_pushboolean(L, ble_bond_clear_pref);
    return 1;
  });
  lua_register(L, "_ble_get_sync_limit", [](lua_State* L) -> int {
    lua_pushinteger(L, ble_sync_max_per_channel);
    return 1;
  });
  lua_register(L, "_ble_set_sync_limit", [](lua_State* L) -> int {
    int v = (int)luaL_checkinteger(L, 1);
    if (v < 0) v = 0;
    if (v > 5000) v = 5000;
    ble_sync_max_per_channel = (uint16_t)v;
    // Forward to the active protocol via the config seam (boot-time push).
    const LoraProtoOps* ops = lora_slot_ops();
    if (ops->set_config) {
      char b[8];
      snprintf(b, sizeof(b), "%u", (unsigned)ble_sync_max_per_channel);
      MESH_LOCK(); ops->set_config("ble_sync_max", b); MESH_UNLOCK();
    }
    firmware_prefs_save();
    lua_pushinteger(L, ble_sync_max_per_channel);
    return 1;
  });
#endif

  // ── Display backlight ─────────────────────────────────────────────────────
  lua_register(L, "_disp_set_brightness", [](lua_State* L) -> int {
    int v = luaL_checkinteger(L, 1);
    if (v < 0) v = 0; if (v > 16) v = 16;
    display_brightness = (uint8_t)v;
    display_dev_brightness(display_brightness);
    firmware_prefs_save();
    lua_pushinteger(L, display_brightness);
    return 1;
  });
  lua_register(L, "_disp_get_brightness", [](lua_State* L) -> int {
    lua_pushinteger(L, display_brightness);
    return 1;
  });

  // Display orientation (Settings/Device). No argument reads the persisted
  // setting; an integer 0-3 persists it. The panel is NOT rotated live —
  // LVGL was created with the boot geometry — so a change takes effect on
  // restart (the page says so). Returns the stored value.
  // Usage: local o = _disp_orientation()     -- read
  //        local o = _disp_orientation(1)    -- write
  lua_register(L, "_disp_orientation", [](lua_State* L) -> int {
    if (lua_gettop(L) >= 1 && !lua_isnil(L, 1)) {
      int v = luaL_checkinteger(L, 1);
      if (v < 0) v = 0; if (v > 3) v = 3;
      display_orientation = (uint8_t)v;
      firmware_prefs_save();
      SLog.printf("[DISP] orientation set to %d (restart to apply)\n",
                  display_orientation);
    }
    lua_pushinteger(L, display_orientation);
    return 1;
  });

  // ── Inactivity timeouts ──────────────────────────────────────────────────
  lua_register(L, "_screen_timeout_set", [](lua_State* L) -> int {
    int v = luaL_checkinteger(L, 1);
    if (v < 0) v = 0; if (v > 65535) v = 65535;
    screen_timeout_secs = (uint16_t)v;
    last_activity_ms = millis();
    if (screen_timed_out) { display_dev_brightness(display_brightness); screen_timed_out = false; lv_anim_hold(false); }
    firmware_prefs_save();
    lua_pushinteger(L, screen_timeout_secs);
    return 1;
  });
  lua_register(L, "_screen_timeout_get", [](lua_State* L) -> int {
    lua_pushinteger(L, screen_timeout_secs);
    return 1;
  });
  lua_register(L, "_screen_hold", l_screen_hold);
  lua_register(L, "_kbd_timeout_set", [](lua_State* L) -> int {
    int v = luaL_checkinteger(L, 1);
    if (v < 0) v = 0; if (v > 65535) v = 65535;
    kbd_timeout_secs = (uint16_t)v;
    last_activity_ms = millis();
    if (kbd_timed_out) { input_dev_kbd_backlight(kbd_brightness); kbd_timed_out = false; }
    firmware_prefs_save();
    lua_pushinteger(L, kbd_timeout_secs);
    return 1;
  });
  lua_register(L, "_kbd_timeout_get", [](lua_State* L) -> int {
    lua_pushinteger(L, kbd_timeout_secs);
    return 1;
  });

  // Top bar transparency: true = the themed wallpaper shows through the status
  // bar, false = a solid (themed card) background. Persisted. Applied live to the
  // running bar by lib/topbar.apply_transparency().
  lua_register(L, "_topbar_transparant_set", [](lua_State* L) -> int {
    topbar_transparant = lua_toboolean(L, 1);
    firmware_prefs_save();
    return 0;
  });
  lua_register(L, "_topbar_transparant_get", [](lua_State* L) -> int {
    lua_pushboolean(L, topbar_transparant ? 1 : 0);
    return 1;
  });

  // Selection/focus highlight fill style (global, applies to every theme):
  // false = translucent "highlighted fill", true = opaque solid. Applies live.
  lua_register(L, "_theme_focus_solid_set", [](lua_State* L) -> int {
    theme_focus_solid = lua_toboolean(L, 1);
    lv_theme_meshpunk_set_focus_solid(theme_focus_solid);
    firmware_prefs_save();
    return 0;
  });
  lua_register(L, "_theme_focus_solid_get", [](lua_State* L) -> int {
    lua_pushboolean(L, theme_focus_solid ? 1 : 0);
    return 1;
  });

  // Selection/focus tint direction (global): false = brighten, true = darken.
  lua_register(L, "_theme_focus_darken_set", [](lua_State* L) -> int {
    theme_focus_darken = lua_toboolean(L, 1);
    lv_theme_meshpunk_set_focus_darken(theme_focus_darken);
    firmware_prefs_save();
    return 0;
  });
  lua_register(L, "_theme_focus_darken_get", [](lua_State* L) -> int {
    lua_pushboolean(L, theme_focus_darken ? 1 : 0);
    return 1;
  });

  // QR code: create an lv_qrcode child inside a Lua object, encoding `text`.
  // Usage: local ok = _qr_create(parent_obj, "meshcore://...", size_px)
  // The QR is centered in the parent; deleting the parent removes it.
  lua_register(L, "_qr_create", [](lua_State *L) -> int {
    luavgl_obj_t *lobj = (luavgl_obj_t *)lua_touserdata(L, 1);
    if (!lobj || !lobj->obj) { lua_pushboolean(L, 0); return 1; }
    const char *text = luaL_checkstring(L, 2);
    int size = luaL_optinteger(L, 3, 180);
    lv_obj_t *qr = lv_qrcode_create(lobj->obj);
    if (!qr) { lua_pushboolean(L, 0); return 1; }
    lv_qrcode_set_size(qr, size);
    lv_qrcode_set_dark_color(qr, lv_color_black());
    lv_qrcode_set_light_color(qr, lv_color_white());
    lv_result_t r = lv_qrcode_update(qr, text, strlen(text));
    if (r != LV_RESULT_OK) {
      lv_obj_delete(qr);
      lua_pushboolean(L, 0);
      return 1;
    }
    lv_obj_center(qr);
    lua_pushboolean(L, 1);
    return 1;
  });

  // Register gridnav bridge
  // Usage: _gridnav_add(obj, flags)
  //   flags: 0=none, 1=rollover, 2=scroll_first
  lua_register(L, "_gridnav_add", [](lua_State *L) -> int {
    luavgl_obj_t *lobj = (luavgl_obj_t *)lua_touserdata(L, 1);
    if (!lobj || !lobj->obj) {
      lua_pushboolean(L, 0);
      return 1;
    }
    int flags = luaL_optinteger(L, 2, 0);
    lv_gridnav_add(lobj->obj, (lv_gridnav_ctrl_t)flags);
    lua_pushboolean(L, 1);
    return 1;
  });
  lua_register(L, "_gridnav_remove", [](lua_State *L) -> int {
    luavgl_obj_t *lobj = (luavgl_obj_t *)lua_touserdata(L, 1);
    if (!lobj || !lobj->obj) return 0;
    lv_gridnav_remove(lobj->obj);
    return 0;
  });

  // _gridnav_edge_lock(on): when on, gridnav won't walk focus OUT of the current
  // container at an edge (skips lv_group_focus_prev/next). The messenger sets it
  // during chat message-select so the trackball stays on the bubbles at the top/
  // bottom instead of jumping to the Home/Send buttons. See lv_gridnav.c MESHPUNK.
  lua_register(L, "_gridnav_edge_lock", [](lua_State *L) -> int {
    extern bool meshpunk_gridnav_edge_lock;
    meshpunk_gridnav_edge_lock = lua_toboolean(L, 1);
    return 0;
  });

  // _touch_pressed() -> bool: is any pointer (touchscreen) indev currently held
  // down? The messenger uses it to defer chat paging until the finger lifts — a
  // window mutation mid-touch turns the held press into a spurious bubble click.
  lua_register(L, "_touch_pressed", [](lua_State *L) -> int {
    bool pressed = false;
    for (lv_indev_t *i = lv_indev_get_next(NULL); i; i = lv_indev_get_next(i)) {
      if (lv_indev_get_type(i) == LV_INDEV_TYPE_POINTER &&
          lv_indev_get_state(i) == LV_INDEV_STATE_PRESSED) { pressed = true; break; }
    }
    lua_pushboolean(L, pressed);
    return 1;
  });

  // Gridnav flag constants for Lua
  lua_pushinteger(L, LV_GRIDNAV_CTRL_NONE);
  lua_setglobal(L, "GRIDNAV_NONE");
  lua_pushinteger(L, LV_GRIDNAV_CTRL_ROLLOVER);
  lua_setglobal(L, "GRIDNAV_ROLLOVER");
  lua_pushinteger(L, LV_GRIDNAV_CTRL_SCROLL_FIRST);
  lua_setglobal(L, "GRIDNAV_SCROLL_FIRST");

  // Firmware identity for the app store's min_fw gating (see version.h).
  // Absent on older firmware — Lua reads nil and treats it as API level 0.
  lua_pushinteger(L, MESHPUNK_FW_API);
  lua_setglobal(L, "_FW_API");
  lua_pushstring(L, MESHPUNK_FW_VERSION);
  lua_setglobal(L, "_FW_VERSION");

  // _FIRST_START: true in the Lua state the boot brings up, false in each one
  // brought up after a game (an ELF run tears Lua down: luaTearDown, then
  // luaBringUp), for what runs once per boot (an app's start at boot).
  static uint32_t s_lua_starts = 0;
  s_lua_starts++;
  lua_pushboolean(L, s_lua_starts == 1);
  lua_setglobal(L, "_FIRST_START");

  // Navigation controller: a stack of navigable scopes (gridnav + touch/trackball
  // switching). _nav_setup replaces the TOP scope (back-compat with the old
  // single-container model: existing apps stay at stack depth 1); _nav_push /
  // _nav_pop add real nesting for popups and row-select lists. Both take the
  // scope's declared back as their last, optional argument (dispatch_back).
  // Args: cont, [flags], [preserve_scroll], [back].
  lua_register(L, "_nav_setup", [](lua_State *L) -> int {
    luavgl_obj_t *lobj = (luavgl_obj_t *)lua_touserdata(L, 1);
    if (!lobj || !lobj->obj) return 0;
    int flags = luaL_optinteger(L, 2, LV_GRIDNAV_CTRL_ROLLOVER);
    bool preserve_scroll = lua_toboolean(L, 3);
    int back_ref = nav_back_ref_arg(L, 4);

    nav_check_valid();
    NavScope *top = nav_top();

    // Proven-safe timing, preserved exactly: DEFER removing a DIFFERENT outgoing
    // container's gridnav (it may be mid-event-dispatch), but remove immediately
    // when re-setting up the SAME container. flush_pending first so a second
    // deferred removal can't clobber the first (two pending removals = orphaned
    // gridnav = the watchdog hang).
    if (top && top->cont != lobj->obj) {
      flush_pending_gridnav();
      if (top->armed) pending_gridnav_remove = top->cont;
    } else if (top && top->cont == lobj->obj && top->armed) {
      lv_gridnav_remove(top->cont);
    }

    if (!top) { nav_depth = 1; top = &nav_stack[0]; }
    nav_back_release(top);
    top->cont = lobj->obj;
    top->flags = (lv_gridnav_ctrl_t)flags;
    top->armed = false;
    top->opening = false;
    top->focused = NULL;
    top->back_ref = back_ref;
    nav_install(top, preserve_scroll);

    // No nav_delete_cb registration — gridnav's own LV_EVENT_DELETE handler
    // cleans up its resources. Adding a second DELETE handler caused a crash:
    // when nav_delete_cb fired first (preprocess) and called lv_gridnav_remove(),
    // it modified the event array while lv_event_send was iterating it with
    // cached pointers, causing a stale-pointer read (0xbaad5678).
    // nav_check_valid() in keyboard/touch callbacks detects freed containers.
    return 0;
  });

  // Open a nested scope over the current one (a popup, or a row-select list over
  // its controls). Suspends the parent (drops it from the focus group, defers
  // removing its gridnav) and makes `cont` the active scope. Args: cont, [flags],
  // [focus child], [preserve_scroll], [back]. Pop with _nav_pop to resume the
  // parent.
  lua_register(L, "_nav_push", [](lua_State *L) -> int {
    luavgl_obj_t *lobj = (luavgl_obj_t *)lua_touserdata(L, 1);
    if (!lobj || !lobj->obj) return 0;
    int flags = luaL_optinteger(L, 2, LV_GRIDNAV_CTRL_ROLLOVER);
    luavgl_obj_t *fobj = (luavgl_obj_t *)lua_touserdata(L, 3);  // optional focus
    bool preserve_scroll = lua_toboolean(L, 4);
    int back_ref = nav_back_ref_arg(L, 5);

    nav_check_valid();
    NavScope *top = nav_top();
    lv_obj_t *covered = NULL;
    if (top && top->cont && lv_obj_is_valid(top->cont)) {
      flush_pending_gridnav();
      if (top->armed) pending_gridnav_remove = top->cont;
      top->armed = false;
      covered = top->cont;
      top->focused = nav_focused_child(covered);
    }
    if (nav_depth >= NAV_STACK_MAX) {                         // overflow guard
      nav_depth = NAV_STACK_MAX - 1;
      nav_back_release(&nav_stack[nav_depth]);
    }
    NavScope *s = &nav_stack[nav_depth++];
    s->cont = lobj->obj;
    s->flags = (lv_gridnav_ctrl_t)flags;
    s->armed = false;
    s->focused = NULL;
    s->back_ref = back_ref;
    s->opening = nav_fit_box(s->cont);
    nav_install(s, preserve_scroll);
    // After nav_install, see there; its focus events run the apps' handlers.
    if (covered && covered != s->cont && lv_obj_is_valid(covered)) lv_group_remove_obj(covered);
    if (fobj && fobj->obj && lv_obj_is_valid(fobj->obj))
      lv_gridnav_set_focused(s->cont, fobj->obj, LV_ANIM_OFF);
    return 0;
  });

  // Close the top scope and resume the one beneath it. The closing container is
  // usually deleted by the caller right after (its gridnav is deferred-removed
  // here and finalized by its own DELETE handler); the parent is re-armed.
  lua_register(L, "_nav_pop", [](lua_State *L) -> int {
    (void)L;
    nav_keypad_release_reset();
    nav_check_valid();
    NavScope *top = nav_top();
    lv_obj_t *closing = NULL;
    if (top) {
      if (top->cont && lv_obj_is_valid(top->cont)) closing = top->cont;
      if (top->armed && closing) {
        flush_pending_gridnav();
        pending_gridnav_remove = closing;
      }
      top->cont = NULL;
      top->armed = false;
      nav_back_release(top);
      nav_depth--;
    }
    NavScope *below = nav_top();
    if (below && below->cont && lv_obj_is_valid(below->cont)) {
      // A list left from row-select is a child of the scope beneath, which goes
      // on at its other controls.
      if (below->focused == closing) below->focused = NULL;
      nav_install(below, true);  // resume: the scroll position and the focused child stay
    }
    // After nav_install, see there; its focus events run the apps' handlers.
    if (closing && lv_obj_is_valid(closing)) lv_group_remove_obj(closing);
    return 0;
  });

  lua_register(L, "_nav_set_focused", [](lua_State *L) -> int {
    luavgl_obj_t *lobj = (luavgl_obj_t *)lua_touserdata(L, 1);
    NavScope *top = nav_top();
    if (!lobj || !lobj->obj || !top || !top->cont || !top->armed) return 0;
    lv_gridnav_set_focused(top->cont, lobj->obj, LV_ANIM_OFF);
    return 0;
  });

  lua_register(L, "_nav_is_active", [](lua_State *L) -> int {
    NavScope *top = nav_top();
    lua_pushboolean(L, top && top->armed);
    return 1;
  });

  // _nav_clear (back-compat) and _nav_reset both tear down the whole stack.
  lua_register(L, "_nav_clear", lua_nav_reset);
  lua_register(L, "_nav_reset", lua_nav_reset);

  // Reset all input devices: clear their act/scroll/last object references and
  // bail the in-flight gesture (reset_query). A synchronous lv_obj_delete does
  // this per deleted object (obj_indev_reset); when a view is torn down
  // ASYNCHRONOUSLY (apps.delete_view hides then drains it over ticks) nothing
  // resets the indev, so a lingering touch/scroll on the doomed subtree later
  // dereferences a freed ->parent (LoadProhibited @ 0x4). Call before tearing
  // down the view the user just interacted with.
  lua_register(L, "_indev_reset", [](lua_State *L) -> int {
    (void)L;
    lv_indev_reset(NULL, NULL);
    return 0;
  });

  // ── On-screen keyboard (lib/osk.lua; keyboardless boards) ────────────────
  // The OSK types into its own PREVIEW textarea; these bindings bridge it to
  // the app textarea input_ui captured at focus time. Every use re-validates
  // both pointers — the app underneath can rebuild its views while the OSK
  // is up (same discipline as _emoji_popup_insert).
  // _osk_initial_text() -> the target's text, and whether it is masked
  // (password mode).
  lua_register(L, "_osk_initial_text", [](lua_State *L) -> int {
    lv_obj_t *ta = input_ui_osk_target();
    if (ta && lv_obj_is_valid(ta) && lv_obj_check_type(ta, &lv_textarea_class)) {
      lua_pushstring(L, lv_textarea_get_text(ta));
      lua_pushboolean(L, lv_textarea_get_password_mode(ta));
    } else {
      lua_pushstring(L, "");
      lua_pushboolean(L, 0);
    }
    return 2;
  });
  lua_register(L, "_osk_commit", [](lua_State *L) -> int {
    const char *s = luaL_checkstring(L, 1);
    lv_obj_t *ta = input_ui_osk_target();
    bool ok = ta && lv_obj_is_valid(ta) &&
              lv_obj_check_type(ta, &lv_textarea_class);
    if (ok) {
      lv_textarea_set_text(ta, s);
    }
    lua_pushboolean(L, ok ? 1 : 0);
    return 1;
  });
  lua_register(L, "_osk_set_active", [](lua_State *L) -> int {
    input_ui_osk_set_active(lua_toboolean(L, 1));
    return 0;
  });
  lua_register(L, "_osk_release", [](lua_State *L) -> int {
    input_ui_osk_set_active(false);
    input_ui_osk_release();
    return 0;
  });

  lua_register(L, "_obj_move_foreground", [](lua_State *L) -> int {
    luavgl_obj_t *lobj = (luavgl_obj_t *)lua_touserdata(L, 1);
    if (!lobj || !lobj->obj) return 0;
    lv_obj_t *parent = lv_obj_get_parent(lobj->obj);
    if (parent) {
      int32_t cnt = (int32_t)lv_obj_get_child_count(parent);
      lv_obj_move_to_index(lobj->obj, cnt - 1);
    }
    return 0;
  });

  lua_register(L, "_obj_move_background", [](lua_State *L) -> int {
    luavgl_obj_t *lobj = (luavgl_obj_t *)lua_touserdata(L, 1);
    if (!lobj || !lobj->obj) return 0;
    lv_obj_move_to_index(lobj->obj, 0);
    return 0;
  });

  // _snapshot_take(obj [, format]) -> lightuserdata draw_buf (or nil on failure).
  // Renders the object + children into an image via the normal draw pipeline
  // (lv_snapshot_take). format: "argb8888" (the default: 4 bytes a pixel, with
  // alpha) or "rgb565" (2 bytes a pixel, no alpha: what the object does not
  // cover comes out black); any other name is an error. The Messenger bakes
  // each chat bubble once and shows the result as an Image{ src = <this
  // pointer> } so scrolling blits a finished bitmap instead of re-drawing the
  // bubble's rects+TTF text per frame.
  // The caller OWNS the returned buffer — free it with _snapshot_free on prune.
  lua_register(L, "_snapshot_take", [](lua_State *L) -> int {
    luavgl_obj_t *lobj = (luavgl_obj_t *)lua_touserdata(L, 1);
    lv_color_format_t cf = LV_COLOR_FORMAT_ARGB8888;
    if (!lua_isnoneornil(L, 2)) {
      const char *name = luaL_checkstring(L, 2);
      if (strcmp(name, "rgb565") == 0) {
        cf = LV_COLOR_FORMAT_RGB565;
      } else if (strcmp(name, "argb8888") != 0) {
        return luaL_error(L, "_snapshot_take: unknown format '%s'", name);
      }
    }
    if (!lobj || !lobj->obj) { lua_pushnil(L); return 1; }
    lv_draw_buf_t *buf = lv_snapshot_take(lobj->obj, cf);
    if (!buf) { lua_pushnil(L); return 1; }
    lua_pushlightuserdata(L, buf);
    return 1;
  });

  // _snapshot_free(ptr) -> nil. Destroy a draw_buf returned by _snapshot_take.
  // Safe on nil / a non-userdata arg (lua_touserdata yields NULL).
  lua_register(L, "_snapshot_free", [](lua_State *L) -> int {
    lv_draw_buf_t *buf = (lv_draw_buf_t *)lua_touserdata(L, 1);
    if (buf) lv_draw_buf_destroy(buf);
    return 0;
  });

  // _snapshot_attach_free(obj, buf): free `buf` when `obj` is deleted, via a
  // C-LEVEL LV_EVENT_DELETE handler. A Lua obj:onevent(DELETE,..) does NOT work
  // for this: luavgl's own obj_delete_cb runs first on delete and unrefs every
  // Lua event handler (obj.c), so the Lua one never fires. A C event_cb is not
  // touched by that cleanup — same pattern luavgl's canvas.c uses to free its
  // own draw_buf. Fires on EVERY deletion path (prune, clear_all, view teardown),
  // so it's the single owner of the buffer's lifetime — no leak, no double-free.
  lua_register(L, "_snapshot_attach_free", [](lua_State *L) -> int {
    luavgl_obj_t *lobj = (luavgl_obj_t *)lua_touserdata(L, 1);
    lv_draw_buf_t *buf = (lv_draw_buf_t *)lua_touserdata(L, 2);
    if (lobj && lobj->obj && buf) {
      lv_obj_add_event_cb(lobj->obj, [](lv_event_t *e) {
        lv_draw_buf_t *b = (lv_draw_buf_t *)lv_event_get_user_data(e);
        if (b) lv_draw_buf_destroy(b);
      }, LV_EVENT_DELETE, buf);
    }
    return 0;
  });

  // _bg_load_scaled(src, max_w, max_h) -> draw_buf, fit_w, fit_h (or nil).
  // Wallpaper loader: reads a PNG through the LVGL fs layer (the same S:/L:
  // drive letters Image sources use), decodes once via png_decode_565, then
  // CONTAIN-fits it — bilinear resize to the largest size that fits inside
  // max_w×max_h with the aspect ratio kept, never cropping. The buffer is
  // the FITTED size (the returned fit_w/fit_h); the caller centers the
  // widget and the layer behind shows through the letterbox. Nothing enters
  // the LVGL image cache and both transient buffers are freed before
  // returning — the caller owns ONLY the returned draw_buf (free via
  // _snapshot_free or _snapshot_attach_free). Equal source and target copy
  // through unscaled. LVGL-thread only (the decode may drop the image cache
  // under fragmentation).
  lua_register(L, "_bg_load_scaled", [](lua_State *L) -> int {
    const char *src = luaL_checkstring(L, 1);
    int dw = (int)luaL_checkinteger(L, 2);
    int dh = (int)luaL_checkinteger(L, 3);
    if (dw <= 0 || dh <= 0) { lua_pushnil(L); return 1; }

    lv_fs_file_t f;
    if (lv_fs_open(&f, src, LV_FS_MODE_RD) != LV_FS_RES_OK) {
      SLog.printf("[bg] open failed: %s\n", src);
      lua_pushnil(L); return 1;
    }
    uint32_t fsize = 0;
    lv_fs_seek(&f, 0, LV_FS_SEEK_END);
    lv_fs_tell(&f, &fsize);
    lv_fs_seek(&f, 0, LV_FS_SEEK_SET);
    uint8_t *png = (fsize > 0 && fsize < 4u * 1024 * 1024)
        ? (uint8_t *)heap_caps_malloc(fsize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
        : nullptr;
    uint32_t rd = 0;
    if (png) lv_fs_read(&f, png, fsize, &rd);
    lv_fs_close(&f);
    if (!png || rd != fsize) {
      if (png) heap_caps_free(png);
      SLog.printf("[bg] read failed: %s (%u/%u)\n", src, (unsigned)rd,
                  (unsigned)fsize);
      lua_pushnil(L); return 1;
    }

    PngInfo info;
    if (!png_read_ihdr(png, fsize, &info)) {
      heap_caps_free(png);
      SLog.printf("[bg] not a PNG: %s\n", src);
      lua_pushnil(L); return 1;
    }
    uint32_t raw_bytes = (uint32_t)info.w * info.h * 2;
    uint16_t *raw = (uint16_t *)heap_caps_malloc(
        raw_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!raw) {
      heap_caps_free(png);
      SLog.printf("[bg] no memory for %ux%u decode\n", info.w, info.h);
      lua_pushnil(L); return 1;
    }
    // Two statements on purpose: lua_register is a MACRO, and a comma at
    // brace level inside the lambda splits its argument list.
    unsigned sw = 0;
    unsigned sh = 0;
    const char *stage = png_decode_565(png, fsize, raw, raw_bytes, true,
                                       &sw, &sh);
    heap_caps_free(png);
    if (stage) {
      heap_caps_free(raw);
      SLog.printf("[bg] decode failed (%s): %s\n", stage, src);
      lua_pushnil(L); return 1;
    }

    // Contain fit: one scale factor (the smaller axis ratio), no crop. A
    // source smaller than the screen upscales to fit — one wallpaper file
    // serves every panel size.
    float fit = fminf((float)dw / (float)sw, (float)dh / (float)sh);
    int fw = (int)((float)sw * fit + 0.5f);
    int fh = (int)((float)sh * fit + 0.5f);
    if (fw < 1) fw = 1;
    if (fh < 1) fh = 1;
    if (fw > dw) fw = dw;
    if (fh > dh) fh = dh;

    lv_draw_buf_t *dbuf =
        lv_draw_buf_create(fw, fh, LV_COLOR_FORMAT_RGB565, LV_STRIDE_AUTO);
    if (!dbuf) {
      heap_caps_free(raw);
      SLog.printf("[bg] no memory for %dx%d wallpaper\n", fw, fh);
      lua_pushnil(L); return 1;
    }
    rgb565_resize(raw, (int)sw, (int)sh, (uint8_t *)dbuf->data,
                  dbuf->header.stride, fw, fh);
    heap_caps_free(raw);
    lua_pushlightuserdata(L, dbuf);
    lua_pushinteger(L, fw);
    lua_pushinteger(L, fh);
    return 3;
  });

  // _screenshot([obj]) -> true. Queues a capture of whatever is on the panel;
  // loop()'s dispatcher performs it (see s_shot_req). `obj` is hidden for the
  // duration, which is how the button that triggered the shot stays out of it.
  // The result is not available here — poll for it with _screenshot_poll.
  lua_register(L, "_screenshot", [](lua_State *L) -> int {
    luavgl_obj_t *lobj = (luavgl_obj_t *)lua_touserdata(L, 1);
    lv_obj_t *obj = (lobj && lobj->obj) ? lobj->obj : nullptr;
    if (obj && obj != s_shot_hide) {
      s_shot_hide = obj;
      // Same C-level DELETE handler reasoning as _snapshot_attach_free above:
      // a Lua obj:onevent(DELETE,..) is unref'd before it could fire, and this
      // pointer must not outlive the object.
      lv_obj_add_event_cb(obj, [](lv_event_t *e) {
        if ((lv_obj_t *)lv_event_get_target(e) == s_shot_hide) s_shot_hide = nullptr;
      }, LV_EVENT_DELETE, nullptr);
    }
    s_shot_req = true;
    lua_pushboolean(L, 1);
    return 1;
  });

  // _screenshot_poll() -> nil while a capture is still pending, then either the
  // written path or false + reason (once — the result is consumed by the read).
  lua_register(L, "_screenshot_poll", [](lua_State *L) -> int {
    if (!s_shot_done) { lua_pushnil(L); return 1; }
    s_shot_done = false;
    if (s_shot_ok) {
      lua_pushstring(L, s_shot_result);
      return 1;
    }
    lua_pushboolean(L, 0);
    lua_pushstring(L, s_shot_result);
    return 2;
  });

  lua_register(L, "_list_dir_sd", lua_list_dir_sd);
  lua_register(L, "_file_exists_sd", lua_file_exists_sd);
  lua_register(L, "_mkdir_sd", lua_mkdir_sd);
  lua_register(L, "_png_to_bin", lua_png_to_bin);
  lua_register(L, "_tile_fetch_start", lua_tile_fetch_start);
  lua_register(L, "_tile_fetch_poll", lua_tile_fetch_poll);
  lua_register(L, "_tile_fetch_close", lua_tile_fetch_close);
  lua_register(L, "_lvgl_image_cache_drop", lua_lvgl_image_cache_drop);
  lua_register(L, "_tile_pool_alloc", lua_tile_pool_alloc);
  lua_register(L, "_tile_pool_free", lua_tile_pool_free);
  lua_register(L, "_tile_show", lua_tile_show);
  lua_register(L, "_tile_point", lua_tile_point);
  lua_register(L, "_dofile_sd", lua_dofile_sd);
  lua_register(L, "_list_all", lua_list_all);
  lua_register(L, "_list_all_sd", lua_list_all_sd);

  // Every firmware binding is registered above. The running protocols whose
  // Lua surface is not open yet (the BLE slot's) open it now: a name they
  // bind through lua_bind is refused when it is a global already.
  proto_slot_lua_open_all(L);

  // Add Lua loader for require function
  lua_getglobal(L, "package");
  lua_getfield(L, -1, "searchers");

  // Get the length of the searchers table
  int len = lua_rawlen(L, -1);

  // Custom loader for the filesystem. Streams the file to lua_load() in blocks
  // (see lua_file_chunk_reader) instead of slurping it into one big RAM String,
  // so large modules load reliably regardless of heap fragmentation.
  lua_pushcfunction(L, [](lua_State *L) -> int {
    const char *modname = luaL_checkstring(L, 1);
    String filename = String(LUA_PATH) + modname + ".lua";

    LuaFileChunkReader rdr;
    rdr.file = LittleFS.open(filename, "r");
    if (!rdr.file) {
      lua_pushfstring(L, "\n\tno file '%s' in LittleFS", filename.c_str());
      return 1; // not found -> let require try the next searcher / report it
    }

    int status = lua_load(L, lua_file_chunk_reader, &rdr, filename.c_str(), NULL);
    rdr.file.close();

    if (status != LUA_OK) {
      lua_error(L); // propagate the real syntax error (with file:line)
    }

    return 1; // Return the loaded chunk
  });

  // Add our loader to the searchers table
  lua_rawseti(L, -2, len + 1);
  lua_pop(L, 2); // Pop package.searchers and package

  // Setup print function to redirect to Serial
  luaL_dostring(L, R"(
    local old_print = print
    print = function(...)
      local args = {...}
      local text = ""
      for i, v in ipairs(args) do
        text = text .. tostring(v) .. (i < #args and "\t" or "")
      end
      old_print(text)
    end
  )");

  luaL_newmetatable(L, "esp32_file");

  lua_newtable(L);

  // file:read([mode]) — read(n) for n bytes (binary-safe), read("*a")/read() for all.
  // Both paths read straight into Lua-managed memory (luaL_buffinitsize): one
  // copy total, no malloc bounce buffer, no Arduino String (readString() grew
  // byte-wise — O(n^2) reallocs — and silently TRUNCATED big files; a too-big
  // read now raises a catchable Lua memory error instead). Every Lua call that
  // can longjmp runs while no lock or C allocation is held.
  lua_pushcfunction(L, [](lua_State *L) -> int {
    LuaFileHandle *ud = (LuaFileHandle *)luaL_checkudata(L, 1, "esp32_file");

    // f:read(n) — read n bytes
    if (lua_isnumber(L, 2)) {
      int n = (int)lua_tointeger(L, 2);
      if (n <= 0) { lua_pushstring(L, ""); return 1; }
      luaL_Buffer b;
      char *p = luaL_buffinitsize(L, &b, (size_t)n);
      if (ud->is_sd) sd_spi_take();
      int got = ud->file->read((uint8_t *)p, n);
      if (ud->is_sd) sd_spi_release();
      if (got <= 0) { lua_pushnil(L); return 1; }  // buffer box is GC'd harmlessly
      luaL_pushresultsize(&b, (size_t)got);
      return 1;
    }

    // f:read("*a") or f:read() — read from the current position to EOF
    if (ud->is_sd) sd_spi_take();
    size_t fsize = ud->file->size();
    size_t fpos  = ud->file->position();
    if (ud->is_sd) sd_spi_release();
    size_t remaining = (fsize > fpos) ? fsize - fpos : 0;

    luaL_Buffer b;
    char *p = luaL_buffinitsize(L, &b, remaining);
    size_t off = 0;
    while (off < remaining) {
      // Chunked SPI take/release (like _fs_copy) so a multi-MB SD read never
      // stalls the mesh task for the whole file.
      size_t chunk = remaining - off;
      if (chunk > 32768) chunk = 32768;
      if (ud->is_sd) sd_spi_take();
      int got = ud->file->read((uint8_t *)p + off, chunk);
      if (ud->is_sd) sd_spi_release();
      if (got <= 0) break;  // EOF / IO error: return what we have
      off += (size_t)got;
    }
    luaL_pushresultsize(&b, off);
    return 1;
  });
  lua_setfield(L, -2, "read");

  // file:write(str)
  lua_pushcfunction(L, [](lua_State *L) -> int {
    LuaFileHandle *ud = (LuaFileHandle *)luaL_checkudata(L, 1, "esp32_file");
    size_t len;
    const char *str = luaL_checklstring(L, 2, &len);
    if (!ud->file) { lua_pushnil(L); lua_pushstring(L, "file closed"); return 2; }
    if (ud->is_sd) sd_spi_take();
    // write(buf, len), not print(str): binary-safe past embedded NULs
    size_t written = ud->file->write((const uint8_t *)str, len);
    if (ud->is_sd) sd_spi_release();
    lua_pushinteger(L, written);
    return 1;
  });
  lua_setfield(L, -2, "write");

  // file:seek([whence[, offset]]) — Lua io semantics. whence "set"|"cur"|"end"
  // (default "cur"), offset default 0. Returns the new absolute position, or
  // nil+message on error. Needed for tail reads (e.g. ID3v1 in the last 128B).
  // The target is clamped to the file's end. For a handle open for writing
  // that end is the stream's own (seek to the end, read the position):
  // Arduino's VFS File::size() is the size stat() reports by path, which for
  // a file being written is its size at the last flush, 0 before the first.
  // A read handle's size() is current, so reads keep the one cheap call.
  lua_pushcfunction(L, [](lua_State *L) -> int {
    LuaFileHandle *ud = (LuaFileHandle *)luaL_checkudata(L, 1, "esp32_file");
    if (!ud->file) { lua_pushnil(L); lua_pushstring(L, "file closed"); return 2; }
    const char *whence = luaL_optstring(L, 2, "cur");
    long offset = (long)luaL_optinteger(L, 3, 0);
    if (ud->is_sd) sd_spi_take();
    size_t cur = ud->file->position();
    bool ok = true;
    size_t sz;
    if (ud->is_write) {
      ok = ud->file->seek(0, fs::SeekEnd);
      sz = ud->file->position();
    } else {
      sz = ud->file->size();
    }
    long base;
    if      (strcmp(whence, "set") == 0) base = 0;
    else if (strcmp(whence, "end") == 0) base = (long)sz;
    else                                 base = (long)cur;   // "cur" / default
    long target = base + offset;
    if (target < 0) target = 0;
    if (target > (long)sz) target = (long)sz;
    if (ok) ok = ud->file->seek((uint32_t)target);
    size_t newpos = ud->file->position();
    if (ud->is_sd) sd_spi_release();
    if (!ok) { lua_pushnil(L); lua_pushstring(L, "seek failed"); return 2; }
    lua_pushinteger(L, (lua_Integer)newpos);
    return 1;
  });
  lua_setfield(L, -2, "seek");

  // file:flush()
  lua_pushcfunction(L, [](lua_State *L) -> int {
    LuaFileHandle *ud = (LuaFileHandle *)luaL_checkudata(L, 1, "esp32_file");
    if (!ud->file) return 0;
    if (ud->is_sd) sd_spi_take();
    ud->file->flush();
    if (ud->is_sd) sd_spi_release();
    return 0;
  });
  lua_setfield(L, -2, "flush");

  // file:close()
  lua_pushcfunction(L, [](lua_State *L) -> int {
    LuaFileHandle *ud = (LuaFileHandle *)luaL_checkudata(L, 1, "esp32_file");
    if (ud->file) {
      if (ud->is_sd) sd_spi_take();
      ud->file->close();
      if (ud->is_sd) sd_spi_release();
      delete ud->file;
      ud->file = nullptr;
    }
    return 0;
  });
  lua_setfield(L, -2, "close");

  // Set the __index = method table
  lua_setfield(L, -2, "__index");

  // __gc finalizer
  lua_pushcfunction(L, [](lua_State *L) -> int {
    LuaFileHandle *ud = (LuaFileHandle *)luaL_checkudata(L, 1, "esp32_file");
    if (ud->file) {
      // Permanent leak detector: a GC-close only happens for a handle that
      // was ABANDONED (never close()d, never consumed by loadFile). Every
      // one of these lines is a bug sighting in some Lua file-handling path.
      SLog.printf("[FS] GC-close ud=%p f=%p sd=%d\n",
                  (void*)ud, (void*)ud->file, (int)ud->is_sd);
      if (ud->is_sd) sd_spi_take();
      ud->file->close();
      if (ud->is_sd) sd_spi_release();
      delete ud->file;
      ud->file = nullptr;
    }
    return 0;
  });
  lua_setfield(L, -2, "__gc");

  lua_pop(L, 1); // pop metatable

  SLog.println("Added esp32_file");


  // Inject our C++-backed io.open into the Lua global 'io' table
  lua_getglobal(L, "io"); // push io table

  if (lua_isnil(L, -1)) {
    lua_newtable(L);           // create io table if not present
    lua_setglobal(L, "io");    // set it
    lua_getglobal(L, "io");    // push it again
  }

  lua_pushcfunction(L, lua_io_open);
  lua_setfield(L, -2, "open"); // io.open = lua_io_open

  lua_pop(L, 1); // pop io table

  SLog.println("Patched IO");

  SLog.println("[LUA] LuaVGL environment initialized");
  SLog.printf("[LUA] Free heap: %d bytes\n", ESP.getFreeHeap());
  SLog.printf("[LUA] Free PSRAM: %d bytes\n", ESP.getFreePsram());

  if (!fs_mounted) {
    SLog.println("Filesystem not mounted, can't load Lua scripts");

    const char *fallbackScript = R"(
    local root = lvgl.Object()
    root:set { w = lvgl.HOR_RES(), h = lvgl.VER_RES() }

    root:Label {
      text = "Filesystem not mounted\nUpload Lua scripts to flash",
      align = lvgl.ALIGN.CENTER
    }

    return root
  )";

    if (luaL_dostring(L, fallbackScript) != 0) {
      SLog.print("Lua fallback script error: ");
      SLog.println(lua_tostring(L, -1));
      lua_pop(L, 1);
    }

    return;
  }

#ifdef MESHPUNK_EMBED_PACK
  // Deferred first-boot extraction (flag set at mount time in setup). LVGL is
  // up, but the backlight normally turns on only after createUI() — force it
  // on now so the splash is visible. setupLuaVGL() also re-runs when Lua is
  // rebuilt after an ELF module exits; the flag is only ever set during boot,
  // so this is a no-op there.
  if (s_pack_extract_pending) {
    s_pack_extract_pending = false;
    display_dev_backlight_init();
    display_dev_brightness(display_brightness);

    s_pack_splash_label = lv_label_create(lv_scr_act());
    lv_obj_set_style_text_align(s_pack_splash_label, LV_TEXT_ALIGN_CENTER, 0);
    // Force plain white — the theme's default text color is grey and unreadable
    // on the black boot screen.
    lv_obj_set_style_text_color(s_pack_splash_label, lv_color_white(), 0);
    lv_obj_center(s_pack_splash_label);
    lv_label_set_text(s_pack_splash_label,
        "First-time setup\n\n"
        "Unpacking filesystem...\n\n"
        "This can take a few minutes.\n"
        "Do NOT power off or restart.");
    lv_refr_now(NULL);

    bool pack_ok = extract_data_pack();

    if (pack_ok) {
      // This boot loaded no protocol module (pack_unpack_ahead), and it read
      // the fonts and the emoji blob before the unpack wrote them. The restart
      // (the _system_reboot sequence) starts them all from the unpacked
      // drive; the next boot's marker check finds nothing to unpack.
      lv_label_set_text(s_pack_splash_label,
          "First-time setup\n\n"
          "Unpacking done.\n"
          "Restarting...");
      lv_refr_now(NULL);
      delay(1000);
      meshpunk_persist_and_quiesce("restart after the data pack unpack");
      display_dev_sleep(true);
      ESP.restart();
    } else {
      // The marker is written last, so a failed pass retries on the next boot
      // (see extract_data_pack). Tell the user instead of silently moving on.
      lv_label_set_text(s_pack_splash_label,
          "Unpack FAILED\n\n"
          "It will retry on the next boot.\n"
          "If this repeats, reflash the firmware.");
      lv_refr_now(NULL);
      delay(3000);
    }
    lv_obj_delete(s_pack_splash_label);
    s_pack_splash_label = nullptr;
  }
#endif

  String scriptPath = String(LUA_PATH) + "main.lua";
  SLog.printf("[LUA] Reading script: %s\n", scriptPath.c_str());
  String script = readFile(scriptPath.c_str());
  SLog.printf("[LUA] Script length: %d bytes\n", script.length());

  if (script.length() == 0) {
    SLog.print("Lua script not found: ");
    SLog.println(scriptPath);

    const char *fallbackScript = R"(
    local root = lvgl.Object()
    root:set { w = lvgl.HOR_RES(), h = lvgl.VER_RES() }

    root:Label {
      text = "Lua script missing",
      align = lvgl.ALIGN.CENTER
    }

    return root
  )";

    luaL_dostring(L, fallbackScript); // no need to recheck error here
    return;
  }

  SLog.print("[LUA] Executing Lua script: ");
  SLog.println(scriptPath);
  SLog.println("[LUA] --- luaL_dostring BEGIN ---");

  int lua_result = luaL_dostring(L, script.c_str());

  SLog.printf("[LUA] --- luaL_dostring END --- result=%d\n", lua_result);

  if (lua_result != 0) {
    const char *luaError = lua_tostring(L, -1);
    SLog.print("Lua execution error: ");
    SLog.println(luaError);

    // Escape any embedded quotes or newlines
    String escapedError = String(luaError);
    escapedError.replace("\\", "\\\\");
    escapedError.replace("\"", "\\\"");
    escapedError.replace("\n", "\\n");

    String fallbackScript = R"(
    local root = lvgl.Object()
    root:set { w = lvgl.HOR_RES(), h = lvgl.VER_RES() }

    root:Label {
      text = ")" + escapedError +
                            R"(",
      align = lvgl.ALIGN.CENTER
    }

    return root
  )";

    if (luaL_dostring(L, fallbackScript.c_str()) != 0) {
      SLog.print("Fallback display error: ");
      SLog.println(lua_tostring(L, -1));
    }

    lua_pop(L, 1);
    return;
  }

  return;
}

// ── Lua teardown / bring-up (ELF-launch fragmentation fix) ──────────────────
// Heavy ELF modules (Doom, PICO-8) need a large CONTIGUOUS PSRAM block, which a
// prior Map+meshprint session fragments by churning small Lua objects through
// the shared heap. Lua never executes while an ELF runs, so we fully shut Lua
// down on launch: lua_close() frees every Lua object back to the heap, the holes
// coalesce, and the ELF loader gets a clean block. Lua + the launcher are
// recreated on ELF exit. See the plan in lua_arena_plan / meshprint_strt_frag.

// Tear the whole Lua world down. Safe preconditions (audited):
//  - The C->Lua pump, proto_slot_lua_tick_all(), is guarded by `!L`, and
//    the protocols drop their lua_State references in
//    proto_slot_lua_close_all(); the mesh task
//    (Core 1) only enqueues RX events and never calls Lua.
//  - Message persistence is C-side (mstore appends), so traffic during
//    teardown is saved to disk and reloaded from the store later.
//  - lua_close() runs luavgl __gc -> lv_obj_del on the whole widget tree, so
//    LVGL MUST stay initialized here. We do NOT touch LVGL core or buf1/buf2.
//    luavgl's group gc was patched to spare the C-owned default group.

// sound_mark() taken in setup() right after notify_init(): ids below it are
// C-owned residents (the notify melody); ids at/above it were created via the
// Lua bindings and are swept here when Lua dies.
static int s_boot_sound_mark = 0;

void luaTearDown() {
  if (!L) return;
  lua_State *dead = L;
  L = NULL;
  // The nav scopes' declared backs are references into the dying state.
  for (int i = 0; i < NAV_STACK_MAX; i++) nav_stack[i].back_ref = 0;
  // Every protocol drops its lua_State references before the state dies.
  proto_slot_lua_close_all();
  // The only reader of the capture ring dies with Lua; free it here so an
  // armed capture can't hold ~14KB of PSRAM through the ELF run. rcap is
  // protocol-agnostic, so this holds under every protocol module too.
  MESH_LOCK();
  rcap::stop();
  MESH_UNLOCK();
  // Lua sockets die with their owner; this also ends the Core-1 net worker,
  // so its 16KB internal-SRAM stack is free before an ELF module allocates.
  // A microphone session ends with it (the player resumes; the module's own
  // takeover suspends it again). The session plugin goes first: its worker
  // reads that session and its memory is the module's to reclaim. A resident
  // plugin stays (plugin/plugin_abi.h).
  plugin_unload_session("lua teardown");
  mic_lua_close_all("lua teardown");
  mic_lua_release_holds("lua teardown");
  screen_hold_clear("lua teardown");
  lua_net_close_all("lua teardown");
  lua_close(dead);                            // GCs luavgl widgets -> lv_obj_del
  // A camera session ends after lua_close: its viewfinder pictures are image
  // sources of widgets that lua_close has just deleted.
  cam_lua_close_all("lua teardown");
  // Free the non-Lua global state that survives lua_close and otherwise caps
  // the largest contiguous block. emoji_font_reload(true) releases all of it:
  //  - the emoji glyph cache (per-glyph pixel + descriptor blocks);
  //  - the LVGL image/draw-buf cache (decoded icons/markers);
  //  - the emoji blob: its open file and its three tables (codepoint index,
  //    sequence table, sequence index). The blob opens at the first emoji
  //    lookup, which comes after lua_arena_create(), so those blocks lie
  //    above the theme font buffers: while they stay, the font buffers freed
  //    below cannot merge with the free space above them.
  // Every user of the blob runs in Lua's context or inside LVGL
  // (emoji_compose / emoji_decompose: the Lua bindings and the protocol's Lua
  // dispatch; glyph loads: LVGL), and the first use after luaBringUp() opens
  // the blob again. Core-0 only.
  emoji_font_reload(true);
  // Runtime TTF fonts: buffers + glyph caches are the same class of resident
  // PSRAM cluster — release them all (chain reverts to montserrat); the
  // post-ELF luaBringUp() -> setupLuaVGL() -> theme_font_init() reloads the
  // default, and the theme re-apply in main.lua restores any theme font.
  theme_font_release_all();
  // Sweep every Lua-created sound object: the handles died with lua_close, and
  // the heavy module wants the contiguous PSRAM their PCM renders occupy. The
  // notify melody sits below the boot mark and survives (alerts during Doom).
  sound_sweep(s_boot_sound_mark, 0);
  lua_arena_destroy();   // free the now-empty Lua arena -> coalesces up for the ELF
}

// Recreate Lua + the launcher (boot path and post-ELF-exit path are identical).
// lua_arena_create() MUST run before setupLuaVGL() (which calls lua_newstate ->
// lua_psram_alloc); setupLuaVGL() then builds the state, registers every binding,
// installs the require searcher, and loads the launcher main.lua at its tail.
void luaBringUp() {
  // Runtime TTF fonts FIRST, then the arena. TLSF is good-fit: with the arena
  // already up, the ~430KB font buffers land in the freshly-made 1MB gap (the
  // smallest block that fits) and permanently eat ~86% of the churn shield —
  // session churn then overflows into the reserve above the arena and bisects
  // it (the root cause of the Map tile-pool failures, hw-confirmed
  // 2026-07-13). Loading fonts first puts them at the bottom of the pristine
  // region instead; the gap + arena stack ABOVE them and the gap stays fully
  // empty for churn. At ELF launch luaTearDown frees fonts + arena together,
  // so fonts + gap + arena still coalesce into one block for the module.
  // Also the post-ELF restore point — luaTearDown released every font; this
  // reloads the defaults and main.lua's theme re-apply restores theme fonts.
  theme_font_init(font_ui_pref.c_str(), font_text_pref.c_str());
  lua_arena_create();
  setupLuaVGL();
}

volatile bool lora_packet_ready = false;

// Route mbedTLS's heap allocations (the ~32-48 KB of TLS record/handshake/X.509
// buffers per HTTPS session) to PSRAM. The Arduino framework is built with
// CONFIG_MBEDTLS_INTERNAL_MEM_ALLOC, so by default they land in internal SRAM —
// which, alongside resident BLE + WiFi, leaves no room for the handshake's
// hardware-SHA DMA buffer ("esp-sha: Failed to allocate buf memory"), blocking
// all HTTPS map-tile downloads. MBEDTLS_PLATFORM_MEMORY is defined in the
// framework's mbedtls config, so we override the allocator at runtime — the
// equivalent of CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC without a framework rebuild.
// The small hardware SHA/AES DMA buffers are allocated separately by the
// esp_sha/esp_aes drivers and stay internal; moving the big buffers out is what
// frees the internal headroom those DMA allocs need.
static void *mbedtls_psram_calloc(size_t n, size_t size) {
  return heap_caps_calloc(n, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

// Boot-time PSRAM/internal accounting. Prints free + largest-contiguous after each
// init stage so the baseline consumption can be attributed to specific subsystems:
// the DROP in `free` between two consecutive lines is that stage's cost. `lua=` is
// the Lua heap (lua_gc COUNT, PSRAM-routed) — the prime unknown; 0 until the Lua
// state exists, then it jumps when createUI() loads the launcher + libraries.
static void log_boot_mem(const char* stage) {
  unsigned lua_kb = L ? (unsigned)lua_gc(L, LUA_GCCOUNT, 0) : 0;
  SLog.printf("[boot][mem] %-20s psram free=%uKB largest=%uKB | int free=%uKB | lua=%uKB\n",
              stage,
              (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024),
              (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) / 1024),
              (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
              lua_kb);
}

void setup() {
  // From here on a panic leaves its place for the next boot (panic_record.h).
  panic_record_arm();
  // Enlarge the UART TX buffer so the ISR drains it in the background and SLog's
  // best-effort writes (availableForWrite-gated) almost never have to drop. Must
  // precede begin(). 8 KB gives the tdeck-link device-role TX headroom (its
  // SYNC2 answers must not drop when the USB host is briefly not draining).
  // ~8 KB ≈ 700 ms of SLog backlog at 115200 before any line drops.
  Serial.setTxBufferSize(8192);
  // RX likewise: as a tdeck-link device role, peer frames arrive here, and the
  // default 256-byte ring overflowed (dropping bytes MID-FRAME) whenever the
  // Core-1 link task starved a few hundred ms. 4 KB rides out multi-second
  // stalls; the link layer's CRC + retransmit covers whatever still drops.
  // On the S3 boards (HWCDC) the ring is a FreeRTOS queue, one heap block of
  // the queue's header plus the bytes: sized for a block of 4,096
  // (heap_fit.h).
  Serial.setRxBufferSize(HEAP_FIT(4096) - sizeof(StaticQueue_t));
  Serial.begin(115200);
  SLog.println("Delaying for 50ms...");
  delay(50);

  SLog.println("MeshPunk");

  // Push all mbedTLS allocations to PSRAM before any subsystem can open a TLS
  // session (BLE/WiFi come up later in setup). Frees the internal SRAM the HTTPS
  // tile handshake's hardware-SHA DMA buffer needs. See mbedtls_psram_calloc.
  mbedtls_platform_set_calloc_free(mbedtls_psram_calloc, heap_caps_free);

#if !defined(BOARD_TDISPLAY_P4)
  // malloc() serves requests of up to 4095 bytes from internal RAM and
  // larger ones from PSRAM first (the Arduino core sets 4096 at start-up).
  // The stdio buffer of an open Arduino File is a 4096-byte request, so it
  // comes from PSRAM.
  heap_caps_malloc_extmem_enable(4095);
#endif

  // Create SPI/mesh mutexes and cross-core queues before any subsystem
  // that relies on them. Safe to call before LVGL/TFT init because the
  // macros no-op when the handle is null (not needed — this runs first —
  // but defensive).
  meshpunk_sync_init();

  // The protocol slots (proto_slot.h), registered before anything reads a
  // slot or the settings file (firmware_prefs_load below gives each slot its
  // saved choice; firmware_prefs_save writes it): LoRa, then WiFi, then BLE.
  // Standby and power-off stop the live slots from the last registered to the
  // first (BLE, then WiFi); standby's wake resumes them in this order.
  lora_slot_register();
  wifi_slot_register();
  ble_slot_register();
#if defined(BOARD_TDISPLAY_P4)
  // Then the keyboard's three radio slots (radio/kbd_slots_tdisplay_p4.h):
  // CC1101, nRF24, NFC; with or without a keyboard docked, as the keyboard
  // is probed after the settings file is read.
  kbd_slots_register();
#endif

  // The download transfer buffer (_wifi_download_file) is allocated HERE, at
  // boot, while the PSRAM heap is clean: it sits at a low address, below every
  // later allocation, and is never freed.
  // The map tile worker's two scratch buffers (s_tile_png_buf, s_rgb565_buf) are
  // not allocated here: the worker takes them at its first fetch and they are
  // freed when it ends (tile_scratch_free).
  s_dl_buf = (uint8_t *)heap_caps_malloc(DL_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  SLog.printf("[boot] download buffer: %p\n", (void*)s_dl_buf);
  // PSRAM ceiling at boot (before LVGL/Lua/mesh init consume it). total tells us
  // how much we actually have to work with; everything below is carved from this.
  SLog.printf("[boot][mem] psram total=%uKB free=%uKB largest=%uKB | int free=%uKB largest=%uKB\n",
              (unsigned)(heap_caps_get_total_size(MALLOC_CAP_SPIRAM) / 1024),
              (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024),
              (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) / 1024),
              (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
              (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024));

  // A panic reboot is a CPU-only reset (RTC_SW_CPU_RST): the GPIO matrix and
  // a latched radio IRQ line survive it. If a level-typed standby wake was
  // armed at the crash, the first attachInterrupt below would install the
  // GPIO ISR service onto an already-asserted status bit and storm the
  // interrupt watchdog at every boot (symbolized gpio_intr_service loop) —
  // a boot loop only a full power cycle escapes. Neutralize the wake pins'
  // interrupt config before any ISR service can exist.
  // (A board whose DIO1 is an expander line, not a GPIO, defines it -1.)
  if (PIN_LORA_DIO1 >= 0) {
    gpio_intr_disable((gpio_num_t)PIN_LORA_DIO1);
    gpio_set_intr_type((gpio_num_t)PIN_LORA_DIO1, GPIO_INTR_DISABLE);
  }
  gpio_intr_disable((gpio_num_t)PIN_BOOT_BTN);
  gpio_set_intr_type((gpio_num_t)PIN_BOOT_BTN, GPIO_INTR_DISABLE);

  // Input pins + ISRs that need no bus/peripheral power (board input backend),
  // and the input layer's prefs-save hook (same pattern as sound_init).
  input_dev_preinit();
  input_ui_init(firmware_prefs_save);

  // Peripheral power rail (board power backend)
  power_dev_init();

  // Kick off one-shot GPS time sync; gps_sync_poll() runs it to completion in loop().
  gps_sync_begin();

  // Set CS on all SPI buses to high level during initialization
  // Park every chip select this board hangs on the shared SPI bus. Boards
  // where the radio has the bus to itself (Heltec) define only PIN_LORA_CS.
  pinMode(PIN_LORA_CS, OUTPUT);
  digitalWrite(PIN_LORA_CS, HIGH);
#if defined(PIN_SD_CS)
  pinMode(PIN_SD_CS, OUTPUT);
  digitalWrite(PIN_SD_CS, HIGH);
#endif
#if defined(PIN_TFT_CS)
  pinMode(PIN_TFT_CS, OUTPUT);
  digitalWrite(PIN_TFT_CS, HIGH);
#endif

  pinMode(PIN_SPI_MISO, INPUT_PULLUP);
  SPI.begin(PIN_SPI_SCK, PIN_SPI_MISO, PIN_SPI_MOSI); // radio (+ SD/TFT where shared)

  pinMode(PIN_BOOT_BTN, INPUT_PULLUP);


  // Boot splash: panel and backlight now, so the screen shows life through
  // the mesh bring-up instead of staying dark until the home screen. LVGL
  // paints over it once the UI exists; the saved brightness is applied again
  // when the prefs load below.
  SLog.println("Initializing display");
  display_dev_init();
  display_dev_splash();
  display_dev_backlight_init();
  display_dev_brightness(display_brightness);

  // Initialize filesystem. Both the CSV and merge_bin.py declare our data
  // partition as "assets"; "spiffs" is only reached on devices whose partition
  // table predates that rename (an app-only update does not rewrite the table).
  // Select on which PARTITION EXISTS, never on which mount succeeds: "spiffs"
  // is the ESP32 default name, so on a multi-firmware device it can belong to
  // another firmware, and mounting with format-on-fail would erase its data.
#ifdef MESHPUNK_EMBED_PACK
  ensure_data_partition();  // reboots if it had to create one
#endif
  const bool have_assets =
      esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, "assets") ||
      esp_partition_find_first(ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x83, "assets");
  if (!have_assets)
    SLog.println("LittleFS: no \"assets\" partition, using legacy \"spiffs\" (pre-rename table)");
  const char* fs_label = have_assets ? "assets" : "spiffs";
  // Crash-report notification text, filled by the reset-reason block inside
  // the LittleFS branch below, posted after notify_init() (notify_post is a
  // silent no-op before it).
  char crash_notice[96] = {0};

  if (LittleFS.begin(true, "/littlefs", 10, fs_label)) {
    fs_mounted = true;
    g_lfs_mount_label = fs_label;
    SLog.printf("LittleFS mounted successfully (label: %s)\n", g_lfs_mount_label);
#ifdef MESHPUNK_EMBED_PACK
    // Fresh/wiped filesystem or a firmware update with new bundled files: the
    // pack embedded in this binary must be extracted. Deferred to setupLuaVGL()
    // so the display is up and a progress splash shows during the minutes-long
    // unpack (see s_pack_extract_pending). This boot loads no protocol module
    // and restarts after the unpack (pack_unpack_ahead).
    s_pack_extract_pending = pack_needs_extract();
    if (s_pack_extract_pending)
      SLog.println("[PACK] extraction needed - deferred until display is up");
#endif

    SLog.println("LittleFS contents:");
    listDir(LittleFS, "/lua");

    // Why did the last boot end? Serial is nearly useless for these crashes
    // (they strike at reboot and the monitor rarely attaches in time), so an
    // abnormal end is reported DURABLY: a bell notification the user sees
    // whenever they next look, plus an appended /crash_log line (bounded).
    // The notification text goes into crash_notice (setup scope — declared
    // above the LittleFS block) and posts after notify_init() below.
    {
      esp_reset_reason_t rr = esp_reset_reason();
      const char* rn = rr == ESP_RST_PANIC    ? "PANIC" :
                       rr == ESP_RST_TASK_WDT ? "task WDT" :
                       rr == ESP_RST_INT_WDT  ? "interrupt WDT" :
                       rr == ESP_RST_BROWNOUT ? "brownout" :
                       rr == ESP_RST_SW       ? "software restart" :
                       // The chip's USB-UART or USB-Serial-JTAG reset
                       // (esp_system reset_reason.c), e.g. RTS on the
                       // USB-Serial-JTAG port.
                       rr == ESP_RST_USB      ? "USB peripheral" :
                       rr == ESP_RST_POWERON  ? "power-on" : "other";
      bool in_standby = LittleFS.exists("/standby_bc");
      SLog.printf("[BOOT] reset reason: %d (%s)%s\n", (int)rr, rn,
                  in_standby ? " — previous boot ended DURING STANDBY" : "");
      if (in_standby) LittleFS.remove("/standby_bc");
      // Where the panic happened (panic_record.h; the S3 and P4 builds).
      // Taken (and cleared) at every boot that mounts L:, this block.
      char prec[480];
      char pbrief[48];
      const bool have_prec = panic_record_take(prec, sizeof(prec), pbrief, sizeof(pbrief));
      if (have_prec) SLog.printf("[BOOT] panic record: %s\n", prec);
      if (rr == ESP_RST_PANIC || rr == ESP_RST_TASK_WDT ||
          rr == ESP_RST_INT_WDT || rr == ESP_RST_BROWNOUT) {
        snprintf(crash_notice, sizeof(crash_notice), "Crash last boot: %s%s",
                 have_prec ? pbrief : rn, in_standby ? " (during standby)" : "");
        if (LittleFS.exists("/crash_log")) {
          File probe = LittleFS.open("/crash_log", "r");
          size_t sz = probe ? probe.size() : 0;
          if (probe) probe.close();
          if (sz > 12288) LittleFS.remove("/crash_log");   // bounded history
        }
        File cl = LittleFS.open("/crash_log", "a", true);
        if (cl) {
          cl.printf("reason=%d (%s) standby=%d\n", (int)rr, rn, in_standby ? 1 : 0);
          if (have_prec) cl.printf("  %s\n", prec);
          // What the console last showed in that boot (panic_record.h): the
          // ROM's output (a Bluetooth controller assertion is there), then
          // the firmware's own log.
          const char* tail = nullptr;
          size_t tn = panic_record_rom_tail(&tail);
          if (tn) {
            cl.print("  rom output before the restart:\n");
            cl.write((const uint8_t*)tail, tn);
            if (tail[tn - 1] != '\n') cl.print("\n");
          }
          tn = panic_record_log_tail(&tail);
          if (tn) {
            cl.print("  log before the restart, oldest first:\n");
            cl.write((const uint8_t*)tail, tn);
            if (tail[tn - 1] != '\n') cl.print("\n");
          }
          cl.close();
        }
      }
      panic_record_tails_clear();
    }

    // Load firmware preferences (tz, use_sd, clock_fmt)
    firmware_prefs_load();
    display_dev_brightness(display_brightness);   // splash at the saved level
    // Alt emoji layer per-key map (defaults + /emoji_keymap overrides)
    input_ui_emoji_map_load();
    // Push the selection-highlight preferences into the live theme (the theme is
    // already inited; Lua applies the palette later and re-reads these).
    lv_theme_meshpunk_set_focus_solid(theme_focus_solid);
    lv_theme_meshpunk_set_focus_darken(theme_focus_darken);
  } else {
    SLog.println("Error mounting LittleFS!!");
  }

  // Initialize SD card for persistent mesh data (survives LittleFS reflash)
  SLog.println("===== SD CARD INIT =====");
  meshpunk_sd_mount();

  if (sd_mounted) {
    uint64_t cardSize = sd_dev_card_size() / (1024 * 1024);
    SLog.printf("[SD] Card mounted, size: %llu MB\n", cardSize);

    const char* required_dirs[] = {
      "/meshpunk",
      "/meshpunk/apps",
      "/meshpunk/messages",
      "/meshpunk/fonts",     // user-droppable .ttf files for Settings > Fonts
    };
    for (auto dir : required_dirs) {
      if (!sd_dev_fs().exists(dir)) {
        sd_dev_fs().mkdir(dir);
        SLog.printf("[SD] Created %s\n", dir);
      }
    }

    if (!LittleFS.exists("/firmware_prefs") && sd_dev_fs().exists("/meshpunk/firmware_prefs")) {
      sd_spi_take();
      bool ok = copyFile(sd_dev_fs(), "/meshpunk/firmware_prefs", LittleFS, "/firmware_prefs");
      sd_spi_release();
      if (ok) {
        SLog.println("[FW_PREFS] Imported from SD after reflash");
        firmware_prefs_load();
      } else {
        SLog.println("[FW_PREFS] SD import failed, using defaults");
      }
    }

    // The saved WiFi networks (radio/wifi_station.h), read by
    // wifi_station_boot() below.
    if (!LittleFS.exists(WIFI_CREDS_FILE) && sd_dev_fs().exists(WIFI_CREDS_SD_FILE)) {
      sd_spi_take();
      bool ok = copyFile(sd_dev_fs(), WIFI_CREDS_SD_FILE, LittleFS, WIFI_CREDS_FILE);
      sd_spi_release();
      SLog.printf("[WIFI_CREDS] %s from SD after reflash\n", ok ? "Imported" : "Import FAILED");
    }

    // The other direction: a card without a copy the internal drive has
    // (a new card) gets one now. firmware_prefs_save() and the station's
    // saved-network save write the card copy only when they run, and the
    // station's save runs only when a network is added, changed or forgotten.
    if (use_sd_pref && LittleFS.exists("/firmware_prefs") &&
        !sd_dev_fs().exists("/meshpunk/firmware_prefs")) {
      sd_spi_take();
      bool ok = copyFile(LittleFS, "/firmware_prefs", sd_dev_fs(), "/meshpunk/firmware_prefs");
      sd_spi_release();
      SLog.printf("[FW_PREFS] %s to SD\n", ok ? "Backed up" : "Backup FAILED");
    }

    if (use_sd_pref && LittleFS.exists(WIFI_CREDS_FILE) &&
        !sd_dev_fs().exists(WIFI_CREDS_SD_FILE)) {
      sd_spi_take();
      bool ok = copyFile(LittleFS, WIFI_CREDS_FILE, sd_dev_fs(), WIFI_CREDS_SD_FILE);
      sd_spi_release();
      SLog.printf("[WIFI_CREDS] %s to SD\n", ok ? "Backed up" : "Backup FAILED");
    }
  } else {
    SLog.println("[SD] Card mount FAILED");
  }

  // Partition layout, installed release and staged-image report; removes a
  // leftover update job (ota_update.cpp).
  ota_init_report();

  // The shared store's backend is decided here, BEFORE any protocol is
  // selected: a protocol's data home (peers/config/identity) lives on this
  // storage — the MeshCore contacts rule, so it survives reflashes when the
  // user runs on SD.
  // SD card wear protection starts in this first set_storage when it is on.
  mstore::wear_configure(sd_wear_pref, (uint32_t)sd_wear_mins * 60);
  if (sd_mounted && use_sd_pref) {
    mstore::set_storage(&sd_dev_fs(), "/meshpunk");
    SLog.println("[SD] Mesh storage: SD:/meshpunk/");
  } else {
    mstore::set_storage(&LittleFS, "");
    if (sd_mounted) SLog.println("[SD] SD available but user chose LittleFS");
    else            SLog.println("[SD] Using LittleFS (no SD card)");
  }

  // The shared protocol pool (BLE, WiFi and keyboard-radio modules), low in
  // PSRAM. The LoRa slot's module gets a block of its own when it is loaded,
  // further down (proto_pool.h).
  proto_pool_init();

  host_rtc = new VolatileRTCClock();
  // Hardware clock chip seed (rtc_dev.h; boards without a chip read false):
  // a boot seed like the last_gps file below, so every live tier beats it;
  // meshpunk_set_clock() writes phone-or-better times back to the chip.
  {
    uint32_t rtc_epoch = 0;
    if (rtc_dev_read(&rtc_epoch)) meshpunk_set_clock(CLOCK_TIER_SEED, rtc_epoch, "rtc-seed");
  }

  // The S3's NimBLE builds: one Bluetooth controller start and stop here,
  // while the internal heap is still one large block, so the controller's
  // permanent interrupt descriptor is made now (ble_transport.cpp).
  ble_transport_boot_controller_cycle();
  // The crypto hardware's lock and interrupts (TLS, the WPA2 join) are made
  // here too, on core 1, at the low end of the internal heap (net_boot.h).
  net_boot_crypto_residents();
  // The USB host interrupt's descriptor likewise (usb_manager.h).
  usb_manager_boot_residents();
  log_boot_mem("after BLE early");

  // The Core 1 task stacks join the other long-lived internal-RAM residents
  // here, ahead of the Lua session; the tasks start at the end of setup().
  meshpunk_reserve_task_stacks();
  log_boot_mem("after task stacks");

  mstore::set_retain_days(msg_retain_days);  // routing/message retention window

  // WiFi. wifi_station_boot() runs whatever the slot holds: the saved
  // networks (Settings lists them with WiFi off), the driver defaults and the
  // driver event hook. Then the WiFi protocol slot resolves its saved choice
  // and starts it: station turns the radio on and starts a connect round;
  // "none" leaves the radio off. On a boot that unpacks the data pack
  // (pack_unpack_ahead) the slot stays "none", as the other slots do, the
  // engine logs that, and the boot restarts after the unpack.
  wifi_station_boot();
  proto_slot_select(wifi_slot(), pack_unpack_ahead());
  proto_slot_start(wifi_slot());
  log_boot_mem("after wifi");
  if (eth_enabled_pref) {
    ethernet_begin();
    log_boot_mem("after ethernet");
  }

  // I2C bus + touch controller + keyboard probe/mode (board input backend);
  // kbd_brightness is the persisted backlight level applied on probe success.
  input_dev_init(kbd_brightness);
  // Touch-input default, derived from what the backend just reported: live
  // on a keyboardless board, off (chord-reachable) where a keyboard exists.
  input_ui_touch_mode_init();

  // Initialize I2S audio output on T-Deck speaker
  audio = audio_dev_init();
  sound_init(audio, firmware_prefs_save);
  cam_hw_probe();   // camera regulator + sensor chip ID ([CAM] lines); needs the I2C bus audio_dev_init opened
  usb_manager_init(firmware_prefs_save);   // USB audio route/speaker prefs persist here
  notify_init();   // pre-render the melody + pre-alloc the notification log
                   // (both C-owned PSRAM, placed BEFORE the Lua arena, survive lua_close)
  // Deferred protocol boot notices, one per slot (a refusal or a failed init
  // at select time; select ran before the notify system was up).
  for (int i = 0; i < proto_slot_count(); i++) {
    if (const char* pn = proto_slot_boot_notice(proto_slot_at(i))) notify_post(pn);
  }
  // Crash report from the boot block above (stashed — notify was down then).
  if (crash_notice[0]) notify_post(crash_notice);
  // SD card wear protection that could not start (set_storage ran earlier).
  if (const char* wn = mstore::wear_boot_notice()) notify_post(wn);
  // Boot watermark: every sound id below this is C-owned (the notify melody)
  // and survives every sweep; everything at/above it is Lua-created and gets
  // swept by luaTearDown on ELF launch (Lua handles die with lua_close anyway).
  s_boot_sound_mark = sound_mark();
  if (audio) audio->setVolume(sound_get_muted() ? 0 : sound_get_volume());
  SLog.printf("[AUDIO] %s init: vol=%d muted=%d\n",
              audio ? "I2S" : "no-I2S (buzzer/none backend)",
              sound_get_volume(), sound_get_muted() ? 1 : 0);
  log_boot_mem("after audio");
  // The microphone's ADC set up ahead of the first session (mic_dev.h).
  mic_capture_boot();

  // Initialize LORA Radio
  SLog.println(F("===== RADIO INIT ====="));

#if defined(BOARD_HELTEC_V4)
  // FEM LDO + type auto-detect + receive path, before the first radio access.
  board.begin();
#endif

  // Chip bring-up and the per-board module wiring live in the HAL (the
  // adapters radio_chip_sx126x.cpp and radio_chip_lr2021.cpp). The board's
  // transmit hooks run inside the HAL around every transmission, whichever
  // protocol sends: the Heltec V4 switches its front end there
  // (PunkHeltecBoard); the other boards' hooks are MeshCore's empty
  // defaults.
  radio_hal_init(&radio);
  radio_hal_set_tx_hooks([] { board.onBeforeTransmit(); }, [] { board.onAfterTransmit(); });
  radio_hal_begin();
#if defined(BOARD_TDISPLAY_P4)
  // The keyboard's radio chips share the bus radio_hal_begin() used: the
  // probe reads each chip's identity and puts the chip to sleep
  // (radio/kbd_chips_tdisplay_p4.h); then each of their slots resolves and
  // starts its saved choice. These selects run after the boot-notice loop
  // above, so their notices are posted here.
  kbd_chips_probe();
  {
    ProtoSlot* const kbd_rows[3] = { kbd_cc1101_slot(), kbd_nrf24_slot(), kbd_nfc_slot() };
    for (ProtoSlot* ks : kbd_rows) {
      proto_slot_select(ks, pack_unpack_ahead());
      proto_slot_start(ks);
      if (const char* pn = proto_slot_boot_notice(ks)) notify_post(pn);
    }
    kbd_slots_dock_boot();
  }
#endif

  delay(100);

  // Seed the clock + own-position from the last saved GPS fix until live GPS
  // syncs (or the user manually sets the time). Storage is configured above.
  // The seeded location survives sync restarts (only a new fix replaces it),
  // so ordering vs. gps_sync_begin()/the gps_task no longer matters.
  gps_last_load();

  // Flag a boot catch-up retention sweep; pruneStep runs it incrementally from
  // loop() once the clock is valid (seeded above, or after the first GPS fix).
  mstore::prune_mark_due();

  log_boot_mem("after radio init");

  // LVGL tick function
  lvgl_ticker.attach_ms(5, []() {
    lv_tick_inc(5); // Increment LVGL tick counter every 5ms
  });

  // Initialize LVGL
  setupLvgl();
  log_boot_mem("after setupLvgl");

  // Set LVGL screen to opaque dark background
  // Without this, LVGL objects are transparent and the raw TFT fill color shows through
  lv_obj_set_style_bg_color(lv_scr_act(), lv_color_make(0x10, 0x10, 0x10), 0);
  lv_obj_set_style_bg_opa(lv_scr_act(), LV_OPA_COVER, 0);

  // Reserve the USB dynamic-driver pool NOW — before the first luaBringUp()
  // ever runs — so it lands at the bottom of PSRAM below the fonts, the 1MB
  // gap and the Lua arena. Driver modules then load/unload into the pool at
  // any session time without fragmenting the block ELF games coalesce (the
  // same long-lived-before-arena rule the font buffers follow; see
  // luaBringUp). The arena sizes itself dynamically, so the pool is
  // absorbed automatically.
  usb_driver_pool_init();
  log_boot_mem("after usb driver pool");

  // T-Deck↔T-Deck peer link bridge (Core-1 pump task; device-role serial +
  // session timers — the USB-host backend registers later via the tdeck
  // driver's link socket). See src/tdeck_link.cpp.
  tdeck_link_init();

  // The Map's tile fetch queues and mutexes (PSRAM).
  tile_fetch_init();

  // A module launch's arguments and the Lua sockets' slots (PSRAM).
  elf_host_init();
  lua_net_init();

  // The small-block strip is the last PSRAM allocation of setup() before the
  // first luaBringUp(): the theme font buffers allocated there start right
  // after it.
  small_strip_create();
  log_boot_mem("after small-block strip");

  // The battery's first reading (power/battery.h): the buses are up, and the
  // protocols started below (the BLE companion's battery) and Lua take it.
  battery_begin();

  // The LoRa protocol: selected and started here, after every other
  // long-lived PSRAM block of setup() and before the first Lua session, so
  // the block made for its module (proto_pool.h) borders the space the
  // session and the ELF games use: returned at a later unload, it joins that
  // space again. proto_slot_select resolves the saved choice (module load and
  // checks; no other protocol is substituted for one that cannot run), the
  // LoRa row's hooks hand the protocol the firmware's settings around its
  // start(), and the protocol programs the radio through the host API and
  // enters RX itself. A start failure leaves the protocol held, with its loop
  // and Lua surface and the radio not receiving; the slot engine logs it and
  // posts the bell notice (proto_slot_start).
  proto_slot_select(lora_slot(), pack_unpack_ahead());
  if (const char* pn = proto_slot_boot_notice(lora_slot())) notify_post(pn);
  SLog.printf("===== PROTO INIT: %s =====\n", proto_slot_active(lora_slot()));
  proto_slot_start(lora_slot());
  // The BLE protocol slot, after the LoRa slot: a protocol that depends on a
  // LoRa protocol names it in ProtoOps.needs ("lora:meshcore" for the
  // companion) and is linked against that protocol's loaded module; the
  // engine refuses it when the LoRa slot holds another one. This loads and
  // inits the protocol module; the controller and host come up with the
  // transport when the protocol's start() opens the GATT service in
  // proto_slot_start() below. On a boot that unpacks the data pack
  // (pack_unpack_ahead) both slots stay "none", the engine logs that, and
  // the boot restarts after the unpack.
  proto_slot_select(ble_slot(), pack_unpack_ahead());
  if (const char* pn = proto_slot_boot_notice(ble_slot())) notify_post(pn);
  log_boot_mem("after the LoRa protocol");

  SLog.println("===== LUA INIT =====");

  // Initialize LuaVGL. luaBringUp() creates the Lua PSRAM arena (+ offset gap) and
  // then setupLuaVGL() — same path used to recreate Lua after an ELF exits.
  luaBringUp();

  SLog.println("[LUA] luaBringUp() returned");
  log_boot_mem("after setupLuaVGL");

  // Create UI
  createUI();
  log_boot_mem("after createUI");


  // Adjust backlight
  display_dev_backlight_init();
  display_dev_brightness(display_brightness);
  last_activity_ms = millis();

  // Start the selected BLE protocol before spawning the mesh task — its
  // loop() ticks inside mesh_task_body on Core 1.
  proto_slot_start(ble_slot());
  log_boot_mem("after BLE start");

  // Hand off mesh + radio to Core 1 now that the protocol, Lua, and LVGL are
  // all up. Must happen AFTER createUI / setupLuaVGL so that any RX events
  // arriving from the mesh task have something to drain into.
  SLog.printf("[TASK] setup() running on core=%d; spawning mesh_task on Core 1\n",
                xPortGetCoreID());
  meshpunk_spawn_mesh_task();
  meshpunk_spawn_gps_task();
  log_boot_mem("setup done");
}

// Dispatch the mic-key notifications shortcut into Lua (topbar.on_shortcut).
// The keyboard reader (LVGL indev callback) only sets the flag; the Lua call
// happens here, outside indev processing. During ELF runs L is NULL and the
// press is dropped — the melody/blink already announce notifications
// mid-module, and the store is reviewed after the run.
static void dispatch_topbar_shortcut() {
  if (!input_ui_take_topbar_shortcut()) return;
  if (!L) return;
  lua_getglobal(L, "require");
  lua_pushstring(L, "lib/topbar");
  if (lua_pcall(L, 1, 1, 0) != LUA_OK) { lua_pop(L, 1); return; }
  lua_getfield(L, -1, "on_shortcut");
  lua_remove(L, -2);   // drop the module table
  if (!lua_isfunction(L, -1)) { lua_pop(L, 1); return; }
  if (lua_pcall(L, 0, 0, 0) != LUA_OK) {
    SLog.printf("[topbar] on_shortcut error: %s\n", lua_tostring(L, -1));
    lua_pop(L, 1);
  }
}

// Dispatch the alt+backspace home chord into Lua (apps.home_shortcut: closes
// any parentless popups, then go_home). Same deferral as the shortcuts above;
// during ELF runs L is NULL and the hold is the ELF host's own exit chord.
static void dispatch_home_shortcut() {
  if (!input_ui_take_home_shortcut()) return;
  if (!L) return;
  lua_getglobal(L, "require");
  lua_pushstring(L, "lib/apps");
  if (lua_pcall(L, 1, 1, 0) != LUA_OK) { lua_pop(L, 1); return; }
  lua_getfield(L, -1, "home_shortcut");
  lua_remove(L, -2);   // drop the module table
  if (!lua_isfunction(L, -1)) { lua_pop(L, 1); return; }
  if (lua_pcall(L, 0, 0, 0) != LUA_OK) {
    SLog.printf("[home] home_shortcut error: %s\n", lua_tostring(L, -1));
    lua_pop(L, 1);
  }
}

// ── Back (input_ui_take_back: Esc, or Shift+Backspace on the board's own
// keyboard) ──
// Gives the active window its back, the first of these that applies:
//  1. the on-screen keyboard is open (lib/osk, not a nav scope): close it;
//  2. a dropdown in the window has its list open: send it Esc, which puts
//     back the selection it opened with and closes the list (lv_dropdown.c);
//  3. the top scope declared a back action (nav.push / nav.replace
//     { back = fn }): run it;
//  4. a back button in the window: press it as a tap does. A button marked
//     with LV_OBJ_FLAG_USER_1 (nav.back_button) first, else the first button
//     whose label reads, in rank order, one of k_back_labels;
//  5. nothing applies: one console line naming the app.
// The window is the top scope's container widened to the highest object that
// holds it below the screen without also holding the scope beneath: a popup's
// whole box, or the app's root for its view. With no scope on the stack (an
// app that never set one), the window is the screen.
static const char *const k_back_labels[] = {
  "Back", "Close", "Cancel", "<", "X", "Home", "Quit", "Exit",
};
#define BACK_LABELS ((int)(sizeof(k_back_labels) / sizeof(k_back_labels[0])))

struct BackFind {
  lv_obj_t *button;     // the pick so far
  int       rank;       // 0 = marked, 1 + k_back_labels index, BACK_LABELS + 1 = none
  lv_obj_t *dropdown;   // a dropdown with its list open
};

// A button's label: its first child that is a label.
static const char *back_label_of(lv_obj_t *btn) {
  uint32_t n = lv_obj_get_child_count(btn);
  for (uint32_t i = 0; i < n; i++) {
    lv_obj_t *c = lv_obj_get_child(btn, i);
    if (lv_obj_check_type(c, &lv_label_class)) return lv_label_get_text(c);
  }
  return NULL;
}

// Walks `obj` and everything in it, in child order. A hidden object and all it
// holds are passed over; a disabled one is never picked. At equal rank the
// first found wins.
static void back_find(lv_obj_t *obj, BackFind *f) {
  if (lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN)) return;
  if (!lv_obj_has_state(obj, LV_STATE_DISABLED)) {
    if (lv_obj_has_flag(obj, LV_OBJ_FLAG_USER_1)) {
      if (f->rank > 0) { f->button = obj; f->rank = 0; }
    } else if (f->rank > 1 && lv_obj_has_class(obj, &lv_button_class)) {
      const char *t = back_label_of(obj);
      for (int i = 0; t && i + 1 < f->rank; i++) {
        if (strcmp(t, k_back_labels[i]) == 0) { f->button = obj; f->rank = i + 1; break; }
      }
    }
    if (!f->dropdown && lv_obj_has_class(obj, &lv_dropdown_class) &&
        lv_dropdown_is_open(obj)) {
      f->dropdown = obj;
    }
  }
  uint32_t n = lv_obj_get_child_count(obj);
  for (uint32_t i = 0; i < n; i++) back_find(lv_obj_get_child(obj, i), f);
}

// Whether `obj` is `anc` or lies inside it.
static bool obj_inside(lv_obj_t *obj, lv_obj_t *anc) {
  for (; obj; obj = lv_obj_get_parent(obj))
    if (obj == anc) return true;
  return false;
}

// The window of the scope at stack index `idx` (above).
static lv_obj_t *back_window(int idx) {
  lv_obj_t *w = nav_stack[idx].cont;
  lv_obj_t *below = idx > 0 ? nav_stack[idx - 1].cont : NULL;
  for (;;) {
    lv_obj_t *p = lv_obj_get_parent(w);
    if (!p || !lv_obj_get_parent(p)) break;     // p is a screen or a layer
    if (below && obj_inside(below, p)) break;   // p holds the scope beneath
    w = p;
  }
  return w;
}

// The events a tap sends (lv_indev.c), in order. A handler may delete the
// button, and the rest are not sent then.
static void back_press(lv_obj_t *btn) {
  static const lv_event_code_t seq[] = {
    LV_EVENT_PRESSED, LV_EVENT_RELEASED, LV_EVENT_SHORT_CLICKED, LV_EVENT_CLICKED,
  };
  for (lv_event_code_t c : seq) {
    if (!lv_obj_is_valid(btn)) return;
    if (lv_obj_send_event(btn, c, NULL) == LV_RESULT_INVALID) return;
  }
}

static void dispatch_back() {
  if (!input_ui_take_back()) return;
  if (!L) return;

  if (input_ui_osk_active()) {
    lua_getglobal(L, "require");
    lua_pushstring(L, "lib/osk");
    if (lua_pcall(L, 1, 1, 0) != LUA_OK) {
      SLog.printf("[NAV] back: lib/osk error: %s\n", lua_tostring(L, -1));
      lua_pop(L, 1);
      return;
    }
    lua_getfield(L, -1, "close");
    lua_remove(L, -2);   // drop the module table
    if (lua_pcall(L, 0, 0, 0) != LUA_OK) {
      SLog.printf("[NAV] back: osk.close error: %s\n", lua_tostring(L, -1));
      lua_pop(L, 1);
      return;
    }
    SLog.println("[NAV] back: closed the on-screen keyboard");
    return;
  }

  nav_check_valid();
  NavScope *top = nav_top();
  BackFind f = { NULL, BACK_LABELS + 1, NULL };
  back_find(top ? back_window(nav_depth - 1) : lv_screen_active(), &f);

  if (f.dropdown) {
    SLog.println("[NAV] back: closed a dropdown list");
    uint32_t key = LV_KEY_ESC;
    lv_obj_send_event(f.dropdown, LV_EVENT_KEY, &key);
    return;
  }
  if (top && top->back_ref > 0) {
    SLog.printf("[NAV] back: the scope's own back (depth %d)\n", nav_depth);
    lua_rawgeti(L, LUA_REGISTRYINDEX, top->back_ref);
    if (lua_pcall(L, 0, 0, 0) != LUA_OK) {
      SLog.printf("[NAV] back: scope back error: %s\n", lua_tostring(L, -1));
      lua_pop(L, 1);
    }
    return;
  }
  if (f.button) {
    if (f.rank > 0) {
      SLog.printf("[NAV] back: pressed \"%s\" (depth %d)\n", k_back_labels[f.rank - 1], nav_depth);
    } else {
      const char *t = back_label_of(f.button);
      SLog.printf("[NAV] back: pressed the marked button%s%s%s (depth %d)\n",
                  t ? " \"" : "", t ? t : "", t ? "\"" : "", nav_depth);
    }
    back_press(f.button);
    return;
  }

  // Nothing to do: name the app (lib/apps' current; nil = the launcher).
  lua_getglobal(L, "require");
  lua_pushstring(L, "lib/apps");
  int ok = lua_pcall(L, 1, 1, 0) == LUA_OK;
  if (ok) lua_getfield(L, -1, "current");
  const char *app = !ok ? "?" : lua_isstring(L, -1) ? lua_tostring(L, -1) : "launcher";
  SLog.printf("[NAV] back: nothing to press in %s (depth %d)\n", app, nav_depth);
  lua_pop(L, ok ? 2 : 1);
}

// Auto-enable legacy ASCII keyboard mode when the backend's detection
// heuristic (input_tdeck.cpp, run from the UI keyboard poll) flagged old
// keyboard-MCU firmware. Runs here so the prefs flash write happens outside
// LVGL indev processing.
static void dispatch_kb_legacy_autoswitch() {
  if (!input_dev_kbd_legacy_autoswitch_pending()) return;
  input_ui_set_legacy(true, /*save=*/true);
  notify_post("Old keyboard firmware detected - compatibility mode enabled: "
              "keys register one at a time, key combos and holds won't work "
              "(restart device to exit games). Toggle in Settings > Device");
  SLog.println("[KB] old keyboard firmware detected, legacy ASCII mode auto-enabled");
  // On-screen toast on top of the bell notification (apps.kb_legacy_popup →
  // utils.createNotification). Same Lua-call shape as the dispatches above.
  if (!L) return;
  lua_getglobal(L, "require");
  lua_pushstring(L, "lib/apps");
  if (lua_pcall(L, 1, 1, 0) != LUA_OK) { lua_pop(L, 1); return; }
  lua_getfield(L, -1, "kb_legacy_popup");
  lua_remove(L, -2);   // drop the module table
  if (!lua_isfunction(L, -1)) { lua_pop(L, 1); return; }
  if (lua_pcall(L, 0, 0, 0) != LUA_OK) {
    SLog.printf("[KB] kb_legacy_popup error: %s\n", lua_tostring(L, -1));
    lua_pop(L, 1);
  }
}

// Dispatch the alt+mic emoji-popup shortcut into Lua (lib/emoji_popup
// .on_shortcut). Same deferral as dispatch_topbar_shortcut above.
// Touch-input mode trigger — the board's aux button (the Heltec IO key), the
// Shift+Alt chord on boards with a keyboard, or a tap on an on-screen MODE
// zone. All three land in lib/touchlayout.lua's mode manager, which cycles
// the shared mode and applies it to the running app.
static void dispatch_mode_button() {
  bool from_btn   = input_dev_aux_btn_take();
  bool from_chord = input_ui_take_touch_chord();
  bool from_zone  = input_zones_mode_toggle_take();
  if (!from_btn && !from_chord && !from_zone) return;
  if (!L) return;
  lua_getglobal(L, "require");
  lua_pushstring(L, "lib/touchlayout");
  if (lua_pcall(L, 1, 1, 0) != LUA_OK) { lua_pop(L, 1); return; }
  lua_getfield(L, -1, "on_mode_button");
  lua_remove(L, -2);   // drop the module table
  if (!lua_isfunction(L, -1)) { lua_pop(L, 1); return; }
  if (lua_pcall(L, 0, 0, 0) != LUA_OK) {
    SLog.printf("[touchlayout] on_mode_button error: %s\n", lua_tostring(L, -1));
    lua_pop(L, 1);
  }
}

// Alt + trackball click flipped the trackball's mode (input_ui.cpp): save the
// setting and show the new mode for as long as the touch-mode toast shows,
// with the same call lib/touchlayout.lua makes (utils.createNotification on
// the active screen).
static void dispatch_trackball_toggle() {
  if (!input_ui_take_trackball_toggle()) return;
  firmware_prefs_save();
  if (!L) return;
  static const char k_toast[] =
      "require('lib/utils').createNotification(require('lvgl').disp.get_scr_act(), ..., 1500)";
  if (luaL_loadstring(L, k_toast) != LUA_OK) {
    SLog.printf("[input] trackball toast error: %s\n", lua_tostring(L, -1));
    lua_pop(L, 1);
    return;
  }
  lua_pushstring(L, input_ui_trackball_mode_get() == TRACKBALL_CURSOR
                        ? "Trackball: Cursor" : "Trackball: Focus");
  if (lua_pcall(L, 1, 0, 0) != LUA_OK) {
    SLog.printf("[input] trackball toast error: %s\n", lua_tostring(L, -1));
    lua_pop(L, 1);
  }
}

// Screenshot: the _screenshot binding or a tap on a SHOT zone in controller
// mode. Runs here because it drives its own refresh — see the state block by
// disp_flush_cb. Blocking loop() for the write is deliberate and short (the
// PNG writer streams; there is no seconds-long encode to hide from the UI).
static void dispatch_screenshot() {
  bool from_zone = input_zones_shot_take();
  if (!s_shot_req && !from_zone) return;
  s_shot_req = true;          // a zone tap becomes a request like any other
  s_shot_done = false;

  if (!screenshot_begin()) {
    if (!s_shot_retrying) { s_shot_retrying = true; s_shot_first_try = millis(); }
    if (millis() - s_shot_first_try < SHOT_RETRY_MS) return;   // keep the request
    s_shot_req = false;
    s_shot_retrying = false;
    snprintf(s_shot_result, sizeof(s_shot_result), "%s",
             screenshot_busy() ? "previous capture still saving" : "low memory");
    s_shot_ok = false;
    s_shot_done = true;
    return;
  }
  s_shot_req = false;
  s_shot_retrying = false;

  // Hidden only for the capture refresh. The panel is not written during it,
  // so the button never visibly blinks. The cursor is left out the same way.
  bool hidden = false;
  if (s_shot_hide && !lv_obj_has_flag(s_shot_hide, LV_OBJ_FLAG_HIDDEN)) {
    lv_obj_add_flag(s_shot_hide, LV_OBJ_FLAG_HIDDEN);
    hidden = true;
  }
  lv_obj_t *cursor = input_ui_cursor_obj();
  bool cursor_hidden = false;
  if (cursor && !lv_obj_has_flag(cursor, LV_OBJ_FLAG_HIDDEN)) {
    lv_obj_add_flag(cursor, LV_OBJ_FLAG_HIDDEN);
    cursor_hidden = true;
  }

  lv_obj_t *scr = lv_screen_active();
  s_shot_armed = true;
  lv_obj_invalidate(scr);
  lv_refr_now(NULL);
  s_shot_armed = false;

  if (hidden && s_shot_hide) lv_obj_remove_flag(s_shot_hide, LV_OBJ_FLAG_HIDDEN);
  if (cursor_hidden) lv_obj_remove_flag(cursor, LV_OBJ_FLAG_HIDDEN);
  // The armed refresh left LVGL believing the panel holds pixels it never
  // received; invalidating again repaints it from the real tree on the next
  // lv_timer_handler.
  lv_obj_invalidate(scr);

  s_shot_ok = screenshot_finish_to_disk(s_shot_result, sizeof(s_shot_result));
  s_shot_done = true;
}

// On-screen keyboard (keyboardless boards): a textarea focus/tap queued the
// OSK in input_ui; open lib/osk.lua outside indev processing. Same pattern
// as the emoji popup below.
static void dispatch_osk() {
  if (!input_ui_take_osk()) return;
  if (!L) return;
  lua_getglobal(L, "require");
  lua_pushstring(L, "lib/osk");
  if (lua_pcall(L, 1, 1, 0) != LUA_OK) { lua_pop(L, 1); return; }
  lua_getfield(L, -1, "open");
  lua_remove(L, -2);   // drop the module table
  if (!lua_isfunction(L, -1)) { lua_pop(L, 1); return; }
  if (lua_pcall(L, 0, 0, 0) != LUA_OK) {
    SLog.printf("[osk] open error: %s\n", lua_tostring(L, -1));
    lua_pop(L, 1);
  }
}

static void dispatch_emoji_popup() {
  if (!input_ui_take_emoji_popup()) return;
  if (!L) return;
  lua_getglobal(L, "require");
  lua_pushstring(L, "lib/emoji_popup");
  if (lua_pcall(L, 1, 1, 0) != LUA_OK) { lua_pop(L, 1); return; }
  lua_getfield(L, -1, "on_shortcut");
  lua_remove(L, -2);   // drop the module table
  if (!lua_isfunction(L, -1)) { lua_pop(L, 1); return; }
  if (lua_pcall(L, 0, 0, 0) != LUA_OK) {
    SLog.printf("[emoji_popup] on_shortcut error: %s\n", lua_tostring(L, -1));
    lua_pop(L, 1);
  }
}

// ── Power off ──────────────────────────────────────────────────────────────
// Device-neutral teardown, then the board backend parks its rails and sleeps
// (power_dev_shutdown never returns; the board's button reboots it). Runs
// from the top of loop() via s_poweroff_request — see the _system_poweroff
// binding.
static void system_shutdown() {
  SLog.println("[POWER] shutting down");
  // Saves, mesh task paused (no dispatcher tick runs when the radio sleeps
  // below), card unmounted.
  meshpunk_persist_and_quiesce("power off");
  // Last registered first: (T-Display P4) the keyboard radios, whose stopped
  // hooks put their chips to sleep, then Bluetooth, then WiFi (its stop
  // turns the radio off).
  proto_slot_stop_all_live();
  ethernet_end();   // PHY in reset; GPIO35 is the BOOT button again for the off-wake arm
  // Standby first. A chip that "none" or a standby left asleep is woken: a
  // command sent to a sleeping chip is not executed (it wakes on the frame's
  // NSS fall and takes commands once BUSY is low, SX1261/2 datasheet 8.2.2,
  // 13.1.1). A receiving chip leaves RX: the SX1262 takes SetSleep only in
  // STDBY_RC or STDBY_XOSC (13.1.1).
  MESH_LOCK();
  radio_hal_standby();
  radio_driver.powerOff();   // the chip -> sleep (SPI-locked inside)
  MESH_UNLOCK();
  input_dev_shutdown_prepare();   // kbd backlight off; T-Deck: GT911 sleep
  gps_dev_power_down();           // T-Deck: CFG-SLEEP (always-on rail); Heltec: no-op
  display_dev_fill_black();
  display_dev_sleep(true);
  display_dev_brightness(0);
  SLog.printf("[POWER] powering off (wake: GPIO%d)\n", (int)PIN_BOOT_BTN);
  delay(20);   // let the serial line drain
  power_dev_shutdown();   // never returns
}

// ── Battery limits (power/battery.h) ────────────────────────────────────────

// lib/battery_notice's show(text[, ms]), or hide() with no text.
static void battery_notice(const char* text, int ms) {
  if (!L) return;
  lua_getglobal(L, "require");
  lua_pushstring(L, "lib/battery_notice");
  if (lua_pcall(L, 1, 1, 0) != LUA_OK) {
    SLog.printf("[BATT] lib/battery_notice: %s\n", lua_tostring(L, -1));
    lua_pop(L, 1);
    return;
  }
  lua_getfield(L, -1, text ? "show" : "hide");
  lua_remove(L, -2);   // drop the module table
  int n = 0;
  if (text) {
    lua_pushstring(L, text);
    n = 1;
    if (ms > 0) { lua_pushinteger(L, ms); n = 2; }
  }
  if (lua_pcall(L, n, 0, 0) != LUA_OK) {
    SLog.printf("[BATT] battery_notice: %s\n", lua_tostring(L, -1));
    lua_pop(L, 1);
  }
}

// The battery's reading and limits each loop pass: the warning's toast, the
// countdown's notice once a second, and the power off when the countdown
// runs out. A USB drive or link session owns the hardware (the power menu's
// power off is refused then): the power off waits for it to end.
static void dispatch_battery() {
  static uint32_t shown_s = 0;      // the countdown second on screen (0: none)
  static bool     waiting = false;  // the power off waits for a session
  battery_tick();
  if (power_dev_cable_level_unsaved()) firmware_prefs_save();
  if (!L) return;
  const int pct = battery_pct();
  if (battery_take_warning()) {
    char t[40];
    snprintf(t, sizeof(t), "Battery low: %d%%", pct);
    battery_notice(t, 6000);
  }
  switch (battery_state()) {
    case BATT_COUNTDOWN: {
      const uint32_t s = (battery_countdown_left_ms() + 999) / 1000;
      if (s != shown_s) {
        shown_s = s;
        char t[80];
        snprintf(t, sizeof(t), "Battery %d%%: powering off in %u s. Plug in to cancel.",
                 pct, (unsigned)s);
        battery_notice(t, 0);
      }
      break;
    }
    case BATT_EMPTY:
      if (usbdrive_active() || mesh_task_paused) {
        if (!waiting) {
          waiting = true;
          battery_notice("Battery empty: powering off when the USB drive or link session ends.", 0);
          SLog.println("[BATT] power off waits for the USB drive or link session");
        }
        break;
      }
      battery_notice("Battery empty: powering off", 0);
      lv_refr_now(NULL);
      SLog.printf("[BATT] power off at %d%% (%u mV)\n", pct, (unsigned)battery_mv());
      system_shutdown();   // never returns
      break;
    default:
      if (shown_s || waiting) {   // the countdown ended (charging)
        shown_s = 0;
        waiting = false;
        battery_notice(nullptr, 0);
      }
      break;
  }
}

// ── Standby: screen off, mesh alive, wake on notification or button ────────
// Manual light-sleep loop. Lua/LVGL stay frozen in RAM (no teardown); the
// mesh task keeps running in the awake windows between sleeps, so the node
// still ACKs and syncs. Wakes fully when notify classifies an RX as alert-
// worthy (notify_standby_* — the same per-channel/DM gates as the melody),
// or when GPIO0 (trackball click / USER) is pressed. Runs from the top of
// loop() via s_standby_request.
// Chip-armed-in-RX: every protocol drives the chip through the HAL's raw ops,
// so its tracking answers for all of them. DIO1 goes HIGH at RX-done (where
// DIO1 is a GPIO, already at a valid header: radio_chip_sx126x.cpp) and
// stays HIGH until the packet is read — the level wake below is
// protocol-free.
static bool standby_radio_in_rx() {
  return radio_hal_in_recv();
}

// Under the no-radio protocol, and under a protocol that asked for no receive
// through a standby (radio_hal_standby_rx() false), there is no RX state to
// wait for and no DIO1 to arm — standby sleeps on the button + timer wakes
// alone. standby_run() reads it once, as the standby begins.
static bool standby_no_radio() {
  return strcmp(proto_slot_active(lora_slot()), "none") == 0 || !radio_hal_standby_rx();
}

static void standby_run() {
  SLog.printf("[POWER] standby: wake on notification or GPIO%d\n", (int)PIN_BOOT_BTN);
  // Messages waiting in the SD wear-protection queue are written now; the
  // mesh task keeps writing on its own schedule during standby.
  mstore::wear_flush_all();
  // Breadcrumb for the next boot: a crash anywhere in standby is invisible
  // (USB-CDC is dead in light sleep) — this file surviving into the next boot
  // says "died during standby", paired with that boot's reset-reason line.
  {
    File bc = LittleFS.open("/standby_bc", "w", true);
    if (bc) { bc.printf("%lu", (unsigned long)millis()); bc.close(); }
  }
  uint32_t t0 = millis();

  // REQUIRED before the loop freezes: the tap that chose Standby deleted the
  // drop-down from inside its own event handler, and that interaction's
  // indev/render work is still pending when the request flag lands here one
  // tick later. Light-sleeping on top of that pending work hangs
  // esp_light_sleep_start — LVGL must be pumped to completion first.
  for (int i = 0; i < 3; i++) { lv_timer_handler(); delay(25); }

  notify_standby_defer(true);   // alerts are recorded, replayed on exit
  // Lua sockets close before the radios drop (TLS close_notify still has a
  // link); apps see reason "standby" and reconnect after wake.
  lua_net_close_all("standby");
  // Every running live protocol slot stops, last registered first: (T-Display
  // P4) the keyboard radios, whose stopped hooks put their chips to sleep,
  // then Bluetooth, then WiFi, whose stop turns the radio off; the engine
  // remembers which ran for
  // proto_slot_standby_leave() below.
  proto_slot_standby_enter();
  // The LoRa slot is not live, so its protocol keeps running. Once, with
  // the mesh lock held: whether its chip receives through the sleeps is
  // read (a change made during the standby counts from the next one), the
  // protocol's prepare_sleep runs (lora_proto_abi.h), and a protocol that
  // asked for no receive has its chip put to sleep, from standby (the
  // SX1262 takes SetSleep only in STDBY_RC or STDBY_XOSC: SX1261/2
  // datasheet 13.1.1). Under "none" the chip is not touched: none's
  // start() sleeps it.
  const LoraProtoOps* const lora_ops = lora_slot_ops();
  MESH_LOCK();
  const bool no_radio = standby_no_radio();
  const bool lora_none = strcmp(proto_slot_active(lora_slot()), "none") == 0;
  if (lora_ops->prepare_sleep) lora_ops->prepare_sleep();
  if (no_radio && !lora_none) {
    if (!radio_hal_standby()) {
      SLog.println("[POWER] standby: LoRa chip not put to sleep (radio standby failed)");
    } else if (!radio_hal_sleep()) {
      SLog.println("[POWER] standby: LoRa chip not put to sleep (radio sleep failed)");
    } else {
      SLog.println("[POWER] standby: LoRa chip asleep (the protocol asked for no receive)");
    }
  }
  MESH_UNLOCK();
  // A mic session in progress ends: its I2S DMA cannot run across the
  // light-sleep freezes. A loaded plugin and push-to-talk stay as they are;
  // the plugin's worker is frozen with every other task while the device
  // sleeps.
  mic_lua_close_session("standby");
  mic_capture_standby(true);    // a held microphone's hardware is down for the sleep
  cam_lua_standby(true);        // a camera session's hardware too; the session and its pictures stay
  // Ethernet does not run through light sleep, and its TXD1 pad is the wake
  // button: down before the pin is armed, up again after the wake.
  bool eth_was_on = ethernet_started();
  if (eth_was_on) ethernet_end();
  // Halt the I2S DMA + sound task (the ELF-takeover seam) — no peripheral
  // DMA runs across the light-sleep freezes, and any playing music stops
  // cleanly instead of stuttering through the drain windows. The deferred
  // alert replays after sound_resume() on exit.
  sound_suspend();

  display_dev_brightness(0);
  screen_timed_out = true;
  lv_anim_hold(true);
  input_dev_kbd_backlight(0);
  kbd_timed_out = true;
  display_dev_sleep(true);      // the restore below repaints the UI on wake
  power_dev_standby_enter();    // Heltec: GNSS rail off; T-Display P4: touch reset, audio power off

  // Keep the wake pins' runtime input config through light sleep instead of
  // letting the pads switch to their sleep configuration at entry. DIO1 is a
  // GPIO where PIN_LORA_DIO1 >= 0; the T-Display P4 reads it through its
  // expander (power_dev_standby_arm).
  if (PIN_LORA_DIO1 >= 0) gpio_sleep_sel_dis((gpio_num_t)PIN_LORA_DIO1);
  gpio_sleep_sel_dis((gpio_num_t)PIN_BOOT_BTN);
  // The ext0 wake below switches GPIO0 to its RTC function during sleep,
  // where the digital INPUT_PULLUP doesn't apply — enable the RTC-domain
  // pull (the shutdown recipe) so the pad can't float LOW and insta-wake.
  // The P4's BOOT pad (GPIO35) is not an RTC pad.
  if (rtc_gpio_is_valid_gpio((gpio_num_t)PIN_BOOT_BTN)) {
    rtc_gpio_pullup_en((gpio_num_t)PIN_BOOT_BTN);
    rtc_gpio_pulldown_dis((gpio_num_t)PIN_BOOT_BTN);
  }
  // Keep the RTC peripherals powered through light sleep — the wake logic
  // depends on them.
  esp_sleep_pd_config(ESP_PD_DOMAIN_RTC_PERIPH, ESP_PD_OPTION_ON);
  // Hand GPIO0 over to wake duty: its click ISR is detached for the whole
  // standby; the drain windows read the pin level directly instead.
  input_dev_wake_pin_release();
  input_dev_standby(true);      // T-Deck, Wio L2: touch controller asleep; T-Display P4: keyboard LEDs off
  gps_dev_power_down();         // T-Deck: CFG-SLEEP (always-on rail); Heltec: no-op

  // A press is visible two ways: the wake-status/level right after a sleep,
  // and the click ISR counter during the awake drain windows. Clear stale
  // counts so the entry tap can't instantly bounce us back out.
  trackball_up = trackball_down = trackball_left = trackball_right = 0;
  trackball_click = 0;
  nav_step_up = 0;
  nav_step_down = 0;
  nav_step_left = 0;
  nav_step_right = 0;
  nav_step_click = 0;
  kbd_step_up = 0;
  kbd_step_down = 0;
  kbd_step_left = 0;
  kbd_step_right = 0;
  input_pointer_take(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);   // mice: motion + clicks


  uint32_t hb_last = millis();   // heartbeat pacing (first glow after one interval)
  // Wake causes for the end-of-standby line: gpio (DIO1 / the board's radio
  // line / the button), timer, any other source, and rounds that skipped the
  // sleep because a packet was already signalled.
  uint32_t n_gpio = 0, n_timer = 0, n_other = 0, n_skip = 0;

  bool user_wake = false;
  while (true) {
    // An alert can fire before the first sleep (packet during the entry
    // window) — never sleep past one.
    if (notify_standby_alert_pending()) break;
    // The battery at its power-off level ends standby: loop() then counts
    // down and powers off (power/battery.h). Read at each wake (the 15 s
    // timer wake bounds the gap).
    battery_tick();
    if (battery_state() >= BATT_COUNTDOWN) {
      SLog.println("[POWER] standby ends: battery at its power-off level");
      break;
    }
    // Quiesce the mesh before freezing the chip: holding MESH_LOCK means the
    // dispatcher's current tick has COMPLETED — Core 1 is never frozen
    // mid-SPI, mid-TX-start or mid-persist, and the RX-mode check below
    // cannot be raced by a new TX between check and sleep. The mesh task
    // resumes at MESH_UNLOCK to drain whatever woke us.
    MESH_LOCK();
    bool slept = false;
    bool arm_dio1 = !no_radio;
    if (!arm_dio1 || standby_radio_in_rx()) {
      // Level wakes: DIO1 idles LOW and goes HIGH for a packet (from its
      // valid header where DIO1 is a GPIO, so a packet still arriving
      // re-wakes at once until its RX-done is read); GPIO0 idles HIGH (its
      // pull survives light sleep) and reads LOW pressed.
      // The timer is a safety net: if the DIO1 level wake ever fails to
      // fire, the next timer wake polls the radio's IRQ register instead,
      // bounding notification latency at ~15s.
      //
      // STORM GUARD: DIO1's interrupt-enable must be OFF while its type is
      // level-HIGH. A packet holds DIO1 HIGH until the mesh task services
      // the radio over SPI; with the interrupt enabled, the unmask at sleep
      // exit fires a level ISR whose handler never clears the SOURCE — an
      // infinite gpio_intr_service loop that trips the interrupt watchdog
      // and that panic's CPU-only reset preserves the armed state, so the
      // device boot-loops on the stale asserted status. The gpio WAKE logic
      // works with the interrupt disabled. (GPIO0's ISR is already detached
      // for the whole standby.)
      bool dio1_gpio = arm_dio1 && PIN_LORA_DIO1 >= 0;
      if (dio1_gpio) {
        gpio_intr_disable((gpio_num_t)PIN_LORA_DIO1);
        gpio_wakeup_enable((gpio_num_t)PIN_LORA_DIO1, GPIO_INTR_HIGH_LEVEL);
      }
      gpio_wakeup_enable((gpio_num_t)PIN_BOOT_BTN,  GPIO_INTR_LOW_LEVEL);
      esp_sleep_enable_gpio_wakeup();
      // The button additionally wakes through ext0 — the RTC-domain path the
      // shutdown wake already proved on this exact pin. DIO1 (GPIO45) is not
      // an RTC pad, so it can only use the digital gpio wake + the timer net.
      // Only where the chip has EXT0 (soc_caps SOC_PM_SUPPORT_EXT0_WAKEUP; the
      // P4 has EXT1 only).
#if defined(SOC_PM_SUPPORT_EXT0_WAKEUP)
      esp_sleep_enable_ext0_wakeup((gpio_num_t)PIN_BOOT_BTN, 0);
#endif
      esp_sleep_enable_timer_wakeup(15ULL * 1000000ULL);
      // The board's own wake lines (power_dev.h). false = a received packet
      // is already signalled: this round drains it instead of sleeping.
      slept = power_dev_standby_arm(arm_dio1);
      if (slept) {
        esp_light_sleep_start();
        esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
        if (cause == ESP_SLEEP_WAKEUP_GPIO)       n_gpio++;
        else if (cause == ESP_SLEEP_WAKEUP_TIMER) n_timer++;
        else                                      n_other++;
      } else {
        n_skip++;
      }
      power_dev_standby_disarm(arm_dio1);
      if (dio1_gpio) {
        gpio_wakeup_disable((gpio_num_t)PIN_LORA_DIO1);
      }
      gpio_wakeup_disable((gpio_num_t)PIN_BOOT_BTN);
      if (dio1_gpio) {
        // Restore RadioLib's edge semantics before re-enabling: POSEDGE on an
        // already-high line does not fire, and a packet latched during the
        // sleep is picked up by the IRQ-register fallback armed below.
        gpio_set_intr_type((gpio_num_t)PIN_LORA_DIO1, GPIO_INTR_POSEDGE);
        gpio_intr_enable((gpio_num_t)PIN_LORA_DIO1);
      }
    }
    MESH_UNLOCK();
    if (slept) {

      // A press outlasts the microseconds from wake to this read, so the
      // live level identifies a button wake. (esp_sleep_get_gpio_wakeup_
      // status() is C-series-only — not available on the S3.)
      if (digitalRead(PIN_BOOT_BTN) == LOW) {
        user_wake = true;
        break;
      }
      // A packet latched during the sleep needs nothing special: every protocol
      // polls the chip's IRQ register each mesh tick, so the next recvRaw
      // finds it — the light-sleep missed-edge problem was an ISR-era thing.
    }
    // Drain window: the mesh task pulls the packet, ACKs, and classifies.
    // Heartbeat: a periodic aliveness glow, decoupled from the wake rate —
    // it rides existing drain windows (never creates a wake of its own) and
    // lights at most once per standby_heartbeat_secs. The 15s timer wake
    // bounds how far past due it can run (device setting; no kbd = no-op).
    bool hb_glow = standby_heartbeat &&
                   (millis() - hb_last >= (uint32_t)standby_heartbeat_secs * 1000UL);
    if (hb_glow) { input_dev_kbd_backlight(40); hb_last = millis(); }
    uint32_t drain_start = millis();
    while (millis() - drain_start < 400) {
      if (notify_standby_alert_pending()) break;
      if (trackball_click > 0 || digitalRead(PIN_BOOT_BTN) == LOW) { user_wake = true; break; }
      delay(10);
    }
    if (hb_glow) input_dev_kbd_backlight(0);
    if (user_wake || notify_standby_alert_pending()) break;
    // Not alert-worthy (advert / foreign traffic / ACK): back to sleep. If
    // the radio is mid-TX, loop without sleeping until it returns to RX
    // (no-radio boots have no TX to wait out).
    if (arm_dio1 && !standby_radio_in_rx()) delay(20);
  }

  // ── Restore ──
  // Clean exit: the standby breadcrumb only survives into the next boot when
  // this point is never reached.
  LittleFS.remove("/standby_bc");
  // gpio_wakeup_enable/disable rewrote these pins' interrupt TYPE, which
  // kills RadioLib's DIO1 RX-done edge ISR and the GPIO0 click ISR for good
  // — restore both (the registered handlers themselves were untouched).
  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);
#if defined(SOC_PM_SUPPORT_EXT0_WAKEUP) || defined(SOC_PM_SUPPORT_EXT_WAKEUP)
  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_EXT0);
#endif
  if (PIN_LORA_DIO1 >= 0) {
    gpio_set_intr_type((gpio_num_t)PIN_LORA_DIO1, GPIO_INTR_POSEDGE);
    gpio_intr_enable((gpio_num_t)PIN_LORA_DIO1);
  }
  input_dev_wake_pin_restore();   // re-attach the GPIO0 click ISR (edge config included)
  input_dev_standby(false);       // the touch controller awake again, the keyboard LEDs back
  power_dev_standby_exit();     // Heltec: GNSS rail back on; T-Display P4: audio power, touch
  display_dev_sleep(false);
  // Not every panel keeps its frame memory through sleep (display_dev.h):
  // repaint the whole UI. It is rendered here, before the backlight comes on
  // and before the restores below (the T-Display P4's WiFi restart
  // re-initialises its C6 co-processor and blocks for about 2.5 s).
  lv_obj_invalidate(lv_screen_active());
  lv_refr_now(NULL);
  // Full backlight re-init, not the incremental path: after minutes held in
  // shutdown the pulse chip's state cannot be trusted to match the driver's
  // tracking, and a mismatch leaves the screen black with no self-heal.
  display_dev_backlight_reset(display_brightness);
  wake_activity();              // backlights + inactivity timers
  trackball_up = trackball_down = trackball_left = trackball_right = 0;
  nav_step_up = 0;
  nav_step_down = 0;
  nav_step_left = 0;
  nav_step_right = 0;
  nav_step_click = 0;
  kbd_step_up = 0;
  kbd_step_down = 0;
  kbd_step_left = 0;
  kbd_step_right = 0;
  input_pointer_take(nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);   // mice: motion + clicks
  // The wake press must not click whatever was focused: the click ISR
  // re-attached above is live while that press can still be held
  // (input_ui.h).
  input_ui_ignore_click_until_release();
  if (eth_was_on) ethernet_begin();
  // The LoRa protocol's note_wake, with the mesh lock held. A chip put to
  // sleep as the standby began stays asleep: the protocol's radio_standby()
  // or radio_start_receive() wakes it.
  MESH_LOCK();
  if (lora_ops->note_wake) lora_ops->note_wake();
  MESH_UNLOCK();
  // The slots proto_slot_standby_enter() stopped: WiFi (a radio the station
  // had parked before the standby stays parked), then Bluetooth, then
  // (T-Display P4) the keyboard radios.
  proto_slot_standby_leave();
  gps_dev_wake();               // T-Deck: RXD activity wake; Heltec: no-op
  gps_notify_wake();            // fresh GPS sync cycle
  sound_resume();               // I2S back before the deferred alert replays
  mic_capture_standby(false);   // and a held microphone's hardware
  cam_lua_standby(false);       // and a camera session's
  notify_standby_defer(false);
  if (notify_standby_take_alert()) notify_message_alert();
  SLog.printf("[POWER] standby end (%s) after %lus; wakes: gpio %lu, timer %lu, other %lu; sleeps skipped %lu\n",
              user_wake ? "button" : "notification",
              (unsigned long)((millis() - t0) / 1000UL),
              (unsigned long)n_gpio, (unsigned long)n_timer,
              (unsigned long)n_other, (unsigned long)n_skip);
}

// The card on the screen while a LoRa protocol switch runs (loop()): black,
// covering the screen, on LVGL's top layer (the session's screens are gone
// with the session), drawn at once; the caller deletes it. The built-in
// font: the theme's fonts are released with the session.
static lv_obj_t* switch_card_show() {
  lv_obj_t* card = lv_obj_create(lv_layer_top());
  lv_obj_remove_style_all(card);
  lv_obj_set_size(card, LV_PCT(100), LV_PCT(100));
  lv_obj_set_style_bg_color(card, lv_color_black(), 0);
  lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
  lv_obj_t* label = lv_label_create(card);
  lv_obj_set_style_text_font(label, &lv_font_montserrat_14, 0);
  lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_set_style_text_color(label, lv_color_white(), 0);
  lv_label_set_text(label, "Switching LoRa protocol...");
  lv_obj_center(label);
  lv_refr_now(NULL);
  return card;
}

void loop() {
  // Core 0 (UI domain) — LVGL + Lua + input. The mesh dispatcher runs on
  // Core 1 via mesh_task (see meshpunk_tasks.cpp).

  // Deferred ELF launch: a Lua game called _launch_elf (which only stashed the
  // request — Lua can't close itself from its own C stack). Tear Lua all the way
  // down so the fragmented Lua heap is freed and the module gets a clean
  // contiguous PSRAM block, run the module to completion (this blocks the loop),
  // then recreate Lua + the launcher. The user lands on the launcher home.
  if (elf_host_pending_take()) {
    mstore::wear_flush_all();   // waiting messages are on the card before the module runs
    luaTearDown();              // frees Lua + its arena (logs [lua_arena] freed)
    elf_host_run_pending();     // runs the module to completion (elf_host logs PSRAM)
    luaBringUp();               // recreate Lua + arena + launcher (logs [lua_arena])
    return;   // skip the rest of this tick; the fresh launcher runs next tick
  }

  // A LoRa protocol switch _proto_set accepted (proto_slot.h,
  // proto_slot_switch_run): run with the Lua session down, as the module run
  // above. Every open app closes with the session; the new session's
  // launcher takes the result with _proto_switch_take(). A USB drive or link
  // session that began after the request leaves it unrun.
  if (proto_slot_switch_pending()) {
    if (usbdrive_active() || mesh_task_paused) {
      proto_slot_switch_drop("busy: USB drive or link session");
      return;
    }
    mstore::wear_flush_all();
    luaTearDown();
    lv_obj_t* card = switch_card_show();
    const uint32_t t0 = millis();
    if (proto_slot_switch_run()) {
      firmware_prefs_save();
      SLog.printf("[PROTO] lora slot: saved choice '%s'\n", proto_slot_saved(lora_slot()));
    }
    SLog.printf("[PROTO] switch took %u ms with the session down\n", (unsigned)(millis() - t0));
    lv_obj_delete(card);
    luaBringUp();
    return;
  }

  // Power menu actions, deferred here from their Lua bindings so they run on
  // a clean stack after the farewell painted (see system_shutdown/standby_run).
  if (s_poweroff_request) {
    s_poweroff_request = false;
    system_shutdown();   // never returns
  }
  if (s_standby_request) {
    s_standby_request = false;
    standby_run();       // blocks here until woken
    return;   // fresh tick for the restored UI
  }

  // A first reader of the screen copy (display/screen_out.h) needs the whole
  // picture: the panels of the S3 boards cannot be read back, so the next
  // refresh draws every pixel again.
  if (screen_out_repaint_take()) lv_obj_invalidate(lv_screen_active());

  // Handle LVGL tasks
  lv_timer_handler();

#if defined(BOARD_TDISPLAY_P4)
  // The keyboard unplugged or plugged in since the last pass: its radio
  // chips and their slots follow (radio/kbd_slots_tdisplay_p4.h). Here, on
  // the task that runs Lua and outside every Lua call, a slot may unload its
  // protocol module.
  if (L) kbd_slots_dock_sync();
#endif

  // Audio file decode (ESP32-audioI2S) now runs on Core 1 inside sound_task —
  // moved off this loop so a heavy MP3/FLAC decode can't stutter LVGL/Lua.
  // See sound.cpp: the s_audio->isRunning() branch pumps audio->loop() there.

  // GPS one-shot time sync runs on Core 1 (gps_task). Nothing to do here.

  // The running protocols' Core-0 Lua pumps (each one's own RX-event drain;
  // the WiFi station's bounded connect rounds, rate-limited to 4 Hz), in slot
  // registration order. lua_State is single-threaded — always touched from
  // Core 0.
  if (L) proto_slot_lua_tick_all(L);

  // The Bluetooth bond labels file: read the first time, written when a
  // line changed (ble_transport.h).
  ble_transport_tick();

  // Mic-key notifications shortcut (flag set by the keyboard reader).
  dispatch_topbar_shortcut();

  // Alt+mic emoji search popup (same flag pattern).
  dispatch_emoji_popup();

  // On-screen keyboard open request (keyboardless boards; same flag pattern).
  dispatch_osk();

  // Input-mode button (IO key / MODE zone tap; same flag pattern).
  dispatch_mode_button();

  // Alt + trackball click: the trackball's mode (same flag pattern).
  dispatch_trackball_toggle();

  // Screenshot request (Tools/Screenshot's button, or a SHOT zone tap).
  dispatch_screenshot();

  // Alt+backspace home chord (same flag pattern).
  dispatch_home_shortcut();

  // Battery limits: the reading, the warning, the countdown, the power off.
  dispatch_battery();

  // Back: Esc, or Shift+Backspace on the board's keyboard (same flag pattern).
  dispatch_back();

  // Old-keyboard-firmware auto-switch (flag set by the keyboard reader).
  dispatch_kb_legacy_autoswitch();

  // USB drive mode watchdog: force-stops a session when the Tools/"USB
  // Drive" app stops pinging (any teardown path). Cheap no-op when idle.
  usbdrive_tick();

  // Incremental message/routing retention sweep (flagged on a new-day record or
  // at boot). One file per iteration; cheap no-op when nothing is due.
  mstore::prune_step(host_rtc ? host_rtc->getCurrentTime() : 0);

  // ── Inactivity timeouts ─────────────────────────────────────────────────
  if (screen_timeout_secs > 0 && !screen_timed_out && !screen_hold_any()) {
    if (millis() - last_activity_ms > (uint32_t)screen_timeout_secs * 1000UL) {
      display_dev_brightness(0);
      screen_timed_out = true;
      lv_anim_hold(true);   // LVGL's animations stand still while the screen is dark
    }
  }
  if (kbd_timeout_secs > 0 && !kbd_timed_out) {
    if (millis() - last_activity_ms > (uint32_t)kbd_timeout_secs * 1000UL) {
      input_dev_kbd_backlight(0);
      kbd_timed_out = true;
    }
  }

  // Auto standby: enter the low-power state after the configured idle time,
  // on the same activity clock as the timeouts above. The standby binding's
  // guards apply here too (never while a USB drive or link session owns the
  // hardware), and it waits while a microphone session runs: standby closes
  // the session, and a recording longer than the idle time sees no input.
  // It also waits while a plugin holds it off (plugin/plugin_abi.h hold).
  // wake_activity() at standby exit resets the idle clock, so the next idle
  // period re-arms naturally.
  if (auto_standby && auto_standby_mins > 0 && !s_standby_request &&
      !usbdrive_active() && !mesh_task_paused && !mic_capture_running() && !screen_hold_any() &&
      !plugin_standby_held() &&
      millis() - last_activity_ms > (uint32_t)auto_standby_mins * 60000UL) {
    SLog.println("[POWER] auto standby (idle timeout)");
    s_standby_request = true;
  }

  // One tick (1 ms: CONFIG_FREERTOS_HZ=1000 on every build) off the CPU so
  // this core's idle task runs: it feeds the task watchdog (the idle tasks
  // are its subscribers) and halts the core until the next interrupt.
  // Nothing else in this function blocks on its own.
  vTaskDelay(1);
}
