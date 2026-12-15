#pragma once

// ── Meshpunk protocol ABI: the part every slot shares ───────────────────────
// A protocol slot is one radio chip, one saved choice and one running
// protocol (docs/PROTOCOL_ABI.md). A protocol is either built into the
// firmware or a module elf loaded into the protocol pool. Every slot's
// function table starts with ProtoOps and every slot's host API starts with
// ProtoHost; what a slot adds follows them in that slot's own header
// (lora_proto_abi.h, ble_proto_abi.h, ...).
// Plain C: module builds include this header verbatim and have no Arduino
// headers.
//
// VERSIONING: each slot counts its own ABI version. Both structs of a slot
// are APPEND-ONLY from the version that introduced this header's layout. The
// slot engine (proto_slot.cpp) loads a module whose abi lies between the
// slot's lowest and highest supported version and refuses any other with a
// notice. The host API a module is handed carries the MODULE's abi in
// ProtoHost.abi; the module reads no field appended after that version.
//
// RULES for every slot:
//  - The firmware calls into a protocol only through its ProtoOps and the
//    functions it passed to lua_bind.
//  - init(), start(), loop(), stop() and flush() are called with the mesh
//    lock held, so none of them overlaps another. loop() runs on the mesh
//    task (Core 1) with bounded work per call. Protocols create no tasks and
//    install no interrupt handlers.
//  - A protocol on its slot's own task (a slot whose host API offers
//    own_task, called from start()): its loop() runs on that task (Core 1)
//    instead of the mesh task, and its loop() and bound Lua functions run
//    under the slot's lock instead of the mesh lock; flush() holds both.
//    Such a protocol shares no state with another protocol, does not touch
//    the LoRa radio and never calls mesh_lock() (the engine's lock order is
//    the mesh lock, then the slot lock), so the mesh task and it never wait
//    for each other; its loop() opens no file (a file opened from a Lua
//    function or from init, start or stop is fine). The task ends before
//    stop() and is asked for again by the next start().
//  - In a slot whose row sets unlocked_startstop (proto_slot.h), init(),
//    start() and stop() are called on the Lua task WITHOUT the mesh lock;
//    they still never overlap the protocol's loop() or flush(), which are
//    not called from before stop() until after start() returned true.
//  - lua_open(), lua_close() and lua_tick() are called on the task that runs
//    Lua (Core 0) WITHOUT the mesh lock: they use the Lua API, which can
//    raise an error past them, and lua_tick() may run Lua code. What they
//    share with loop() is the protocol's to guard, with the mesh_lock() /
//    mesh_unlock() exports; no Lua API call is made while a protocol holds
//    that lock.
//  - A function bound with lua_bind is called on the Lua task with the mesh
//    lock held, inside a protected call: it may use what loop() uses, and an
//    error it raises is passed on after the lock is released. The mesh task
//    waits while it runs.
//  - A module whose init() was called is unloaded only on the Lua task, with
//    the mesh lock held and none of its Lua-side calls in progress, so never
//    while its code runs.
//  - stop() leaves the slot's chip idle. start() after a stop() follows a
//    fresh init().
//  - A protocol reaches hardware and firmware services only through its
//    host API.
//
// DEPENDING ON ANOTHER PROTOCOL: a module that imports symbols from another
// protocol's module (the phone companion imports the MeshCore module's mesh)
// exports the dependency as a string and points ProtoOps.needs at it:
//     extern "C" const char proto_needs[] = "lora:meshcore@<build>";
// and the module it links against exports the build it is:
//     extern "C" const char proto_pair[] = "<build>";
// <build> is any string the two get from one build of their package (its
// build script makes it from the package's sources). The firmware reads
// `proto_needs` before it links the module: the protocol is selected only
// while that slot runs that protocol AND that module's `proto_pair` is the
// build named, and the module's imports that the firmware does not export
// are linked against that module and no other. A module that links against
// another one without naming its build is refused. A protocol that only
// requires another one to be active, and imports nothing from it, sets
// ProtoOps.needs alone ("<slot>:<id>", a build is optional there).

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// A Lua binding of a protocol: the lua_CFunction shape, with the lua_State*
// carried as void* so this header stays Lua-free.
typedef int (*ProtoLuaFn)(void* L);

// Shared host services. First member of every slot's host API struct.
typedef struct ProtoHost {
    uint32_t abi;                    // the loaded module's own abi version

    void     (*log)(const char* fmt, ...);   // one console line, prefixed with the slot's tag
    uint32_t (*clock_now)(void);     // device epoch seconds; 0 while the clock is not set
    uint32_t (*millis32)(void);
    void     (*delay_us)(uint32_t us);       // busy wait; more than 2000 waits 2000

    // The slot's protocol memory (PSRAM, proto_pool.h): the shared protocol
    // pool, or for the LoRa slot the block made for its module.
    void*    (*mem_alloc)(size_t size);
    void     (*mem_free)(void* p);

    void     (*notify_post)(const char* text);   // bell notification

    // VFS path of this protocol's data folder on the chosen mesh storage
    // (the card when the user selected it, else the internal drive).
    const char* (*data_dir)(void);

    // Bind the Lua global `name` to fn. Valid inside lua_open() only. A name
    // that is already a global is refused (logged). The firmware removes the
    // global when the protocol stops; a reference a script kept raises the
    // Lua error "<slot> protocol is not running". (Not named lua_register:
    // lua.h defines that as a macro.)
    void     (*lua_bind)(void* L, const char* name, ProtoLuaFn fn);
} ProtoHost;

// Input sockets a slot's host API may offer (the BLE slot from its version
// 3): the protocol's devices (keyboards, mice, pads) feed the input path
// the USB input drivers feed. The firmware gives each such slot one input
// source of its own (src/input/input_ext.h): its held keys, its pointer and
// its modifier levels, cleared whenever the slot's protocol stops. Every
// call from any of the protocol's calls (its loop() included), on any task.
//  - key: a key edge for the module that runs (only while module_active()):
//    the codes and edges of a game's input (as UsbHostApi.input_key).
//  - set_held: the keys held now for the UI, character codes 1-127, n =
//    how many (as UsbHostApi.input_set_held); replaces the previous set.
//  - nav: focus steps (a pad's d-pad, its select button as click).
//  - kbd_nav: a keyboard's arrow steps (they move a text field's cursor).
//  - pointer: a mouse's state report: dx right, dy down, wheel notches
//    (positive = away from the user), buttons held now (bit 0 left, 1
//    right, 2 middle).
//  - mods: modifier levels held now: bit 0 Shift, 1 Ctrl, 2 Alt, 3 Sym.
//  - module_active: a module runs and owns the input.
// The protocol releases what it holds in stop() (as a USB driver in its
// stop): key-up edges in a game, an empty held set, buttons up.
typedef struct ProtoInput {
    void (*key)(uint8_t code, bool pressed);
    void (*set_held)(const bool held[128], int n);
    void (*nav)(int up, int down, int left, int right, int click);
    void (*kbd_nav)(int up, int down, int left, int right);
    void (*pointer)(int dx, int dy, int wheel, uint32_t buttons);
    void (*mods)(uint32_t levels);
    bool (*module_active)(void);
} ProtoInput;

// The function table. First member of every slot's table struct; a slot
// whose protocols need nothing more uses it as its whole table. A module
// exports its table under the slot's symbol name (loraproto_ops,
// bleproto_ops, ...). A NULL function pointer means the protocol has nothing
// to do at that point; init and start must not be NULL.
typedef struct ProtoOps {
    uint32_t    abi;                 // the slot ABI version this protocol was built for
    const char* id;                  // lowercase [a-z0-9_], at most 23 characters; a module's
                                     // id is the name of its install folder
    const char* name;                // display name
    // "<slot>:<id>" of the protocol this one depends on (the phone companion:
    // "lora:meshcore"), or NULL. The engine selects the protocol only while
    // that one is active. A module that also imports from that protocol's
    // module points this at its exported `proto_needs` (see above).
    const char* needs;

    // host: the slot's host API (a struct whose first member is a ProtoHost).
    // dir: VFS path of the folder the module was loaded from; NULL for a
    // built-in protocol.
    bool (*init)(const void* host, const char* dir);
    bool (*start)(void);
    void (*loop)(void);
    void (*stop)(void);
    void (*flush)(void);             // persist state before a power-off or restart

    // Lua surface. lua_open: a Lua state is up and this protocol runs:
    // register bindings (through host->lua_bind in a slot that switches
    // while Lua runs). lua_close: that state is about to die, or the protocol
    // is stopping: drop every reference to it. lua_tick: called from the Lua
    // task (Core 0) on every pass of the main loop while the state is up.
    void (*lua_open)(void* L);
    void (*lua_close)(void);
    void (*lua_tick)(void* L);
} ProtoOps;

#ifdef __cplusplus
}
#endif
