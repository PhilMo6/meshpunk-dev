// meshpunk_main.h — what main.cpp provides to the firmware's other files.
// main.cpp includes this header too, so the compiler checks each
// declaration against its definition. The locks, the clock authority
// (meshpunk_set_clock) and the Core 1 tasks are in meshpunk_sync.h; the
// input layer's hooks in input/input_ui.h.
#pragma once

#include <stdbool.h>
#include <stdint.h>

class Ticker;             // Arduino <Ticker.h>
class VolatileRTCClock;   // MeshCore helpers/ArduinoHelpers.h

// ── Storage ─────────────────────────────────────────────────────────────────
// The SD card is mounted (set by meshpunk_sd_mount()).
extern bool sd_mounted;
// The settings file's use_sd: while it is true, mesh data is stored on the
// SD card and the card copies of the settings and of the saved WiFi
// networks are written.
extern bool use_sd_pref;
// Mounts (or remounts) the SD card and sets sd_mounted; called at boot and
// by USB drive mode's stop path after the PC releases the card.
bool meshpunk_sd_mount();
// The partition label LittleFS mounted under ("assets"; "spiffs" on a
// partition table that predates the rename). Size queries go by this label
// (mp_littlefs_df, meshpunk_fs.h).
extern const char* g_lfs_mount_label;

// ── Restart and power-off ───────────────────────────────────────────────────
// Before a planned restart or power-off: every protocol's lazy saves and the
// store's waiting records reach the card, the mesh task stops and the card
// is unmounted. `why` goes to the console.
void meshpunk_persist_and_quiesce(const char* why);

// ── Clock ───────────────────────────────────────────────────────────────────
// The device clock (the host's clock authority); nullptr until setup()
// creates it.
extern VolatileRTCClock* host_rtc;
// The device clock's time in epoch seconds, 0 before host_rtc exists.
uint32_t firmware_rtc_epoch();
// The effective offset from UTC in minutes (time zone and DST settings).
int32_t firmware_tz_offset_minutes();

// ── GPS time sync (driven by gps_task on Core 1, meshpunk_tasks.cpp) ─────────
void gps_sync_poll();
bool gps_sync_is_done();
// Resets the GPS state and reopens the serial port for a fresh sync cycle;
// `manual` picks the longer location-hunt budget (boot and user-triggered
// syncs).
void gps_sync_restart(bool manual);
// The wait before the next cycle, from this cycle's outcome.
uint32_t gps_next_cycle_delay_ms();

// ── Settings other files read live ──────────────────────────────────────────
// For notify.cpp, whose alert runs on the mesh task.
bool    firmware_notify_kbd_enabled();
bool    firmware_notify_sound_enabled();
uint8_t firmware_kbd_brightness();
bool    firmware_kbd_timed_out();
// The board's battery reading in millivolts (LoraHostApi batt_mv).
uint16_t firmware_batt_mv();
// The firmware's settings told to the LoRa protocol through its set_config,
// before and after each of its start() calls (the LoRa row's hooks,
// lora_slot.cpp).
void lora_forward_before_start(void);
void lora_forward_after_start(void);

// ── Lua memory counters (written on Core 0, read on Core 1 for the [HEAP] line) ──
// Lua allocations that missed the arena, cumulative since boot.
extern volatile uint32_t g_lua_arena_spill_count;
// Bytes Lua holds (arena + spilled) and the free bytes inside the arena.
extern volatile uint32_t g_lua_heap_bytes;
extern volatile uint32_t g_lua_arena_free_bytes;

// ── Display and activity ────────────────────────────────────────────────────
// The LVGL tick source; a native module run detaches and re-attaches it.
extern Ticker lvgl_ticker;
// Resets the inactivity timer and restores the backlights (after a native
// module exits).
void wake_activity();
