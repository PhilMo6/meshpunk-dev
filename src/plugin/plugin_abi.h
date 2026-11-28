// plugin_abi.h — the contract between the firmware and a plugin module
// ("<id>.plugin.elf" on Xtensa, "<id>.plugin.rv32.elf" on RISC-V): a
// position-independent ELF that an app loads beside Lua for a session
// (_plugin_load, plugin.cpp). One plugin at a time.
//
// The module exports one symbol, `plugin_ops` (a const PluginDesc). The
// firmware grants the memory blocks its `needs` declares all at once before
// init() (a refusal names the block that failed), runs worker() on a firmware
// task on core 1 below the mesh task, and frees the blocks after worker() has
// returned and deinit() has run. Memory the worker holds only part of the
// time comes from psram_alloc and goes back with psram_free. Every other
// service comes through the PluginHostApi vtable; the module imports only the
// symbols in plugin.cpp's export table (libc string/memory, formatting,
// libm).
//
// Threads: init() and status() run on the Lua task (core 0); worker() runs
// on the plugin task (core 1) and is the only caller of the mic_*, file_*,
// psram_* and picture_* calls. command/publish are the app channel (Lua <->
// worker).
//
// Versions: 3 is version 2 with the picture calls at the end of the vtable,
// eight working blocks (four before) and the names without "audio" (version
// 2: audio_plugin_abi.h, `audioplug_ops`, "<id>.audioplug.elf",
// `_audio_plug_*`).

#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define PLUGIN_ABI_VERSION 3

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

    // Worker: true once the firmware wants worker() to return (unload, Lua
    // teardown). Standby does not stop the worker: it ends a mic session in
    // progress (mic_session_open turns false) and the worker is frozen while
    // the device sleeps. wait() blocks until a command is queued, a picture
    // is handed over, the stop flag is set, or timeout_ms passes.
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
} PluginHostApi;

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
} PluginDesc;
