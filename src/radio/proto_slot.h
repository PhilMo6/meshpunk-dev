#pragma once

#include "proto_abi.h"

// ── Protocol slots: selection, module loading and dispatch ──────────────────
// One engine for every protocol slot (proto_abi.h). A slot is described by a
// ProtoSlotDesc, registered once at boot by the slot's own file
// (lora_slot.cpp, ble_slot.cpp, ...). The engine keeps the saved choice, loads
// the chosen protocol's module into the protocol pool, runs it and switches
// it. It knows no chip: everything chip-specific is in the slot's host API
// and in the protocol.
//
// Boot flow (setup() in main.cpp):
//   1. the slots are registered (before the settings file is read);
//   2. the settings file gives each slot its saved choice
//      (proto_slot_set_saved through proto_slot_by_pref_key);
//   3. proto_slot_select(), the LoRa slot first: the saved choice is resolved
//      to a built-in or a module (load, ABI and id check, dependency check,
//      init). No other protocol is substituted for a choice that cannot run:
//      the slot holds nothing (its row's built-in "none" when it has one,
//      which leaves the chip asleep) and proto_slot_boot_notice() returns
//      why;
//   4. proto_slot_start(), the LoRa slot first;
//   5. the mesh task calls proto_slot_loop_all() on every pass.
// The engine calls a protocol's init, start, loop, stop and flush, and the
// functions it bound to Lua names, with the mesh lock held (MESH_LOCK is
// recursive), so a stop or a switch never overlaps a loop() on the other
// core. A row with unlocked_startstop has its protocols' init, start and
// stop called without that lock; the engine sets running false under the
// lock before stop(), sets it true under the lock only after start()
// returned true, and unloads a module under the lock, so those calls still
// never overlap the protocol's loop(). It calls lua_open, lua_close and
// lua_tick on the Lua task without that lock (proto_abi.h says why). A
// protocol on its slot's own task (proto_slot_own_task) has its loop() and
// bound Lua functions run under the slot's lock instead of the mesh lock.

struct ProtoSlot;   // one registered slot; owned by the engine

struct ProtoSlotDesc {
    const char* slot;          // slot name, lowercase: "lora", "ble", "wifi", ...
    const char* tag;           // console tag without brackets: "BLEPROTO"
    const char* label;         // the radio's name in notices: "BLE"
    const char* off_text;      // what a notice says the radio is without a protocol: "BLE off"
    const char* resume_fail_text;  // bell text when the slot does not come back after a module run
    const char* pref_key;      // key of the saved choice in the settings file: "ble_protocol"
    const char* dir;           // folder of the slot's modules on each drive: "/meshpunk/ble_protos"
                               // (a module is installed on the internal drive or on the SD
                               // card, the user's choice; the internal drive is looked at first)
    const char* elf_suffix;    // module file name ending before ELF_ARCH_EXT: ".bleproto"
    const char* export_sym;    // the module's exported table: "bleproto_ops"
    uint32_t    abi_min;       // module ABI versions this firmware loads, both ends included
    uint32_t    abi_max;
    void*       host_api;      // the slot's host API; its first member is a ProtoHost, whose
                               // abi the engine sets to the module's before init()
    const ProtoOps* const* builtins;   // NULL-terminated list of built-in protocols, or NULL.
                               // A built-in may have NULL init (not called). One whose id
                               // is "none" is what the slot holds whenever it holds no
                               // other protocol (it is started like any protocol); without
                               // one, such a slot is empty.
    const char* default_id;    // the choice when the settings file has none or an invalid one
    bool        standby_stops; // true: a standby stops the slot's protocol and the wake brings
                               // it back, and a power-off stops it; false: it runs through a
                               // standby and gets flush() only before a power-off
    bool        (*present)(void);      // the slot's chip answered at boot; NULL = always there
    void        (*selected)(const char* id);   // called with the id the slot is about to hold,
                               // before that protocol's init() (also a built-in, also
                               // "none"); NULL = nothing to do
    bool        runs_unstarted;        // true: a protocol whose start() failed keeps its loop(),
                               // its Lua surface and its lua_tick (the failure is logged
                               // and posted to the bell all the same)
    bool        unlocked_startstop;    // true: the row's selected and stopped hooks and its
                               // protocols' init(), start() and stop() are called without
                               // the mesh lock (a start that blocks for seconds must not
                               // hold the mesh task)
    void        (*stopped)(void);      // called right after the engine stops a protocol the
                               // slot holds (after its stop(), also when it has none: a
                               // switch, a standby, a module run, power-off) and after a
                               // start() that failed in a row without runs_unstarted, with
                               // the row's lock; NULL = nothing to do
    bool        own_block;             // true: the slot's module is loaded into a memory block
                               // made for it and returned at its unload (the LoRa block,
                               // proto_pool.h); false: into the shared protocol pool
    void        (*before_start)(void); // called right before every start() of a protocol the
                               // slot holds (a first start, a come-back), with the row's
                               // lock; NULL = nothing to do
    void        (*after_start)(void);  // called right after every start() that leaves the
                               // protocol running (it returned true, or false in a row with
                               // runs_unstarted), with the row's lock; NULL = nothing to do
    bool        lua_down;              // true: the slot's protocol is switched only while no Lua
                               // state exists (proto_slot_apply stores the request, the
                               // Core-0 loop runs it: proto_slot_switch_run), a stopped
                               // protocol of the slot is always unloaded, never started
                               // again (no launch pause, no resume), and protocols of other
                               // slots that depend on it are stopped for the switch and
                               // selected again after it; false: proto_slot_apply switches
                               // at once
};

// Register a slot. Call once per slot, before the settings file is read.
// Returns the slot, or NULL when the table is full (logged).
ProtoSlot* proto_slot_register(const ProtoSlotDesc* desc);

// Lookup. NULL when this device has no such slot.
ProtoSlot* proto_slot_find(const char* slot);
ProtoSlot* proto_slot_by_pref_key(const char* key);
int        proto_slot_count(void);
ProtoSlot* proto_slot_at(int index);            // registration order
const ProtoSlotDesc* proto_slot_desc(const ProtoSlot* s);

// The saved choice (what the settings file holds). set_saved cleans the id
// (lowercase [a-z0-9_], at most 23 characters; anything else becomes the
// slot's default_id) and starts nothing.
void        proto_slot_set_saved(ProtoSlot* s, const char* id);
const char* proto_slot_saved(const ProtoSlot* s);

// What the slot holds now. active is "none" for an empty slot.
const char*     proto_slot_active(const ProtoSlot* s);
bool            proto_slot_running(const ProtoSlot* s);
const ProtoOps* proto_slot_ops(const ProtoSlot* s);      // NULL for an empty slot
void*           proto_slot_module(const ProtoSlot* s);   // elf handle; NULL for a built-in or an empty slot

// Boot. select() resolves the saved choice (see the flow above) for a slot
// that holds nothing; with unpack_boot true (the boot unpacks the release's
// data pack and restarts, main.cpp pack_unpack_ahead) it loads no module and
// logs that. start() starts what select() produced; a failure is logged and
// posted to the bell ("<label> protocol '<id>' failed to start -
// <off_text>"). The switch of a lua_down slot (proto_slot_switch_run) uses
// the same two steps for its target and for the slots it selects again.
void proto_slot_select(ProtoSlot* s, bool unpack_boot);
void proto_slot_start(ProtoSlot* s);
// One-shot text of the slot's last failed select(), for notify_post once the
// notify system is up. NULL when that select was clean or the text was taken.
const char* proto_slot_boot_notice(ProtoSlot* s);

// Mesh task, every pass, with the mesh lock held: loop() of every running
// protocol, in registration order, except a protocol on its slot's own task.
void proto_slot_loop_all(void);

// What a slot's host API offers as own_task (proto_abi.h). Valid only while
// the slot's protocol runs its start(): with on true, once start() returned
// true the protocol's loop() runs on the slot's own task (Core 1, priority
// 3, a 2 ms wait between passes) under the slot's lock, and its bound Lua
// functions run under that lock in place of the mesh lock; flush() takes
// both, the mesh lock first. The task ends at every stop (a stop, a switch,
// a standby, a module run's pause) before the protocol's stop() is called,
// and the next start() asks again; a task that has not ended 5 s after it
// was told to (a loop() stuck) stops the firmware with abort(), since
// stop() and the unload would otherwise run under it. Refused (false,
// logged) outside start()
// and for a protocol whose ProtoOps.needs names another protocol. A task
// that cannot be created fails the start: the protocol's stop() is called
// and the start is logged and posted as failed.
bool proto_slot_own_task(ProtoSlot* s, bool on);

// Runtime of the current choice. stop: the protocol's stop(), its module
// stays loaded. resume: init() + start() again; true once it runs. Neither
// acts on a lua_down slot (logged; resume returns whether the slot runs): a
// stopped protocol of such a slot is never initialised again.
void proto_slot_stop(ProtoSlot* s);
bool proto_slot_resume(ProtoSlot* s);
// True while proto_slot_resume() runs the slot's init() and start() (the
// come-back after a standby or a launch pause); false at every other time.
// A protocol whose come-back differs from a first start reads it in start().
bool proto_slot_resuming(const ProtoSlot* s);

// Standby: enter stops every running slot whose row has standby_stops, from
// the last registered to the first, and remembers which ran; leave resumes
// those in registration order.
void proto_slot_standby_enter(void);
void proto_slot_standby_leave(void);

// Power-off: stop every running slot whose row has standby_stops, from the
// last registered to the first.
void proto_slot_stop_all_live(void);

// Before a power-off or restart: flush() of every protocol.
void proto_slot_flush_all(void);

// Change a slot's protocol. An id that is not 1 to 23 characters of
// [a-z0-9_] is refused with the reason "invalid id". A choice the slot holds
// already in its proper state changes nothing and returns true. A refusal
// found without the target's file (chip absent, another slot's protocol
// needs the current one) changes nothing, returns false and sets *reason.
// An apply reached from inside the slot's own protocol (one of its Lua
// bindings or its lua_tick is on the stack) is refused. Only a switch that
// succeeds changes the saved choice: persist true makes `id` the saved
// choice (the caller writes the settings file); persist false leaves it
// untouched. Launch-pause and standby marks of the slot are dropped by a
// switch.
// A slot whose row is not lua_down switches now: the current protocol is
// stopped and unloaded, and only then is the target loaded, checked,
// initialised and started (one module of the slot in the pool at a time); a
// refusal or failure there (unknown id, load failed, ABI out of range, id
// mismatch, dependency not active, init or start failed) leaves the slot
// empty or not running, returns false and sets *reason.
// A lua_down slot: the checks above, and the target is a built-in or has its
// module file on a drive ("unknown <label> protocol" otherwise); then the
// request is stored, *reason is "switching" and the result is true. Nothing
// has changed yet: proto_slot_switch_run() runs the request. `app` (may be
// NULL) is kept with the request and handed back with its result. A second
// request while one waits is refused ("a switch is waiting").
bool proto_slot_apply(ProtoSlot* s, const char* id, bool persist, const char** reason,
                      const char* app = nullptr);

// The switch of a lua_down slot. pending: a request waits. run: called on
// the Lua task while no Lua state exists (main.cpp loop(), between
// luaTearDown and luaBringUp); returns true when the slot's saved choice
// changed (the caller writes the settings file). In order:
//  1. every slot whose protocol's needs names the slot's current protocol is
//     stopped and unloaded, the last registered first;
//  2. the slot's protocol: stop(), the row's stopped hook, unload;
//  3. the target as at a boot: select (load, checks, the row's selected
//     hook, init()) and start (the row's hooks around start()). A target that
//     cannot run leaves the slot as a failed boot select does (its row's
//     built-in "none" when it has one), with that select's bell notice;
//     nothing else is substituted and the saved choice stays;
//  4. the slots of step 1, and every slot that holds nothing because its
//     saved choice needs the protocol the slot now runs, are selected and
//     started again as at a boot, from their saved choice, each with its
//     bell notice when it cannot run;
//  5. persist: the target becomes the saved choice when it runs.
// drop: the waiting request is not run (a USB drive or link session owns the
// hardware); its result is a refusal with the reason `why`, nothing changes.
// take: the result of the last run or drop, once: false when none waits.
struct ProtoSwitchResult {
    const char* slot;       // the slot's name
    char        id[24];     // the target
    bool        ok;         // the target runs
    char        reason[64]; // why not; "" when ok
    char        app[64];    // what proto_slot_apply was handed; "" for none
};
bool proto_slot_switch_pending(void);
bool proto_slot_switch_run(void);
void proto_slot_switch_drop(const char* why);
bool proto_slot_switch_take(ProtoSwitchResult* out);

// A module run (an ELF game) may pause a slot for its duration to free
// internal RAM. pause(true): stops the slot now and marks it to come back;
// returns whether it was running. pause(false): brings a marked slot back
// now; returns whether it runs. resume_all: called when a module run is
// over; a marked slot that does not come back posts its resume_fail_text.
// pause(true) reached from inside the slot's own protocol (one of its Lua
// bindings or its lua_tick is on the stack) stops nothing and returns false;
// so does pause(true) on a lua_down slot (logged).
bool proto_slot_launch_pause(ProtoSlot* s, bool on);
void proto_slot_launch_resume_all(void);

// The ids a slot can run: its built-ins, then each folder under the slot's
// dir whose name is an id (1 to 23 characters of [a-z0-9_]) and that holds a
// module for this CPU. "none" is not listed. Returns the count; cb may be
// NULL.
int proto_slot_list(const ProtoSlot* s, void (*cb)(const char* id, bool builtin, void* ctx), void* ctx);

// Lua. open_all: a Lua state is up and every binding of the firmware is
// registered: lua_open() of every running protocol, inside a protected call
// (a protocol whose lua_open raises an error gets a console line and a bell
// notice, and the names it had bound are removed). close_all: that state is
// about to die. tick_all: Core-0 loop, while the state is up.
// open(s, L): the same for one slot, for a protocol whose bindings must be in
// place before later firmware registrations (the LoRa slot: firmware bindings
// registered after it replace same-named ones of the protocol); open_all then
// opens the slots that are not open yet.
void proto_slot_lua_open(ProtoSlot* s, void* L);
void proto_slot_lua_open_all(void* L);
void proto_slot_lua_close_all(void);
void proto_slot_lua_tick_all(void* L);
// What a slot's ProtoHost.lua_bind calls. A name that is already a global is
// not bound (logged), so a protocol never replaces a firmware binding.
void proto_slot_lua_bind(ProtoSlot* s, void* L, const char* name, ProtoLuaFn fn);

// Services a slot's host API table can point at.
// The protocol's data folder: "<mount><mesh storage prefix>/<id>", created at
// the first call for the protocol the slot holds. (A slot whose host API has
// its own data_dir function, the LoRa slot, does not use it.)
const char* proto_slot_data_dir(ProtoSlot* s);
// Busy wait of at most 2000 microseconds.
void proto_host_delay_us(uint32_t us);
uint32_t proto_host_clock_now(void);
uint32_t proto_host_millis32(void);
