#pragma once

// ─── Meshpunk firmware version identities (single bump site) ────────────────
//
// MESHPUNK_FW_API: monotonic integer describing the contract installable apps
// can depend on (Lua bindings, ELF host_exports, firmware-side behaviors like
// the Alt+Backspace exit chord). Registered at Lua boot as the _FW_API global
// (with MESHPUNK_FW_VERSION as _FW_VERSION for display); the App Library
// refuses catalog entries whose min_fw exceeds it. Firmware that predates the
// global reads as 0 on the Lua side, so every gated entry blocks there — the
// safe default. Bump this whenever a release adds/changes anything a store
// app could require.
// Bump at most ONCE per release cycle: check the level the latest release
// tag shipped (`git show <latest-tag>:src/version.h`) — if the current level
// hasn't shipped yet, fold new contract changes into it instead of bumping.
//   1  2026-07-13  first exposure (Alt+Backspace ELF exit chord release)
//   2  2026-07-17  everything unreleased since the v0.2.6 tag (which shipped
//                  level 1): dynamic USB drivers (_usb_drivers binding, L:/S:
//                  driver dirs, driver pool — Tools/USB Drivers manager),
//                  T-Deck peer link (tdeck_link bridge, host_link_* ELF
//                  exports, driver-ABI link socket — tdeck driver +
//                  link-cable GameBoy), shared emoji picker (lib/emoji_popup
//                  + _emoji_popup_insert, alt+mic insert popup —
//                  Settings/Emoji store app), alt+backspace home chord
//                  (documented by the Read Me store app)
//   3  2026-07-19  unreleased since the v0.2.7 tag (which shipped level 2):
//                  USB drive mode (_usbdrive_* bindings, usb_msc_dev.cpp —
//                  Tools/"USB Drive" store app) + apps.set_on_close /
//                  apps.close_all_backgrounds in lib/apps.lua
//   4  2026-07-22  unreleased since the v0.2.8 tag (which shipped level 3):
//                  module worker tasks (host_spawn_task / host_task_join ELF
//                  exports, session-cleanup force-delete — NGPC Core-1
//                  render worker)
//   5  2026-07-23  NEXT RELEASE (v0.3.0), unreleased since the v0.2.9 tag
//                  (which shipped level 4): baked-bubble Messenger chat —
//                  lv_snapshot render (LV_USE_SNAPSHOT + _snapshot_take /
//                  _snapshot_free / _snapshot_attach_free), disk-paged chat
//                  window (_mesh_chat_page_channel / _mesh_chat_page_dm +
//                  the luavgl obj:update_layout patch), counted channel
//                  repeat-until-heard indicator (3-value _mesh_get_repeat_status
//                  = status, remaining, total), gridnav edge-lock (lv_gridnav.c
//                  meshpunk_gridnav_edge_lock + _gridnav_edge_lock binding),
//                  and _touch_pressed (defer chat paging until touch release)
//   6  2026-07-29  unreleased since the v0.3.0 tag (which shipped level 5):
//                  the Dos (386) emulator's host contract — ELF exports
//                  host_trackball_button (live trackball button LEVEL, for
//                  real press/hold/drag), host_key_mods (matrix shift/alt/sym
//                  levels, which never reach a module as key events),
//                  host_kb_blink (one notification-style keyboard-backlight
//                  blink as toggle feedback) and truncate (the FAT VFS's, so
//                  a module can shrink a file without a copy-and-swap) —
//                  plus the ALT+Enter binding-layer toggle a module opts into
//                  with -kbtoggle N and Shift+Backspace = Esc in ELF modules
//   7  2026-07-30  unreleased since the v0.3.1 tag (which shipped level 6):
//                  legacy ASCII keyboard mode for pre-250620 keyboard-MCU
//                  firmware — _kb_legacy_get / _kb_legacy_set bindings
//                  (Settings/Device toggle), old-firmware auto-detection +
//                  auto-switch with notification + toast, single-byte input in
//                  both the LVGL reader and the ELF host (no exit chord in
//                  legacy mode — restart the device to leave a module)
//   8  2026-07-31  unreleased since the v0.3.2 tag (which shipped level 7):
//                  lib/keybind.lua — the shared binding system every ELF
//                  launcher now requires (key table, Controls + picker +
//                  trackball Input screens, config lines, -keymap/-trkball
//                  strings, Detect-a-keypress capture); a bindable QUIT
//                  (keymap output 0xFF, swallowed host-side, exits through
//                  host_should_exit) which replaces "restart the device" as
//                  the legacy-keyboard exit; and the legacy binding-layer
//                  sequence 'p', Backspace, Enter — the twin of ALT+Enter for
//                  keyboards that report no modifiers, same -kbtoggle opt-in;
//                  a launcher's -stackkb N as a CEILING on the module task
//                  stack, then descending through the built-in rungs below it
//                  (it previously appended one rung UNDER the fixed
//                  64/48/32KB ladder, so a module that declared its depth was
//                  still handed the larger stack whenever one fit), which
//                  leaves internal SRAM for a module's own worker tasks; and
//                  an optional second argument on _wifi_set_enabled /
//                  _ble_set_enabled, persist (default true) — false applies
//                  the change to the live radio and the in-RAM pref but skips
//                  firmware_prefs_save(), so the next boot restores the saved
//                  state (the Snes launcher uses both to fit the Speed
//                  renderer's Core-1 worker into internal SRAM); and the raw
//                  packet capture ring — _mesh_pkt_capture(on) arms/frees it
//                  (48 entries in PSRAM, allocated only while armed) and
//                  _mesh_pkt_poll(max) -> frames, dropped drains it oldest
//                  first, each frame { seq, ts, ms, dir, parsed, snr, rssi,
//                  score, len, hash, raw } with dir "rx"/"tx"/"txfail" and
//                  raw the full wire frame as hex (Tools/Packets store app);
//                  and two NEW ELF host_exports for band renderers —
//                  host_blit_rect_async(buf,x,y,w,h) (the async form of
//                  host_blit_rect: the Core-1 push task now carries an x/y
//                  rect, so a module can hand over one finished band and
//                  rasterise the next into a second buffer while this one
//                  goes out; one-deep back-pressure, it returns when the
//                  PREVIOUS push completed, so two alternating buffers are
//                  enough) and host_blit_wait() (block until no push is in
//                  flight — a module MUST call it before freeing a buffer
//                  the push task may still be reading). A module importing
//                  either fails to LOAD on level 7 with an unresolved
//                  symbol, so min_fw=8 is mandatory for it (Jet 3D)
//   9  2026-08-12  unreleased since the v0.3.4 tag (which shipped level 8):
//                  the in-memory IMAGE BRIDGE — _img_info(path),
//                  _img_open(path[,opts]) -> dsc,w,h,div, _img_scale(dsc,w,h)
//                  and _img_close([dsc]) (src/img_bridge.cpp) decode a PNG,
//                  baseline JPEG or RGB565 .bin into an app-owned PSRAM RGB565
//                  buffer and hand Lua an lv_image_dsc_t* that LVGL draws
//                  through its use-directly path — which is what lifts the
//                  512KB LV_CACHE_DEF_SIZE ceiling that silently FAILS the
//                  decode of any larger image; paired with lib/imgview.lua
//                  (fit / 1:1-pan viewer widget) and LV_USE_TJPGD 1 plus the
//                  JD_USE_SCALE vendored patch that lets TJpgDec descale while
//                  decoding, so a multi-megapixel JPEG lands in a screen-sized
//                  buffer. An app using either fails at require/nil-call time
//                  on level 8, so min_fw=9 is mandatory for it (Tools/Images);
//                  the ON-SCREEN KEYBOARD bridge for keyboardless boards —
//                  _osk_initial_text / _osk_commit / _osk_set_active /
//                  _osk_release (lib/osk.lua) connect the OSK's own preview
//                  textarea to the app textarea input_ui captured at focus
//                  time, re-validating both pointers on every use; and
//                  CONTROLLER-MODE TOUCH ZONES — _zones_set / _zones_enable /
//                  _zones_enabled / _zones_clear (lib/touchlayout.lua) load
//                  and arm an on-screen button layout that intercepts all
//                  touch while armed, with _elf_touch_layout(zones) staging
//                  the same for the NEXT module launch (OUT codes are module
//                  keycodes, 0xFF = quit; armed in elf_input_start, cleared
//                  when the module exits); the SHARED TOUCH MODE that decides
//                  when those arm — _touch_mode() and
//                  _touch_mode_cycle(has_pad) expose the OFF / PAD /
//                  PAD_HIDDEN / KB state, which also governs whether the
//                  OSK opens on textarea focus. It is NOT
//                  persisted: re-derived every boot (no touch -> OFF, keyboard
//                  -> OFF, keyboardless -> PAD) and advanced by one trigger,
//                  the board aux button or Shift+Alt; the INPUT CAPABILITY
//                  probe _input_caps() -> { keyboard, trackball, touch,
//                  kbd_backlight }, the runtime answer to what hardware this
//                  is — a board may have touch and no keyboard, so an app
//                  offering keyboard-only affordances should gate on this
//                  rather than on board identity; _touch_raw() -> { x0, y0,
//                  x1, y1, points, drops }, the panel's own coordinates
//                  BEFORE the board's raw->screen transform plus a count of
//                  frames the backend rejected (bad checksum, invalid slot,
//                  short I2C read) — feeds Tools/Touch Test; and
//                  lib/padlayout, per-launcher on-screen controller presets
//                  carrying the user's own drag/resize edits (persisted to
//                  L:/touch_layouts/<app>.cfg) into _elf_touch_layout;
//                  lib/touchlayout's app-facing API — touchlayout.set(zones)
//                  arms a Lua app's OWN on-screen controller layout (a
//                  zone's `out` is the key code it sends, which is why only
//                  the app authors it) and touchlayout.clear() drops it,
//                  registered through the normal apps.set_on_close hook
//                  AFTER the app's set_root (set_root clears callbacks
//                  registered before it); the lib holds zone plumbing and
//                  the overlay only, no per-app data (Snake, Scorched
//                  Earth); and the HELP SYSTEM — lib/helpdocs discovers
//                  guide pages (lua/help on both drives, L: wins) plus a
//                  readme.lua inside any installed app (title = the app's
//                  registry name; the file only runs when its page is
//                  opened), executing each page in a restricted env (copied
//                  string/table/math, no io/os/_G/require, text-only load)
//                  with the _input_caps and _device_caps snapshots passed
//                  as chunk arguments — a help page therefore calls NO
//                  firmware binding and carries no min_fw of its own. The
//                  Read Me app is a viewer over this lib and requires it at
//                  load, so Read Me >= 1.0.5 needs min_fw=9 (mandatory).
//                  An app calling the bindings above unguarded fails at
//                  nil-call time on level 8, so it needs min_fw=9; the ELF
//                  launchers deliberately stay at min_fw=8 by loading
//                  lib/padlayout through pcall and calling the binding
//                  behind an "if _elf_touch_layout and pad" guard, and
//                  Snake / Scorched Earth stay ungated the same way (their
//                  pcall'd require of lib/touchlayout fails on older
//                  firmware and the touch pad is simply absent). NO new ELF
//                  host_exports this cycle, so no module gains a load-time
//                  dependency on level 9
//  10  2026-08-19  unreleased since the v0.3.5 tag (which shipped level 9):
//                  Lua runtime upgraded 5.4.7 -> 5.5.1 (lib/lua; same
//                  LUA_32BITS config, same streaming luaL_loadfilex override
//                  in src/main.cpp). Contract changes an app can feel: the
//                  for-loop control variable (numeric counter / FIRST
//                  generic-for name) is read-only — assigning it is a
//                  LOAD-time error, so an app doing it fails to open on this
//                  level and later (fixed in lib/musiclib + the Gamepad store
//                  app 1.0.2; both fixes also run on 5.4);
//                  collectgarbage("setpause"/"setstepmul") raise "invalid
//                  option" (no app used them); "global" is reserved upstream
//                  but LUA_COMPAT_GLOBAL (default ON) keeps it valid as a
//                  plain name. An app using 5.5-only syntax or stdlib
//                  additions (global declarations, table.create, ...) needs
//                  min_fw=10. Also in this cycle: the power menu's ten Lua
//                  bindings — _system_poweroff and _system_standby (each
//                  returns false, refused, while a USB drive or a link
//                  session owns the hardware), _standby_heartbeat_get/_set,
//                  _standby_heartbeat_secs_get/_set, _auto_standby_get/_set
//                  and _auto_standby_mins_get/_set. The Settings/Power store
//                  app carries min_fw=10 for them; the topbar battery
//                  drop-down that uses the first two ships with firmware.
//                  NO new ELF host_exports this cycle, so no module gains a
//                  load-time dependency on level 10
//  11  2026-08-23  unreleased since the v0.3.6 tag (which shipped level 10):
//                  the on-screen keyboard now has its own widget —
//                  lvgl.PunkKeyboard{} / obj:PunkKeyboard{} with methods
//                  set_textarea, set_mode, set_big and get_big. It is a
//                  buttonmatrix subclass living in src/input/punk_keyboard.c
//                  and registered from our own tree, so neither luavgl nor
//                  LVGL is patched and lvgl.Keyboard stays exactly as it was.
//                  The widget carries a BIG key layout beside the normal one:
//                  the bottom-left keyboard key toggles the two and no longer
//                  emits LV_EVENT_CANCEL, so the OSK is closed by its check
//                  key alone. Size is process-global and independent of mode;
//                  the big layouts drop the mode keys (picked in the normal
//                  layout) and big symbol mode splits the symbols over two
//                  pages that its 1# key cycles. lib/osk.lua uses it and
//                  ships with the firmware, so no store app is affected — an
//                  app that wants the widget itself needs min_fw=11.
//                  Also in this cycle: screen capture to PNG. _screenshot(obj)
//                  queues a capture of whatever is on the panel (obj, if given,
//                  is hidden for it so a trigger button stays out of its own
//                  picture) and _screenshot_poll() returns nil while pending,
//                  then the written path or false + reason; files land in
//                  S:/screenshots (L: with no card, refused while USB drive
//                  mode owns the card). An app calling either binding needs
//                  min_fw=11. Out code 0xFD is now RESERVED alongside 0xFE
//                  (mode) and 0xFF (quit): as a touch zone it queues a capture,
//                  and as lib/keybind's new Screenshot action (M.SHOT, appended
//                  to every launcher's Controls like Quit, shipped UNBOUND) the
//                  ELF host swallows it on both edges, so no module ever
//                  receives it. lib/padlayout adds a "shot" zone to every
//                  preset, default_off, which needed one config-format
//                  addition: `zone=<id>,on` (and the `,on` geometry suffix)
//                  records a deliberate enable — older configs, which only
//                  ever wrote `,off`, still load unchanged. Both libs ship with
//                  the firmware that swallows 0xFD, so no launcher needs a
//                  min_fw bump for the pad or the binding. Also in this
//                  cycle: the pluggable radio-stack groundwork. _radio_stack()
//                  returns (active, requested) stack ids and _device_caps
//                  gains a "stack" field (always "meshcore" until module
//                  stacks ship); the persisted choice is firmware_prefs
//                  radio_stack=. Packet capture is now stack-agnostic with
//                  universal names _pkt_capture/_pkt_poll (the _mesh_pkt_*
//                  names remain as aliases). An app reading any of these
//                  needs min_fw=11. NO new
//                  ELF host_exports this cycle, so no module gains a
//                  load-time dependency on level 11
// 12 (shipped in v0.4.0): the protocol-packages fold — one level for the whole
//                  A→E campaign plus the cutover. The firmware is
//                  protocol-free: MeshCore runs only as the installed
//                  protocol package (lora_protos/meshcore, LoraProtoOps ABI
//                  v3 + BleProtoOps v1); a selected-but-missing protocol
//                  boots the no-radio floor with a notice. New/changed app
//                  surface: lib/reboot_prompt.lua; the id-keyed app registry
//                  (.version "id=" line — split display names need it);
//                  _ble_proto_list now lists installed .bleproto.elf
//                  packages (registry rows died with the builtin);
//                  _store_summaries serves DM threads only unless the
//                  active protocol overrides it; offline protocol settings
//                  (_lora_proto_config_* by id) and the two-slot BLE picker.
//                  VOCABULARY RENAME (pre-release, nothing fielded used the
//                  old names beyond level 11's meshcore-only defaults): the
//                  level-11 names _radio_stack/_device_caps.stack and the
//                  radio_stack= pref are REPLACED by _lora_proto (+_set/
//                  _list/_info/_send_channel/_send_text/_peers/_config_get/
//                  _config_set), _device_caps.lora_proto, and the
//                  lora_protocol= pref (an absent pref = meshcore, exactly
//                  what any fielded device ran); packages live in
//                  lora_protos/<id>/ as .loraproto.elf exporting
//                  loraproto_ops. Apps relying on any of this need
//                  min_fw=12.
// 13 (shipped in v0.4.1): NETWORK
//                  ACCESS FOR ELF MODULES — new host_exports (a load-time
//                  dependency: a module importing any of them fails to load
//                  on level 12, so min_fw=13 is mandatory for it). The peer
//                  link's dgram service: host_link_dgram_open / close /
//                  send / recv carry fire-and-forget datagrams of up to 1500
//                  bytes between the modules on two cabled decks (svc 2 in
//                  tdeck_link; frames grew to 64 bytes = one bulk packet, the
//                  tdeck driver is unchanged); an open dgram service pauses
//                  the mesh like a linked GameBoy game. WiFi sockets:
//                  host_net_status / host_net_local_ip / host_net_resolve,
//                  UDP host_udp_open / send / recv, TCP host_tcp_connect /
//                  listen / accept / send / recv, and host_net_close — all
//                  non-blocking (src/net_bridge.cpp), up to 4 per run,
//                  closed by elf_host after the module exits, WiFi modem
//                  sleep off while any is open. First consumer: Doom 1.3.0
//                  multiplayer over the cable and over WiFi. Lua bindings:
//                  the on-device firmware update — _ota_info / _ota_check /
//                  _ota_begin / _ota_step / _ota_install / _ota_abort /
//                  _ota_cancel (src/ota_update.cpp). Settings/Firmware is
//                  their consumer and needs min_fw=13 (it nil-calls
//                  _ota_info on level 12). Behind them, this level's
//                  firmware-side changes: NEW PARTITION TABLE
//                  (meshpunk_custom_16Mb.csv) — main as ota_0 5.5 MB at
//                  0x10000, an `updater` factory partition of 512 KB at
//                  0x590000, assets 9.94 MB at 0x610000, otadata at 0xE000;
//                  a device on the old table needs one merged USB flash
//                  (L: is wiped once) and shows "layout predates on-device
//                  updates" until then. The updater is its own firmware
//                  (src/updater/main_updater.cpp, envs meshpunk_updater /
//                  meshpunk_heltec_updater, included in merged.bin and
//                  shipped as -updater.bin): the main app stages an image
//                  on S:/meshpunk/ota/ or L:/ota/, writes L:/.ota_job and
//                  boots the updater, which verifies (header, appended
//                  SHA-256, board tag) and writes main; a power cut mid-
//                  write re-runs the job; S:/meshpunk/ota/ doubles as an
//                  SD recovery path. BOARD TAGS (src/ota_tag.h): every
//                  image carries MESHPUNK-BOARD:<slug> and the updater
//                  MESHPUNK-UPDATER:<slug>; both verifiers refuse images
//                  for another board or without a tag, so releases before
//                  this level cannot be installed on-device (USB only),
//                  and the page refuses an updater slot holding the other
//                  board's updater. Launcher installs (a `test` app
//                  partition) are refused with a pointer to the Launcher.
//                  BOOT SPLASH: the panel and backlight now initialise right
//                  after SPI.begin, before the SD card and the radio (the
//                  old display-last order is gone), and show the MeshPunk
//                  logo (display_dev_splash(), src/display/splash_logo.h
//                  generated by make_splash_logo.py from meshpunk-logo.svg)
//                  until the home screen paints over it.
// 14 (shipped in v0.4.3): two
//                  new palette slots for emphasized TEXT, themeable per
//                  theme.lua: `highlight` (strong — e.g. an unread
//                  conversation name) and `accent_text` (secondary — e.g.
//                  unread counters, links, status lines; NOT "text on
//                  accent", that stays btn_text). _theme_apply_palette
//                  grew them as args 7 and 8 (dark moved to 9; lib/theme
//                  is the only caller and fills accent_text -> highlight
//                  -> text fallbacks, so themes without the keys still
//                  work). NEW binding _theme_palette_get() -> the active
//                  palette as {scr, card, text, grey, accent, btn_text,
//                  highlight, accent_text = "#rrggbb", dark = bool},
//                  surfaced to apps as lib/theme M.palette(); it errors if
//                  called before the boot theme apply (main.lua applies
//                  the saved theme before any app can run). C side:
//                  meshpunk_palette_t carries both colors and
//                  lv_theme_meshpunk_get_palette() reads them back; no
//                  style consumes them — they exist for app text. First
//                  consumers: Meshcore Messenger 1.1.3 and MTLite
//                  Messenger 1.0.1 (min_fw=14 mandatory — they call
//                  theme.palette() at load, a nil-call on level 13).
//                  ALSO this level: _tile_show accepts a 256x256 PNG tile
//                  and decodes it straight into the tile pool slot (.bin
//                  behavior unchanged), and _tile_point(widget, slot)
//                  re-points a grid widget at an already-loaded pool slot
//                  (pan re-base without a reload). The Map's
//                  user-tile-folder mode depends on both — Map 1.1.0 needs
//                  min_fw=14.
//                  ALSO this level: Lua client TCP/TLS sockets —
//                  _tcp_open(host, port, {tls, verify="ca"|"pin", pin,
//                  timeout_ms}) returns a socket handle with
//                  state/send/recv/info/close (src/lua_net.cpp). 4 sockets,
//                  serviced by a Core-1 worker that exists only while
//                  sockets do; "ca" verifies against the IDF certificate
//                  bundle embedded in the prebuilt libmbedtls.a, "pin"
//                  compares the server certificate's SHA-256 (no pin =
//                  state "untrusted": info() readable, send refused). Every
//                  socket is closed at Lua teardown and before standby
//                  turns WiFi off (reasons "lua teardown" / "standby").
//                  And _notify_post(text): records to the bell log and
//                  fires the melody/blink alert under the user's
//                  notification settings. First consumer: Tools/IRC.
//                  Neither adds an ELF host_export.
//                  ALSO this level: luavgl Spangroup widget
//                  (lib/luavgl/src/widgets/spangroup.c) — inline
//                  mixed-style flowing text: parent:Spangroup{},
//                  sg:set_mode("fixed"|"expand"|"break"),
//                  sg:add_span(text[, tbl]) -> 1-based index,
//                  sg:set_span(index, tbl), sg:span_count(). tbl keys:
//                  text, text_color, text_font, text_opa, underline,
//                  strike. Spans are index-addressed (no single-span
//                  delete, so indices stay stable). First consumer: the
//                  Web app's paragraph/link rendering. No ELF
//                  host_export.
//                  ALSO this level: background contracts accept
//                  `on_background` (lib/apps.lua) — run at
//                  apps.go_background BEFORE the teardown, where an app
//                  drops callbacks it left in its surviving state that
//                  close over widgets the manager is about to delete
//                  (building one afterwards faults inside LVGL). First
//                  consumer: Tools/IRC's E.ui_* hooks.
//                  ALSO this level: the image bridge decodes GIF —
//                  _img_info reports kind "gif" and _img_open loads the
//                  FIRST frame (no animation) through gifdec
//                  (LV_USE_GIF=1 in lib/lv_conf.h, driven directly like
//                  TJpgDec). 89a only; 87a reports itself as such.
//                  Consumers: Tools/Images (gif added to its extension
//                  filter) and the Web app's image view.
//                  ALSO this level: _inflate(data [, max_out]) ->
//                  data | data, true (partial) | nil, err — one-shot
//                  gzip/zlib/raw-DEFLATE decompression over the ROM
//                  tinfl into PSRAM (default cap 3MB). First consumer:
//                  the Web app's gzip transfer decoding. And
//                  LV_FONT_UNSCII_16 is compiled in (lib/lv_conf.h), so
//                  lvgl.Font("unscii", 16) resolves — the Web app's
//                  monospace for pre/code. No ELF host_export.
// 15 (unreleased since v0.4.3, which shipped level 14; the v0.5.0-devN tags
//                  are dev-channel builds and do not close a level): lib/fileman gains
//                  `fileman.dofile(path, ...)` — load and RUN a Lua file
//                  from EITHER drive, returning the chunk's results (or
//                  nil, err) and passing extra args through. Lua's own
//                  loadfile/dofile read LittleFS only, so an installed
//                  app's sibling modules fail to load the moment the user
//                  puts the app on the SD card; this routes an "S:" path
//                  to _dofile_sd (which streams the source rather than
//                  materializing it) and an "L:" path to loadfile. Apps
//                  that call it need min_fw 15 — IRC (1.0.1) and Web
//                  (1.0.2) load their modules through it. No ELF
//                  host_export.
//                  ALSO this level: `_ota_channel([id]) -> id` — reads,
//                  or with an argument persists, the firmware update
//                  channel ("stable" or "dev"), which selects the GitHub
//                  repo _ota_check polls. _ota_info gained `channel` and
//                  _ota_check gained `channel` and `older`. Settings/
//                  Firmware needs min_fw 15 for the channel row. No ELF
//                  host_export.
//                  ALSO this level: _device_caps() gained `usb_power` —
//                  true when USB host mode supplies 5 V on the board's
//                  USB-C port to an attached device (the Wio L2). lib/
//                  helpdocs passes it to guide and readme pages as
//                  dev.usb_power; a page reading it on older firmware sees
//                  nil, the external-power case. No ELF host_export.
//                  ALSO this level: `_wifi_download_file` decodes chunked
//                  (Transfer-Encoding: chunked) bodies. Before, a chunked
//                  body was written to the file WITH its chunk framing and
//                  the call ended on the 20 s stall timer. The PICO-8 BBS
//                  listing downloads are chunked, so its BBS button is gated
//                  on _FW_API >= 15. No ELF host_export.
//                  ALSO this level: `_disp_orientation([o]) -> o` — reads,
//                  or with an integer 0-3 persists, the display orientation
//                  (quarter turns; applied at the next boot), and
//                  _device_caps() gained `orientation`, the orientation in
//                  effect. Settings/Device shows its orientation row only
//                  when the binding exists. No ELF host_export.
//                  ALSO this level: `_bg_load_scaled(src, max_w, max_h) ->
//                  draw_buf, fit_w, fit_h | nil` — decodes a PNG and
//                  contain-fits it (aspect kept, no crop) into max_w x
//                  max_h; lib/background loads theme wallpapers through it,
//                  so a PNG wallpaper scales to the screen. The caller owns
//                  the returned buffer (_snapshot_free / _snapshot_attach_
//                  free). No ELF host_export.
//                  ALSO this level: lib/keybind `kb:keymap_string(opts)`
//                  takes optional opts.outs ({[action id] = out code},
//                  replacing those actions' outs for one launch) and
//                  opts.skip ({[key code] = true}, keys left unbound on the
//                  actions opts.outs names). The Pyxel launcher's Match game
//                  builds its -keymap with it, so Pyxel needs min_fw 15.
//                  Older launchers call it with no argument and get the
//                  same string as before. No ELF host_export.
//                  ALSO this level:
//                  `_usb_drv_write(name, blob) -> bool` — the app-to-driver
//                  half of the dynamic-driver channel (`_usb_drv_read` is the
//                  other half). The latest blob, at most 256 bytes, is kept
//                  per driver name and survives the driver reloading when its
//                  device re-enumerates; an empty blob clears it. The USB
//                  driver ABI (src/usb/usb_driver_abi.h) gained a tail on
//                  UsbHostApi: command() to read that blob, and file access
//                  (file_open / file_size / file_seek / file_read /
//                  file_close for reading; file_create / file_write for
//                  writing, SD only). A driver module that uses the
//                  tail needs min_fw 15; older modules are unaffected.
//                  First consumers: the `espserial` driver (peer link +
//                  ROM-bootloader flasher; it replaces the `tdeck` driver)
//                  and Tools/Flasher. No ELF host_export.
//                  ALSO this level: lib/filepick — the shared file / folder
//                  picker (`filepick.open(root, { mode = "file" | "dir",
//                  start, exts, filter, on_pick })`), a nav.push'd
//                  full-screen list over lib/fileman that browses every
//                  drive and returns one drive-prefixed path. Consumers:
//                  Tools/Flasher (Browse) and Code Editor 1.1.0 (its whole
//                  file side), so Code Editor needs min_fw 15. No ELF
//                  host_export.
//                  ALSO this level: `_device_caps()` gained `arch` ("xtensa"
//                  | "rv32" — the build target of the ELF modules this CPU
//                  loads) and `chip` ("esp32s3" | "esp32p4"), and
//                  `_elf_arch_path(path) -> path` returns the file the ELF
//                  loader opens for `path` on this CPU ("<x>.rv32.elf" on
//                  the T-Display P4, the path itself elsewhere). The App
//                  Library's `requires` tokens and `files_<target>` lists
//                  read them (lib/downloader `requires_unmet` /
//                  `device_files`); firmware without them is an Xtensa
//                  build. Catalog entries that only GAIN `files_rv32` need
//                  no min_fw change; single-target or capability-gated
//                  entries carry min_fw 15. No ELF host_export.
// 16 (unreleased since v0.5.0, which shipped level 15): ELF host_export
//                  `int host_touch_read(int* x, int* y, int* downs)` — touch
//                  as a module's mouse. The first call opts the module in:
//                  its touch-mode cycle (aux button / Shift+Alt) gains two
//                  module-only modes, TOUCH_MODE_MOUSE (the whole screen is
//                  the mouse) and TOUCH_MODE_MOUSE_PAD (the mouse pad
//                  layout's pads work and the touch between them is the
//                  mouse). Returns -1 outside those modes, else the pointer
//                  points down; x/y = the first one in 320x240 canvas
//                  coordinates (or where the last one lifted), downs =
//                  touch-down edges since the previous call. In both modes
//                  the trackball sends no arrow keys and its motion is left
//                  for host_trackball_read. `_elf_touch_layout(zones
//                  [, mouse_zones])` takes the mouse pad layout as an
//                  optional second table and returns both counts. A module
//                  that imports host_touch_read needs min_fw 16.
//                  ALSO this level: the microphone. `_mic_open(owner) ->
//                  ok, err` (one session at a time; err names the holder),
//                  `_mic_read(max_bytes) -> string | nil` (little-endian s16
//                  mono at 16 kHz from a 2 s ring; nil = empty),
//                  `_mic_level() -> peak, dropped`, `_mic_set_gain(step)
//                  -> step | nil` (0..7, 6 dB steps), `_mic_close()`,
//                  `_mic_owner() -> name | nil`, `_mic_ptt() -> held` (the
//                  mic or Record key, while push-to-talk is armed or a
//                  session is open), `_mic_ptt_arm(on) -> ok, err` (the
//                  capture task is made now and parked between sessions,
//                  and the key becomes push-to-talk, without opening the
//                  microphone, so sounds keep playing until the app opens a
//                  session; err when the task does not fit), `_mic_input()
//                  -> n, count` (the input sessions take and how many there
//                  are: 2 on the T-Deck, 1 on the other boards with a
//                  microphone, 0 without one) and `_mic_set_input(n) -> n |
//                  nil` (from the next session on, until reboot, for every
//                  app; an app shows a choice only when count > 1), and
//                  `_mic_hold(owner, on) -> ok, err` (an app that records
//                  holds the microphone while it is open: the hardware keeps
//                  running between sessions while any owner holds it;
//                  standby takes it down and the wake brings it back; Lua
//                  teardown releases every hold). Playback is
//                  muted while a session is open; Lua teardown closes it
//                  and disarms push-to-talk, standby and `_mic_close()`
//                  close only the session (push-to-talk stays armed through
//                  standby); auto-standby waits while one runs.
//                  `_device_caps().mic` = "es7210" (T-Deck) | "es8311"
//                  (T-Display P4) | "es7243e" (Wio L2), absent without a
//                  microphone; `_input_caps().mic_key` = the keyboard has a
//                  mic or Record key. lib/wavrec records a session into a
//                  WAV file (start / tick / stop; the header is rewritten
//                  every 5 s of audio) and `utils.localTime(ts)` returns the
//                  local y, mo, d, hour, min, sec; Tools/Recorder is the
//                  first consumer. The App Library's `mic` requires token
//                  reads `_device_caps().mic` (App Library 1.3.2 and
//                  lib/downloader), so an entry that requires it needs
//                  min_fw 16. No ELF host_export.
//                  ALSO this level: Ethernet, the T-Display P4's wired port.
//                  `_eth_get_enabled() -> enabled, state, ip` (state "off" |
//                  "nolink" | "link" | "connected"), `_eth_set_enabled(on)`
//                  (starts or stops the port and keeps the choice),
//                  `_device_caps().eth` = the board has the port, and
//                  `_wifi_status()` returns "connected", the address and
//                  "Ethernet" while the wired port carries the network. No
//                  ELF host_export.
//                  ALSO this level, from the T-Display P4 port (commit
//                  c714073, after the v0.5.0 tag): `_radio_antenna() ->
//                  external` reads the LoRa antenna choice; with a boolean
//                  it switches it and keeps it (-> ok, external, why);
//                  `_device_caps().antenna_switch` = the board has the
//                  switch. The same commit added `_device_caps().arch` /
//                  `.chip` and `_elf_arch_path`, listed under 15 above: the
//                  v0.5.0 tag does not have them, so they first ship at
//                  this level. No ELF host_export.
//                  ALSO this level, two fixes an app may rely on:
//                  `file:seek` on a handle open for writing clamps to the
//                  stream's real end (before, to the size at the file's
//                  last flush: 0 before the first, so seeks into a file
//                  being written landed at 0), and `_sound_get_duration` is
//                  whole seconds (ESP32-audioI2S divided before multiplying,
//                  so lengths came out in 8 s steps; WAV lengths were also
//                  44 bytes short). No ELF host_export.
//                  ALSO this level: audio plugins (src/audio/
//                  audio_plugin_abi.h, ABI 2) — "<id>.audioplug.elf"
//                  modules an app loads beside Lua, their worker on core 1,
//                  which takes and returns its working memory through the
//                  host's psram_alloc / psram_free.
//                  `_audio_plug_load(path) -> true | nil, err` (one at a
//                  time; err names a memory block that did not fit),
//                  `_audio_plug_unload()`, `_audio_plug_loaded() -> name,
//                  running | nil`, `_audio_plug_write(cmd) -> true | nil,
//                  err` (<= 256 bytes), `_audio_plug_read() -> result | nil`,
//                  `_audio_plug_status() -> line | nil`. Lua teardown
//                  unloads the plugin; it stays loaded through standby,
//                  which ends only a mic session it reads.
//                  `_device_caps().audioplug` = the ABI version; the host
//                  loads a plugin only when the plugin's own ABI version
//                  equals it. Plugins import only
//                  audio_plugin.cpp's export table (libc string/memory,
//                  formatting, libm), not host_exports.
//                  ALSO this level: `_snapshot_take(obj, format)` takes an
//                  optional format name, "argb8888" (the default) or
//                  "rgb565" (2 bytes a pixel, no alpha); any other name is
//                  an error.
//                  ALSO this level, LoRa protocol modules (lora_proto_abi.h,
//                  ABI 3 as before): where the radio's IRQ line is a GPIO,
//                  `radio_poll_irq` reads the chip's IRQ register only while
//                  that line is high and returns 0 while it is low. The line
//                  carries TX_DONE, RX_DONE and HEADER_VALID, so CRC_ERR,
//                  HEADER_ERR and TIMEOUT show only beside one of those. On
//                  the T-Display P4, whose line is not a GPIO, every call
//                  reads the register.
//                  ALSO this level, ELF app modules: the launcher allocates
//                  a module's image before it reads the module's file, from
//                  the ELF header and program header table in the file's
//                  first 1,024 bytes; a file whose table does not lie within
//                  them does not launch.
//                  ALSO this level: the map tile worker takes its two
//                  scratch buffers (384 KB of PSRAM) at its first fetch and
//                  frees them when it ends; `_tile_fetch_close()` ends it.
//                  A fetch that finds no block for them reports stage "oom".
//                  ALSO this level, ELF launches: a launcher's -stackkb N
//                  (4..64) is the module task's stack exactly, with no
//                  step-down (level 8 made it a ceiling over 16..64);
//                  without -stackkb the stack is the first of 64/48/32 KB
//                  that fits. The stack, the task's control block and the
//                  8 KB I/O bounce buffer are taken before the module is
//                  loaded (the task is created on them), so the optional
//                  copy of a module's hot code into internal RAM takes only
//                  what is left; a launch that finds no room for them fails
//                  before the load (bell notice). `_elf_launch_fits(path,
//                  args...) -> fits, need_kb, largest_kb, ble_running` (the
//                  arguments of _launch_elf) tries that internal RAM and
//                  frees it again. `_ble_launch_pause(on)` stops the
//                  Bluetooth companion for the next module run, its saved
//                  setting unchanged, and returns whether it was running;
//                  the firmware starts it again when the run is over, and
//                  `_ble_launch_pause(false)` starts it now and returns
//                  whether it runs. lib/elflaunch does the check, offers to
//                  turn Bluetooth off, and launches. A launcher on older
//                  firmware gets the 64/48/32 KB ladder for an N under 16.
//                  No ELF host_export.
//                  ALSO this level: `_device_caps().camera` names the camera
//                  sensor the boot probe found ("ov2710" on a T-Display P4
//                  with its camera module) and is absent without one. The
//                  camera bindings (camera/cam_lua.h) work on the device's
//                  own camera ("sensor") and on a USB camera ("usb": UVC,
//                  MJPEG, while USB host mode runs): `_cam_info()` lists
//                  the cameras that can be opened now, `_cam_open(owner
//                  [, opts])` (opts.camera, opts.mode), `_cam_close`,
//                  `_cam_owner`, `_cam_grab([timeout_ms])` latches the
//                  newest frame; `_cam_stats([bands])`, `_cam_save(path
//                  [, opts])` (JPEG or BMP), `_cam_view(max_w, max_h
//                  [, opts])` + `_cam_view_update(dsc)` (a reduced, turned
//                  picture as an image source), `_cam_set` / `_cam_get`
//                  (the device's own camera: hflip, vflip, ae_level,
//                  test_pattern), `_cam_qr_scan([opts])` + `_cam_qr_poll()`
//                  (QR codes in the latched frame, or with opts.image in
//                  an image of `_img_open` / `_img_scale` without a
//                  session, decoded in the background; `_cam_close` also
//                  ends the scanner). On a device whose firmware takes no
//                  camera `_cam_info()` is nil and `_cam_open` answers nil,
//                  "no camera".
//                  ALSO this level: `_screen_hold(owner, on)` holds the
//                  screen on for an app that shows something to watch
//                  without input: while any owner holds it, the screen
//                  timeout and auto standby wait; one hold per owner name;
//                  Lua teardown ends every hold.
// 17 (unreleased; the v0.6.0-dev1 tag shipped level 16 to the Dev catalog):
//                  the S3 boards' firmware moves to ESP-IDF 5.5.6 + Arduino
//                  3.3.12 (the s3/ project). Their Xtensa ELF modules are
//                  built with the IDF 5 toolchain, GCC 14.2.0: a 64-bit
//                  time_t and uint32_t = unsigned long, where GCC 8.4.0 of
//                  the Arduino 2 builds has 32 bits and unsigned int, which
//                  changes what host calls pass and how C++ names are
//                  mangled. Each build writes its generation into
//                  e_ident[EI_ABIVERSION] (0 = Arduino 2 / ESP-IDF 4.4, 5 =
//                  ESP-IDF 5) and a firmware loads only its own
//                  (lib/elf_loader/elf_loader.c), so a catalog entry whose
//                  Xtensa files are IDF 5 builds needs min_fw 17: an S3
//                  device at level 16 runs the Arduino 2 firmware and
//                  refuses them. RISC-V (T-Display P4) modules are
//                  unchanged. On ESP-IDF 5 hosts proto_exports also carries
//                  xQueueCreateWithCaps (IDF 5's pvPortMalloc takes internal
//                  RAM only), which a LoRa protocol module uses to keep a
//                  queue in PSRAM. The S3 boards' Bluetooth companion runs
//                  on NimBLE there (Bluedroid on the Arduino 2 firmware).
//                  ALSO this level: SD card wear protection.
//                  `_storage_get_info()` gained `wear_protect` (the saved
//                  choice), `wear_active` (running now), `wear_bytes` (the
//                  PSRAM it holds while running, measured at boot),
//                  `wear_msgs` and `wear_secs` (waiting messages and seconds
//                  that start a write). `_storage_set_wear_protect(on
//                  [, minutes])` saves the choice and the flush time (1..60
//                  minutes); off writes the waiting records and frees the
//                  memory at once, on starts at the next boot.
//                  `_system_reboot()` returns false while a USB drive or
//                  link session owns the device, as `_system_poweroff()`
//                  does. No ELF host_export.
//                  ALSO this level, USB host (src/usb/): several devices at
//                  once behind a hub, up to 4, each driver serving one
//                  device at a time. `_usb_device()` gained `devices`, one
//                  entry per attached device: `addr`, `vid`, `pid`,
//                  `product`, `kind`, `rate`, `bits` and `drivers` (the
//                  names of the drivers serving it, comma-separated); the
//                  other fields describe the first device, as before. The
//                  USB driver ABI (usb_driver_abi.h, version 1) gained
//                  `pipe_control` at the end of UsbHostApi, and a driver's
//                  calls act on the device it serves. The T-Display P4
//                  loads driver modules named `<name>.drv.rv32.elf`. On the
//                  S3 boards `_device_caps().camera` is "usb" (their builds
//                  take USB cameras: MJPEG, at full speed), as on a
//                  T-Display P4 without its camera module. On the T-Display
//                  P4 a full- or low-speed device behind a high-speed hub
//                  restarts host mode once at full speed only: every device
//                  on the port then runs at full or low speed, a high-speed
//                  hub too, with isochronous pipes (USB cameras, audio) as
//                  on the S3 boards. The mode ends when host mode stops, or
//                  when every device it served has gone and the device that
//                  connects next is on the port itself, not behind a hub
//                  (host mode restarts once more for it, at high speed). No
//                  ELF host_export.
//                  ALSO this level, USB cameras: the firmware has no webcam
//                  driver of its own. A USB camera is served by a driver
//                  module (the catalog's driver "uvc": `uvc.drv.elf`,
//                  `uvc.drv.rv32.elf`) through the driver ABI's camera
//                  socket, and on the S3 boards its MJPEG pictures are
//                  decoded by `mjpeg.camcodec.elf` in that driver's folder
//                  (camera/camcodec_abi.h; the T-Display P4 decodes with its
//                  hardware). Without the driver no USB camera is listed.
//                  The driver ABI (version 1) gained at the end of
//                  UsbHostApi: `in_packet_max`, isochronous IN pipes
//                  (`iso_open`, `iso_submit`, `iso_packet`) and the camera
//                  socket (`cam_register`, `cam_unregister`,
//                  `cam_frame_begin`, `cam_frame_end`); on the S3 boards'
//                  Arduino 2 firmware they answer 0, NULL or false. The S3
//                  boards have no JPEG encoder: `_cam_save` writes a USB
//                  camera's own JPEG image, and a turned picture as BMP
//                  only. `_usb_device().devices[i]` gained `ifaces`, the
//                  device's interfaces as {num, cls, sub, proto, usage_page,
//                  usage} (the last two: the first usage of a HID
//                  interface's report descriptor, else 0), and its `kind`
//                  is "camera" for a video device. `_usb_rescan() -> bool`
//                  has an installed driver loaded for the devices that are
//                  already attached (false: host mode is off).
//                  `_usb_port_off(addr) -> true | nil, err` (ESP-IDF 5
//                  builds) switches off the hub port the device at addr is
//                  on: the device goes as on an unplug and its host channels
//                  are freed; it comes back when it is plugged in again or
//                  host mode starts again. A device on the board's own port
//                  is refused. `_usb_device().devices[i].port` is the hub
//                  port a device is on (0 = the board's own port), and
//                  `_usb_device().off` lists the devices switched off since
//                  host mode started ({vid, pid, product, port});
//                  `_usb_device()` is nil only when no device is attached
//                  and none is switched off.
//                  ALSO this level, plugins: level 16's audio plugin loader
//                  is the plugin loader (src/plugin/plugin_abi.h, ABI 3). A
//                  plugin is "<id>.plugin.elf" (Xtensa) or
//                  "<id>.plugin.rv32.elf" (RISC-V) and exports
//                  `plugin_ops`; level 16's "<id>.audioplug.elf" files (ABI
//                  2, `audioplug_ops`) do not load. One plugin at a time,
//                  as before; every call but the load names it:
//                  `_plugin_load(path) -> name | nil, err`,
//                  `_plugin_unload(name) -> bool`, `_plugin_loaded([name])
//                  -> name, running | nil`, `_plugin_write(name, cmd) ->
//                  true | nil, err`, `_plugin_read(name) -> result | nil`,
//                  `_plugin_status(name) -> line | nil`, and
//                  `_plugin_picture(name [, opts]) -> true, w, h | nil,
//                  err`, which hands the plugin's worker a grey picture
//                  (one byte a pixel) of the camera session's latched
//                  frame, or with opts.image of an image of `_img_open` /
//                  `_img_scale`; opts.scale 1..4 reduces it first (without
//                  one: 2 for a source over a million pixels, else 1). The
//                  vtable gained `picture_take` and `picture_done` at its
//                  end, a plugin holds up to 8 working blocks (4 before),
//                  and the export table gained rintf.
//                  `_device_caps().plugin` = the ABI version;
//                  `_audio_plug_*` and `_device_caps().audioplug` are gone.
//                  The firmware has no QR decoder: `_cam_qr_scan` and
//                  `_cam_qr_poll` of level 16 are gone, and the QR Scanner
//                  app decodes with its own plugin (`qr.plugin.elf`).
//                  `_usb_tone` (the USB audio adapter's test tone) and
//                  `_sound_debug` (the sound pump's counters) are gone.
//                  ALSO this level, USB microphones (ESP-IDF 5 builds): a
//                  USB microphone is served by a driver module (the
//                  catalog's driver "uacmic") through the driver ABI's
//                  microphone socket, appended to the end of UsbHostApi
//                  (`mic_register`, `mic_unregister`, `mic_push`,
//                  `mic_gap`, `mic_lost`; UsbMicOps open, close,
//                  set_gain); the driver hands over 16 kHz mono
//                  (USB_MIC_RATE_HZ). While its stream is open the USB
//                  audio adapter's playback pauses (a session mutes
//                  playback anyway) and goes on when the stream closes.
//                  While attached it is one more
//                  capture input, the last, and the one sessions take from
//                  its arrival until it goes (then the input chosen before
//                  it is taken again). `_mic_input()` returns a third
//                  value, the USB microphone's input number (nil without
//                  one), and its count includes it; `_mic_set_gain` on it
//                  moves the microphone's own volume control (nil: none).
//                  A session on it ends when it goes or its stream fails
//                  (closed at the next `_mic_read`, `_mic_level` or
//                  `_mic_owner`; for a session being read, once its ring
//                  is empty), and `_mic_owner()` then returns nil and the
//                  reason. "No microphone" from
//                  `_mic_open`, `_mic_hold` and `_mic_ptt_arm` means none
//                  on the board and no USB microphone attached.
//                  `_device_caps().mic` is "usb" on a board without a
//                  microphone whose build takes USB microphones (the
//                  Heltec's), and `_device_caps().usb_mic` is true on every
//                  build that takes them. No ELF host_export.
//                  ALSO this level, protocol slots (radio/proto_slot.h,
//                  docs/PROTOCOL_ABI.md): every radio has one slot, with a
//                  saved choice and one running protocol: lora, wifi, ble,
//                  and cc1101, nrf24, nfc for the three radios of the
//                  T-Display P4's keyboard. One Lua surface serves them
//                  all: `_proto_slots()` -> { { slot, label, saved, active,
//                  running, live, chip }, ... }; `_proto_list(slot)` -> { {
//                  id, builtin }, ... }; `_proto_set(slot, id [, persist])`
//                  -> ok [, reason] (a live slot switches at once; the LoRa
//                  slot switches at a restart, reason "restart to apply");
//                  `_proto_launch_pause(slot, on)` stops a slot's protocol
//                  for one module run. They replace `_lora_proto`,
//                  `_lora_proto_set`, `_lora_proto_list`,
//                  `_lora_proto_info`, `_ble_proto_get`, `_ble_proto_set`,
//                  `_ble_proto_list`, `_ble_get_enabled`,
//                  `_ble_set_enabled`, `_ble_launch_pause`,
//                  `_wifi_get_enabled` and `_wifi_set_enabled`, which are
//                  gone (Lua: lib/protopick). WiFi is a slot whose built-in
//                  protocol "station" joins the saved networks ("none" =
//                  WiFi off). The settings file keys are `lora_protocol=`,
//                  `ble_protocol=`, `wifi_protocol=`, `cc1101_protocol=`,
//                  `nrf24_protocol=` and `nfc_protocol=`. A protocol module
//                  is `<id>.<slot>proto.elf` (`.rv32.elf` on the T-Display
//                  P4) in `L:/meshpunk/<slot>_protos/<id>/`; every slot's
//                  function table and host API start with the shared part
//                  in radio/proto_abi.h. Slot ABI versions: LoRa 4 and BLE
//                  2 (modules of the earlier layouts are refused), WiFi 1,
//                  the keyboard radios 1. Host calls that came with the
//                  slots: LoRa `radio_chip`, `radio_set_frequency`,
//                  `radio_standby_rx`; BLE `scan_open`, `scan_close`,
//                  `scan_start`, `scan_stop`, `scan_read` (the observer
//                  role is built in); WiFi `up`, `down`, `scan_start`,
//                  `scan_done`, `scan_read`; the keyboard radios `xfer` and
//                  their lines (`gdo_read`, `band_set`, `ce_set`,
//                  `irq_read`). The catalog token `slots` holds on firmware
//                  that has `_proto_slots`.
//                  ALSO this level, the cursor: `_trackball_mode_get()` and
//                  `_trackball_mode_set(n) -> n`: 0 = the trackball steps
//                  the focus and its click is Enter (as before), 1 = it
//                  moves an on-screen cursor and its click presses what is
//                  under it (1 only on a board with a trackball, else 0);
//                  `_cursor_speed_get()` and `_cursor_speed_set(n) -> n`,
//                  1..10, how far the cursor moves. Both saved, settings file
//                  keys `trackball_mode=` and `cursor_speed=`. A cursor
//                  press reaches apps as a touch does: a press of the
//                  pointer device at the cursor's point. The cursor's
//                  scroll target is the scrollable object last under it;
//                  it stays while the cursor is on something that does not
//                  scroll and outside it (the top bar above a list).
//                  Pushing the cursor past a screen edge with no button
//                  down scrolls the target as many pixels as the push.
//                  ALSO this level, the driver ABI's pointer socket:
//                  `input_pointer(dx, dy, wheel, buttons)` at the end of
//                  UsbHostApi, a mouse's state report, which moves the
//                  cursor on every board; its wheel scrolls the cursor's
//                  scroll target 40 px a notch. While a module runs, a mouse is
//                  the trackball to it: its motion and left-button presses
//                  add to `host_trackball_read`, its left button to
//                  `host_trackball_button`, and for a module that does not
//                  read the trackball its counts become arrow keys and its
//                  left button key 0x85; its right button is key 0x95 in
//                  every module. A driver that calls it declares
//                  abi USB_DRIVER_ABI_POINTER (2); the core loads drivers of
//                  abi 1 and 2, and a core that takes abi 1 only refuses
//                  them.
//                  ALSO this level, a keyboard's arrows in a text field:
//                  the driver ABI's `input_kbd_nav(up, down, left, right)`
//                  at the end of UsbHostApi (abi 2, USB_DRIVER_ABI_POINTER,
//                  with input_pointer) carries a keyboard's arrow steps,
//                  which the built-in USB keyboard sends (input_nav stays a
//                  pad's). While a text field has focus a keyboard's arrows
//                  move its text cursor (Up / Down only in a multi-line
//                  field; in a one-line field they step the focus); the
//                  T-Display P4 keyboard's arrows do the same. Inside a nav
//                  scope Tab and Shift+Tab move the focus to the next and
//                  previous item (wrapping when the scope's arrows wrap); a
//                  USB keyboard sends Shift+Tab to the UI as LV_KEY_PREV.
//                  ALSO this level, the screen copy (src/display/
//                  screen_out.h): a copy of what the panel shows, in PSRAM
//                  while a reader is open (two at most), fed by every panel
//                  write of the display backends; the first reader's open
//                  repaints the UI and has a game push its border pads
//                  again. The driver ABI's screen socket reads it:
//                  `screen_open`, `screen_close`, `screen_info`,
//                  `screen_take` and `screen_row` at the end of UsbHostApi
//                  (abi 2, USB_DRIVER_ABI_POINTER, with input_pointer); one
//                  display driver at a time, and a change wakes usb_task.
//                  ALSO this level, USB host channels: the driver ABI's
//                  `claim_endpoints(ifnum, alt, eps, n)` at the end of
//                  UsbHostApi (abi 2, USB_DRIVER_ABI_POINTER, with
//                  input_pointer) claims an interface with only the listed
//                  endpoints allocated; an allocated endpoint holds one of
//                  the controller's host channels (8 on the S3 boards, 16 on
//                  the T-Display P4), used or not. A driver whose start
//                  fails at a claim for want of a channel stays on its
//                  device and is probed and started again once a channel is
//                  free. `_usb_device()` gained `channels` = {total, in_use}
//                  and `devices[i].waiting` (a driver of the device waits
//                  for a channel). A device behind a hub that
//                  L:/meshpunk/usb_off lists (one "VVVV:PPPP name" a line,
//                  VID and PID in hex; USB Host writes the file) is refused
//                  whenever it enumerates: its hub port is disabled, it
//                  takes no channel, and `_usb_device().off` lists it. The
//                  firmware reads the file when host mode starts and at
//                  each `_usb_port_off`.
//                  ALSO this level, no USB pause for internal-flash writes:
//                  the driver ABI's `flash_guard_pending()` always returns
//                  false and the core calls no driver's busy/park/resume
//                  around a write; transfers stay in flight across it. A
//                  driver built for an earlier level-17 core with all three
//                  NULL was never paused there either.
//                  ALSO this level, a driver's own files: the driver ABI's
//                  `file_open` and `file_create` take a bare file name for
//                  a file in the driver's own folder, on the drive it is
//                  installed on (L:/usb_drivers/<driver> or
//                  S:/meshpunk/usb_drivers/<driver>). Paths an app gives a
//                  driver are as before: "S:/..." or "L:/..." to read,
//                  "S:/..." to create.
//                  ALSO this level, plugin ABI 4 (src/plugin/plugin_abi.h):
//                  the screen copy for plugins, `screen_open`,
//                  `screen_close`, `screen_info`, `screen_take` and
//                  `screen_row` at the end of the vtable, the same five as
//                  the driver ABI's screen socket (src/display/
//                  screen_out.h); a change wakes the worker's wait(). Then
//                  `png_encode(w, h, row, ctx, mode, out, cap)`, the
//                  screenshot writer's encoder (src/png565.h) in the
//                  picture modes PLUGIN_PNG_SHARP (a screenshot's bytes),
//                  _HALF (half width and height), _PAL (256 colours) and
//                  _HALFPAL. Screenshots are written by the same encoder:
//                  the same bytes as before, made about 1.5 times faster.
//                  Then the input calls: `input_open` / `input_close` (one
//                  source of src/input/input_ext.h per plugin), the USB
//                  driver ABI's input sockets (`input_key`,
//                  `input_set_held`, `input_nav`, `input_module_active`,
//                  `input_pointer`, `input_kbd_nav`, `input_mods`: a
//                  HidSink of them takes src/hid/hid_kbd.h), `input_touch`
//                  and `input_place`, a spot for the UI's cursor (new
//                  `input_ext_place`; the UI's wheel then scrolls what is
//                  under it, a module drops it). Then the network calls:
//                  `net_up`, `net_local_ip`, `net_listen`, `net_accept`,
//                  `net_send`, `net_recv`, `net_close` (TCP, the game
//                  sockets' contract, 4 per plugin); src/net_bridge.cpp
//                  keeps one socket table per owner, so a game's exit
//                  closes only the game's sockets. Then `hold(on)` (auto
//                  standby waits while a plugin holds; the screen timeout
//                  does not), `notice(text)` (notify_post: the bell's
//                  list, sound and blink) and `random(buf, n)`
//                  (esp_fill_random).
//                  The descriptor gains `lifetime` at its end:
//                  PLUGIN_LIFETIME_SESSION (an ABI 3 plugin's: unloaded
//                  when Lua goes down for a game) or _RESIDENT (stays
//                  through games, to `_plugin_unload` or a restart). One
//                  session plugin and one resident plugin can be loaded at
//                  once, each worker a task of its own; `_plugin_loaded()`
//                  without a name gives the session plugin.
//                  The loader takes plugins of ABI 3 and 4, and a loader
//                  that takes 3 only refuses a 4. `_device_caps().plugin`
//                  is 4.
//                  ALSO this level: the Lua global `_FIRST_START`, true in
//                  the Lua state the boot brings up and false in each one
//                  brought up after a game (nil on older firmware).
//                  ALSO this level, with LoRa protocol ABI 5 (an app checks
//                  for `_proto_switch_take`, nil on older firmware): the
//                  LoRa slot switches without a restart, with the Lua
//                  session down (`_proto_set("lora", id [, persist [,
//                  app]])` answers true, "switching"; the next session's
//                  `_proto_switch_take()` gives { slot, id, ok, reason,
//                  app }); `_proto_slots()` reports `live` true for every
//                  slot and gains `needs`; `_proto_launch_pause` refuses
//                  the LoRa slot (docs/PROTOCOL_ABI.md).
//                  ALSO this level: Back. Esc on any keyboard, and
//                  Shift+Backspace on the board's own keyboard, give the
//                  active window its back (main.cpp dispatch_back) and are
//                  not passed on as keys: the on-screen keyboard closes,
//                  else an open dropdown list closes, else the top nav
//                  scope's declared back runs, else the back button of its
//                  window is pressed (the one marked with
//                  LV_OBJ_FLAG_USER_1, else the first labelled Back, Close,
//                  Cancel, "<", "X", Home, Quit or Exit). `_nav_setup` and
//                  `_nav_push` take the declared back as one more optional
//                  argument (lib/nav: the `back` option of nav.replace and
//                  nav.push, and nav.back_button).
//                  ALSO this level: battery limits (src/power/battery.h).
//                  `_get_battery_mv()` returns the firmware's last reading
//                  plus the percent (a fuel gauge's, else a lithium cell's
//                  discharge curve, averaged over a minute; nil without a
//                  measurement) and outside power seen. `_device_caps().
//                  outside_power` says how the board tells it: "sensor" (a
//                  chip: Wio L2, T-Display P4), "voltage" (the reading's
//                  level: T-Deck, Heltec), "learning" (Heltec, until it has
//                  learned that level: only a computer on the USB port is
//                  seen), absent when it cannot. `_battery_limits_
//                  get()` -> warn %, power-off %; `_battery_limits_set(warn,
//                  off)` -> true, or false + why (warn 5-50, power off 0-30
//                  with 0 = never, warn at least 5 above). At the warn level
//                  a notification; at the power-off level for a minute a
//                  60 s countdown (outside power or charging ends it), a
//                  running game is asked to quit and standby ends, then the
//                  power menu's power off. The top bar shows that percent.
//                  ALSO this level, plugin ABI 4 gains `awake(on)` at the end
//                  of PluginHostApi: WiFi modem sleep off while a plugin
//                  holds it, given way to Bluetooth (src/radio/wifi_radio.h:
//                  every Bluetooth start reports first, modem sleep is back
//                  on before it; off again once the stack is down).
//                  ALSO this level: label long modes `LABEL_CONST.
//                  LONG_SCROLL_ONCE` (one pass for each new text, then while
//                  selected) and `LONG_SCROLL_FOCUS` (while selected), nil on
//                  older firmware; every scroll mode rests 1.5 s at each
//                  start, runs at 40 px/s and shows dots at rest; LVGL's
//                  animations stand still while the screen is dark.
//                  ALSO this level: boxes scroll. A scope given to
//                  `_nav_push` that is centred and as high as its content
//                  gets a max height of the screen less 4 px, unless it
//                  has one; with a single button it opens at its top. In
//                  every scope that scrolls, the keys bring what lies above
//                  the topmost focusable child, and below the lowest, into
//                  view. A scope with another one pushed over it stays
//                  where it is scrolled to, and `_nav_pop` gives the focus
//                  back to the child that had it (on older firmware the
//                  list under a box glides to its end, and the first child
//                  in view gets the focus). `preserve` moves nothing.
//                  ALSO this level: what became of a message we sent.
//                  `_store_chat_page_channel` / `_store_chat_page_dm` take
//                  our node name as an optional fifth argument; each of our
//                  own messages on the page then carries `repeats` (repeats
//                  heard, 0 included; nil on older firmware) and `outcome`
//                  (the last word saved for it, absent without one). A
//                  protocol package saves the word with the new export
//                  `mcs_append_msg_outcome`; MeshCore's are "not_heard",
//                  "delivered" and "failed". `_mesh_get_repeat_status` of
//                  the MeshCore package can also answer 4 (waiting for a
//                  repeat) and gained five more values: repeats heard,
//                  whether that can still change, the delivery ("waiting",
//                  "delivered", "failed" or nil), the try and the number of
//                  tries.
#define MESHPUNK_FW_API 17

// BLE companion protocol identity (reported in the DEVICE_INFO frame — see
// the meshcore package's ble_companion.cpp, which compiles against this
// header). Versioned separately from MESHPUNK_FW_API on purpose:
// this tracks what BLE client apps understand, not what store apps need.
#define MESHPUNK_FW_VER_CODE     13
#define MESHPUNK_FW_VERSION      "v1.19.0"
#define MESHPUNK_FW_BUILD_DATE   "3 Dec 2026"
