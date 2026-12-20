// plugin_abi.h — the contract between the firmware and a plugin module
// ("<id>.plugin.elf" on Xtensa, "<id>.plugin.rv32.elf" on RISC-V): a
// position-independent ELF that an app loads beside Lua (_plugin_load,
// plugin.cpp). Its lifetime (PluginDesc.lifetime, version 4) says whether
// the firmware unloads it on its own: a session plugin goes when Lua goes
// down for a game; a resident plugin stays through games, to _plugin_unload
// or a restart. One session plugin and one resident plugin can be loaded at
// once.
//
// The module exports one symbol, `plugin_ops` (a const PluginDesc). The
// firmware grants the memory blocks its `needs` declares all at once before
// init() (a refusal names the block that failed), runs worker() on a
// firmware task of its own on core 1 below the mesh task, and frees the
// blocks after worker() has returned and deinit() has run. Memory the worker
// holds only part of the time comes from psram_alloc and goes back with
// psram_free. Every other service comes through the PluginHostApi vtable;
// the module imports only the symbols in plugin.cpp's export table (libc
// string/memory, formatting, libm).
//
// Threads: init(), status() and deinit() run on the Lua task (core 0);
// worker() runs on the plugin's own task (core 1) and is the only caller of
// the mic_*, file_*, psram_*, picture_*, screen_*, png_encode, input_*,
// net_*, hold, notice and awake calls. command/publish are the app channel
// (Lua <-> worker). A host call finds its plugin by the task that makes it: the
// plugin's worker task, or the Lua task while it runs that plugin's init,
// status or deinit.
//
// Versions: 3 is version 2 with the picture calls at the end of the vtable,
// eight working blocks (four before) and the names without "audio" (version
// 2: audio_plugin_abi.h, `audioplug_ops`, "<id>.audioplug.elf",
// `_audio_plug_*`). 4 is version 3 with the screen calls, png_encode, the
// input calls, the network calls, hold, notice, random and awake at the end
// of the vtable and the lifetime at the end of the descriptor (a version 3 plugin
// is a session plugin). The loader takes plugins of versions
// PLUGIN_ABI_OLDEST up to PLUGIN_ABI_VERSION: the vtable only grows, so a
// version 3 plugin never reaches past the calls it knows. A firmware older
// than version 4 refuses a version 4 plugin (its loader takes exactly 3).

#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define PLUGIN_ABI_VERSION 4
#define PLUGIN_ABI_OLDEST  3

// Memory block kinds a plugin can ask for.
#define PLUGIN_MEM_NONE     0
#define PLUGIN_MEM_INTERNAL 1   // internal SRAM, DMA-capable (file_read targets)
#define PLUGIN_MEM_PSRAM    2

#define PLUGIN_MAX_BLOCKS   4
#define PLUGIN_MAX_WORK     8     // psram_alloc blocks held at once
#define PLUGIN_CMD_MAX      256   // bytes per app -> plugin command
#define PLUGIN_RESULT_MAX   1024  // bytes per plugin -> app result
#define PLUGIN_STATUS_MAX   96    // bytes of the status line, NUL included
#define PLUGIN_MAX_FILES    4     // files open at once

typedef struct {
    uint32_t bytes;   // 0 = slot unused
    uint8_t  kind;    // PLUGIN_MEM_*
} PluginBlock;

typedef struct {
    PluginBlock blocks[PLUGIN_MAX_BLOCKS];   // 16-byte aligned when granted
    uint32_t    worker_stack;                // bytes, internal SRAM
} PluginNeeds;

typedef struct PluginHostApi {
    uint32_t abi;                                   // == PLUGIN_ABI_VERSION

    // Log one line to the firmware console, prefixed with the plugin's name.
    void     (*log)(const char* fmt, ...);
    uint32_t (*ticks_ms)(void);
    void     (*delay_ms)(uint32_t ms);

    // Worker: true once the firmware wants worker() to return (_plugin_unload;
    // for a session plugin also Lua going down for a game). Standby does not
    // stop the worker: it ends a mic session in
    // progress (mic_session_open turns false) and the worker is frozen while
    // the device sleeps. wait() blocks until a command is queued, a picture
    // is handed over, the screen copy has a change for this plugin's reader
    // (version 4), the stop flag is set, or timeout_ms passes.
    bool     (*should_stop)(void);
    void     (*wait)(uint32_t timeout_ms);

    // Microphone: the session an app opened with _mic_open (mic_lua.cpp).
    // mic_read drains up to max samples (16 kHz mono s16) from its ring;
    // 0 when no session is open or the ring is empty. mic_dropped = samples
    // the ring lost to overflow this session.
    bool     (*mic_session_open)(void);
    size_t   (*mic_read)(int16_t* out, size_t max_samples);
    uint32_t (*mic_dropped)(void);

    // App channel. command(): the oldest queued command from
    // _plugin_write, copied into buf (truncated to cap); returns its
    // length, 0 when none is queued. publish(): queue one result for
    // _plugin_read (len <= PLUGIN_RESULT_MAX); false when the queue is
    // full.
    uint32_t (*command)(char* buf, uint32_t cap);
    bool     (*publish)(const char* data, uint32_t len);

    // Read-only files, "S:/..." or "L:/...". file_open returns a handle
    // 0..PLUGIN_MAX_FILES-1, or -1. file_read's buf must be internal RAM
    // (a PLUGIN_MEM_INTERNAL block): SD DMA cannot target PSRAM; a PSRAM
    // buf is refused with -1. file_read returns the bytes read (0 at end of
    // file), -1 on error.
    int      (*file_open)(const char* path);
    uint32_t (*file_size)(int h);
    bool     (*file_seek)(int h, uint32_t offset);
    int32_t  (*file_read)(int h, void* buf, uint32_t len);
    void     (*file_close)(int h);

    // Working memory. psram_alloc returns a 16-byte aligned PSRAM block, or
    // NULL when no free block is that large or PLUGIN_MAX_WORK blocks are
    // held; psram_largest is the largest size it could return now. The
    // firmware frees the blocks still held at unload.
    void*    (*psram_alloc)(uint32_t bytes);
    void     (*psram_free)(void* block);
    uint32_t (*psram_largest)(void);

    // Pictures: the grey picture an app handed over with _plugin_picture, one
    // byte a pixel (0 black .. 255 white), rows top to bottom, w * h bytes of
    // PSRAM. picture_take is true once for each picture, with it; from then
    // to picture_done the bytes are the worker's to read and to write, and
    // the app can hand over no other picture. False when none waits.
    bool     (*picture_take)(uint8_t** px, uint32_t* w, uint32_t* h);
    void     (*picture_done)(void);

    // Screen (version 4): the copy of what the panel shows
    // (src/display/screen_out.h), in the UI's current size, RGB565 with the
    // high byte first; the same five calls as the USB driver ABI's screen
    // socket. screen_open() gives this plugin one reader of the copy (false:
    // both readers are taken, or no PSRAM for the copy); while it is open, a
    // change wakes wait(). screen_take() hands out the next changed row: y,
    // its changed columns x0..x1 (inclusive) and the generation it belongs to
    // (a new one: read screen_info again; every row of it is marked).
    // screen_row(y): that row, w pixels; NULL when y is not below the
    // current height; valid until screen_close. A row written while it is
    // read is marked again. Take until screen_take() is false: the next
    // wake-up comes only for a change that finds nothing pending. The
    // firmware closes a reader the plugin left open once its worker has
    // returned.
    bool            (*screen_open)(void);
    void            (*screen_close)(void);
    bool            (*screen_info)(uint16_t* w, uint16_t* h, uint32_t* gen);
    bool            (*screen_take)(uint16_t* y, uint16_t* x0, uint16_t* x1, uint32_t* gen);
    const uint16_t* (*screen_row)(uint16_t y);

    // PNG (version 4): w x h pixels of big-endian RGB565 as a PNG, the
    // screenshot writer's encoder (src/png565.h) in one of the picture modes
    // PLUGIN_PNG_*, into out (cap bytes). row(ctx, y) gives the first pixel
    // of source row y (0..h-1), w pixels from there: a part of the screen
    // copy is screen_row(y) + x0. Returns the PNG's length; 0 when it does
    // not fit in cap, a row was NULL, or w or h is below the mode's minimum
    // (2 for the half modes). The firmware holds the encoder's scratch (about
    // 8 KB plus 3 bytes per pixel of width, PSRAM) from the first call to the
    // unload.
    uint32_t        (*png_encode)(uint16_t w, uint16_t h,
                                  const uint16_t* (*row)(void* ctx, uint16_t y), void* ctx,
                                  uint32_t mode, uint8_t* out, uint32_t cap);

    // Input (version 4): one source of the firmware's outside-input table
    // (src/input/input_ext.h) for this plugin. input_open() opens it (false:
    // every source is taken); the calls after it do nothing while it is
    // closed. input_close() frees it: its held keys, modifiers, pointer and
    // touch points no longer count; release a running module's keys first
    // (input_key edges), as hid_kbd_release_all does. The firmware closes a
    // source the plugin left open once its worker has returned.
    //  - input_key ... input_mods are the USB driver ABI's input sockets
    //    (src/usb/usb_driver_abi.h, the same meanings), so a HidSink filled
    //    with them takes src/hid/hid_kbd.h's keyboard translation.
    //  - input_touch: touch points, 0 to 2, in screen coordinates (the
    //    effective orientation, the screen copy's); n = 0 lifts them. They
    //    get what a finger gets, in the UI and in a module.
    //  - input_place: a spot for the UI's cursor, in the same coordinates:
    //    the cursor goes there before the pointer motion and wheel that
    //    come after it, so a wheel turn scrolls what is under the spot. A
    //    module's mouse drops it.
    bool     (*input_open)(void);
    void     (*input_close)(void);
    void     (*input_key)(uint8_t code, bool pressed);
    void     (*input_set_held)(const bool held[128], int n);
    void     (*input_nav)(int up, int down, int left, int right, int click);
    bool     (*input_module_active)(void);
    void     (*input_pointer)(int dx, int dy, int wheel, uint32_t buttons);
    void     (*input_kbd_nav)(int up, int down, int left, int right);
    void     (*input_mods)(uint32_t levels);
    void     (*input_touch)(int n, const int16_t* xs, const int16_t* ys);
    void     (*input_place)(int x, int y);

    // Network (version 4): TCP over WiFi or the P4's Ethernet
    // (src/net_bridge.h), this plugin's own sockets, NET_MAX_SOCKS (4) at
    // once, every one non-blocking: the worker polls them (wait() is not
    // woken by the network). net_up(): 1 while the link is up with an
    // address; net_local_ip(): that address, host order (192.168.1.5 =
    // 0xC0A80105), 0 while down. net_listen(port) -> a listening socket or
    // -1; net_accept(lsock, &ip, &port) -> a connected socket (Nagle off)
    // or -1 when nothing is pending, ip and port the peer's (either may be
    // NULL); net_send -> bytes accepted (may be short), 0 would-block, -1
    // closed or error; net_recv -> bytes, 0 none yet, -1 closed or error;
    // net_close frees one of the plugin's sockets. The firmware closes the
    // sockets a plugin left open once its worker has returned; a game's run
    // leaves them as they are. WiFi modem sleep stays as the board has it.
    int      (*net_up)(void);
    unsigned (*net_local_ip)(void);
    int      (*net_listen)(int port);
    int      (*net_accept)(int lsock, unsigned* ip, int* port);
    int      (*net_send)(int sock, const void* data, int len);
    int      (*net_recv)(int sock, void* buf, int max);
    void     (*net_close)(int sock);

    // Standby and notices (version 4). hold(true): auto standby waits while
    // this plugin holds; the screen timeout still runs (input from the
    // plugin's source counts as activity, as a keyboard's does).
    // hold(false) ends the hold; when no plugin holds any more, the idle
    // time starts again from then. The firmware ends a hold at the unload.
    // notice(text): a line for the bell's list with the notification's
    // sound and blink (src/notify.h notify_post).
    void     (*hold)(bool on);
    void     (*notice)(const char* text);

    // Random bytes (version 4): n bytes from the hardware random number
    // generator (esp_fill_random; true random while WiFi or Bluetooth
    // runs), for challenges and keys.
    void     (*random)(void* buf, uint32_t n);

    // WiFi at full speed (version 4). awake(true): this plugin holds a
    // keep-awake, so WiFi modem sleep is off while it holds and the
    // Bluetooth stack is down (src/radio/wifi_radio.h: Bluetooth starts as
    // always, modem sleep comes back on before it, and is off again once
    // it stops). awake(false) gives it back; a repeated call counts once;
    // the firmware gives it back at the unload. Returns whether modem
    // sleep is off now (false with awake(false), while Bluetooth runs, or
    // with WiFi down), so a repeated awake(true) reads the state.
    bool     (*awake)(bool on);
} PluginHostApi;

// png_encode's picture modes (version 4).
#define PLUGIN_PNG_SHARP   0   // every pixel, truecolour: a screenshot's bytes
#define PLUGIN_PNG_HALF    1   // every other pixel of every other row (w/2 x h/2)
#define PLUGIN_PNG_PAL     2   // every pixel, 256 colours (RGB332)
#define PLUGIN_PNG_HALFPAL 3   // both

// PluginDesc.lifetime (version 4).
#define PLUGIN_LIFETIME_SESSION  0   // unloaded by _plugin_unload, or when Lua goes down for a game
#define PLUGIN_LIFETIME_RESIDENT 1   // stays through games: unloaded by _plugin_unload or a restart

typedef struct {
    uint32_t    abi;     // == PLUGIN_ABI_VERSION
    const char* name;    // short id for logs and for the app's calls, e.g. "stt"
    PluginNeeds needs;

    // Lua task. blocks[i] = the granted block for needs.blocks[i] (NULL for
    // unused slots). false = refuse the load (reason logged by the plugin).
    bool (*init)(const PluginHostApi* api, void* const* blocks);
    // Plugin task (core 1, below the mesh task): returns when
    // api->should_stop() is true.
    void (*worker)(const PluginHostApi* api);
    // Lua task: one status line, NUL-terminated, at most n bytes.
    void (*status)(char* out, uint32_t n);
    // Lua task, after worker() returned; the blocks are freed after it.
    void (*deinit)(const PluginHostApi* api);

    // Version 4: PLUGIN_LIFETIME_*. The loader reads it from a version 4
    // plugin only: a version 3 plugin's descriptor ends above.
    uint32_t lifetime;
} PluginDesc;
