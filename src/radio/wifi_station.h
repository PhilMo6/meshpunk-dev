#pragma once

#include "proto_abi.h"

// ── The WiFi station ────────────────────────────────────────────────────────
// The WiFi slot's built-in protocol "station" (wifi_station.cpp): the saved
// networks, the auto-connect rounds and the _wifi_* control and status
// bindings. It reaches the WiFi driver only through the seam
// (wifi_radio.h). Every function here runs on the loop task (Core 0).

struct lua_State;

// ── Entry points ────────────────────────────────────────────────────────────

// The built-in protocol's table, listed in the WiFi slot's row
// (wifi_slot.cpp). id "station"; init, loop, flush, lua_open and lua_close
// are NULL. start: the radio on (station mode) and a connect round; on a
// come-back after a standby or a launch pause
// (proto_slot_resuming(wifi_slot())) a radio that was off at the stop stays
// off and no round starts; start returns true. stop: the round machine's
// state reset, a disconnect, the radio off. lua_tick: the auto-connect tick
// (rate-limited to 4 Hz).
extern const ProtoOps wifi_station_ops;

// Boot pieces that run whatever the slot holds: the saved-network list is
// loaded from WIFI_CREDS_FILE, and wifi_radio_boot() applies the driver
// defaults and registers the event hook. Once, from setup(), after the SD
// card block (which imports WIFI_CREDS_FILE from the card) and before the
// WiFi slot is started.
void wifi_station_boot(void);

// Registers the station's firmware bindings in a Lua state: _wifi_connect,
// _wifi_status, _wifi_disconnect, _wifi_scan_start, _wifi_scan_results,
// _wifi_get_saved_creds, _wifi_save_creds, _wifi_clear_creds,
// _wifi_forget_cred, _wifi_connect_saved, _wifi_auto_connect. Called at
// every Lua bring-up, from setupLuaVGL() in main.cpp.
void wifi_station_lua_register(struct lua_State* L);

// The saved networks: alternating ssid / password lines on the internal
// drive, and the copy on the SD card (written when the card is mounted and
// the user keeps settings on it). setup()'s SD card block imports the copy
// when the internal file is missing and backs the internal file up when the
// card has no copy.
#define WIFI_CREDS_FILE    "/wifi_creds"
#define WIFI_CREDS_SD_FILE "/meshpunk/wifi_creds"

// ── What the station uses from main.cpp (defined there) ─────────────────────

// The settings file's use_sd: the card copy of the saved networks is written
// and removed only while it is true.
extern bool use_sd_pref;
// The SD card mounted at boot.
extern bool sd_mounted;
// Releases the SPI lock sd_spi_take() (meshpunk_sync.h) took.
void sd_spi_release();
