#include "proto_slot.h"

#include <Arduino.h>
#include <ctype.h>
#include <string.h>
#include <FS.h>
#include <LittleFS.h>
#include <esp_heap_caps.h>
#include <esp_rom_sys.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include "proto_pool.h"         // proto_pool_free_bytes
#include "../elf_host.h"        // elf_proto_load/unload/lookup, ELF_ARCH_EXT
#include "../meshpunk_sync.h"   // SLog, MESH_LOCK, sd_spi_take
#include "../notify.h"
#include "../mesh_store.h"      // mstore::storage, mstore::prefix
#include "../storage/sd_dev.h"  // sd_dev_fs
#include "../usb_manager.h"     // UsbFlashGuardIf
#include "../meshpunk_main.h"   // host_rtc, sd_mounted
#include <helpers/ArduinoHelpers.h>   // VolatileRTCClock

extern "C" {
#include <lua.h>
#include <lauxlib.h>
}

// ── The slot engine ─────────────────────────────────────────────────────────
// A table of at most PROTO_SLOT_MAX slots, filled by proto_slot_register()
// in registration order. A slot's state (about 700 bytes, strings included)
// is one PSRAM block allocated at its registration and never freed, so only
// the table of pointers and the two records of a lua_down slot's switch
// (about 260 bytes) are internal RAM. The engine allocates nothing else.
//
// Tasks:
//  - The mesh task (Core 1) calls proto_slot_loop_all() only, with the mesh
//    lock already held. A protocol's device_reboot runs on the mesh task and
//    reaches proto_slot_flush_all() only. Neither touches Lua.
//  - Every engine function that touches the Lua state is called on the task
//    that runs Lua (the Arduino loop task, Core 0): proto_slot_lua_open and
//    the three proto_slot_lua_*_all calls, proto_slot_lua_bind (from a protocol's
//    lua_open), and stop, resume, apply, the switch run, start, standby enter
//    and leave, launch pause and resume. Their callers are setup(), loop(),
//    standby_run(), system_shutdown() and Lua bindings, all on that task.
//  - Registration, the saved choice, select and the listing are called from
//    setup() and Lua bindings on the same task.
//  - proto_slot_data_dir runs wherever the protocol calls its host API's
//    data_dir.
//
// Locks: init, start, stop, flush and a protocol's bound Lua functions run
// with MESH_LOCK held, so they never overlap the protocol's loop() on the
// mesh task. MESH_LOCK is recursive. loop() runs under the lock the mesh
// task holds. lua_open, lua_close and lua_tick run on the Lua task without
// MESH_LOCK: the Lua API can raise an error through them, and an error that
// left with the lock held would keep the mesh task out for good. A module
// whose init() was called is unloaded on the Lua task with MESH_LOCK held (no
// loop() in progress) and the slot's call depth zero (none of its Lua-side
// calls on the stack): by proto_slot_apply, by proto_slot_switch_run, and by
// proto_slot_select after a failed init(). A module that acquire() refuses before any of its code ran
// is unloaded there, without the lock. A card
// access takes the SPI lock inside the mesh lock (MESH, then SPI); the module
// search on the card takes the SPI lock alone. A row's selected and stopped
// hooks run with MESH_LOCK held.
// A row with unlocked_startstop: its selected and stopped hooks and its
// protocols' init, start and stop run without MESH_LOCK (row_lock() takes
// the lock only for the other rows). running is set false under MESH_LOCK
// before stop() and true under MESH_LOCK only after start() returned true,
// so loop() runs neither during those calls nor during init().
//
// A protocol on its slot's own task (proto_slot_own_task, from its start()):
// its loop() runs on the slot task (Core 1, priority 3), not on the mesh
// task, under the slot's recursive lock, with a 2 ms wait between passes.
// Its bound Lua functions run under the slot lock in place of MESH_LOCK;
// flush takes both, MESH_LOCK first. init, start and stop keep the row's
// lock: the slot task is created after start() returned true and has ended
// before stop() is called (running false first, then the task is told to
// quit and waited for), so neither overlaps its loop(). The slot task takes
// no other lock, so a wait for it under MESH_LOCK cannot deadlock. Lock
// order everywhere: MESH_LOCK, then the slot lock.
//
// A row whose builtins include one with the id "none" never leaves its slot
// empty: wherever a slot without it holds nothing, the slot holds that
// built-in, which is initialised and started like any protocol.

#define PROTO_SLOT_MAX       8
#define PROTO_SLOT_LUA_NAMES 24

struct ProtoSlot {
    const ProtoSlotDesc* desc;
    char            saved[24];       // the saved choice (settings file)
    char            active[24];      // what the slot holds; "none" when empty
    char            loaded_id[24];   // id of the protocol whose code the slot holds,
                                     // set before its init(); "none" when there is none
    const ProtoOps* ops;             // NULL when empty
    void*           mod;             // elf handle; NULL for a built-in or an empty slot
    bool            running;         // started; also after a failed start() in a
                                     // runs_unstarted row
    bool            launch_paused;   // stopped by proto_slot_launch_pause, to come back
    bool            standby_ran;     // ran when proto_slot_standby_enter stopped it
    bool            resuming;        // proto_slot_resume is running init() and start()
    bool            notice_taken;    // proto_slot_boot_notice returned the notice
    char            notice[160];     // bell notice of the last select when it failed; "" when clean
    ProtoSlot*      refused_slot;    // the last select refused the saved choice because it needs
    char            refused_dep[24]; // the protocol refused_dep in refused_slot; NULL / "" otherwise
    char            reason[64];      // a formatted apply refusal reason
    char            install_dir[96]; // VFS folder of the loaded module; "" without one
    char            data_dir[128];   // proto_slot_data_dir result
    char            data_dir_id[24]; // the id data_dir was built for; "" before the first call
    uint32_t        lua_gen;         // bumped whenever the protocol's Lua globals go away
    const char*     lua_names[PROTO_SLOT_LUA_NAMES];   // registered globals (module strings)
    int             lua_count;
    bool            lua_opened;      // lua_open ran for the current protocol
    bool            lua_open_ran;    // lua_open ran on the state that is up, also when it
                                     // raised an error; proto_slot_lua_open_all skips the slot
    bool            lua_failed;      // lua_open raised an error on the state that is up: the
                                     // protocol's lua_tick is not called on that state
    int             call_depth;      // engine calls into the protocol in progress on the Lua task
    SemaphoreHandle_t lock;          // the slot lock (recursive), for a protocol on the slot task
    bool            in_start;        // the protocol's start() is running (own_task is allowed)
    bool            own_task_want;   // the protocol asked for the slot task in this start()
    bool            own_task;        // the slot task exists and runs the protocol's loop()
    TaskHandle_t    task;            // the slot task; NULL when none
    volatile bool   task_quit;       // the slot task is told to end
    SemaphoreHandle_t task_done;     // given by the slot task as it ends
};

static ProtoSlot* s_slots[PROTO_SLOT_MAX];
static int        s_count = 0;
static void*     s_L = nullptr;      // the Lua state that is up, else NULL

// The switch of a lua_down slot: the request proto_slot_apply stored (s NULL
// when none waits) and the result of the last proto_slot_switch_run (taken
// once). Both are read and written on the Lua task only.
struct SwitchRequest {
    ProtoSlot* s;
    char       id[24];
    bool       persist;
    char       app[64];
};
static SwitchRequest     s_switch_req;
static ProtoSwitchResult s_switch_res;
static bool              s_switch_res_waits = false;

static const char* const kNone = "none";

static bool is_none(const char* id) { return strcmp(id, kNone) == 0; }

static void copy_id(char* dst, const char* src) {
    strncpy(dst, src, 23);
    dst[23] = '\0';
}

// A protocol id: 1 to 23 characters of [a-z0-9_].
static bool id_valid(const char* id) {
    if (!id || !*id) return false;
    size_t n = 0;
    for (const char* c = id; *c; c++, n++) {
        const char ch = *c;
        if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_')) return false;
    }
    return n <= 23;
}

// Lowercase [a-z0-9_], at most 23 characters. An invalid character or an
// empty result gives `fallback` (NULL = "none").
static void clean_id(const char* id, const char* fallback, char* out) {
    char buf[24];
    size_t n = 0;
    if (id) {
        for (const char* c = id; *c && n < sizeof(buf) - 1; c++) {
            char ch = (char)tolower((unsigned char)*c);
            if ((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_') {
                buf[n++] = ch;
            } else { n = 0; break; }
        }
    }
    buf[n] = '\0';
    copy_id(out, n ? buf : (fallback ? fallback : kNone));
}

// MESH_LOCK around init, start and stop, for a row without
// unlocked_startstop; nothing for a row with it.
static void row_lock(const ProtoSlot* s) {
    if (!s->desc->unlocked_startstop) MESH_LOCK();
}

static void row_unlock(const ProtoSlot* s) {
    if (!s->desc->unlocked_startstop) MESH_UNLOCK();
}

// running, written under MESH_LOCK (the mesh task reads it in
// proto_slot_loop_all under that lock).
static void set_running(ProtoSlot* s, bool on) {
    MESH_LOCK();
    s->running = on;
    MESH_UNLOCK();
}

// The lock a protocol's bound Lua functions run under: the slot lock for a
// protocol on the slot task (own: s->own_task, read once by the caller),
// else MESH_LOCK. own_task changes only on the Lua task, where these are
// called.
static void call_lock(ProtoSlot* s, bool own) {
    if (own) xSemaphoreTakeRecursive(s->lock, portMAX_DELAY);
    else MESH_LOCK();
}

static void call_unlock(ProtoSlot* s, bool own) {
    if (own) xSemaphoreGiveRecursive(s->lock);
    else MESH_UNLOCK();
}

// ── The slot task ───────────────────────────────────────────────────────────

#define SLOT_TASK_STACK 4096
#define SLOT_TASK_PRIO  3
#define SLOT_TASK_CORE  1
// The longest wait for the task to end at a stop: one loop() pass, which can
// hold a Bluetooth host call waiting up to 2 s on an unresponsive controller.
#define SLOT_TASK_WAIT_MS 5000

static void slot_task_body(void* arg) {
    ProtoSlot* s = (ProtoSlot*)arg;
    while (!s->task_quit) {
        xSemaphoreTakeRecursive(s->lock, portMAX_DELAY);
        if (s->running && s->ops && s->ops->loop) s->ops->loop();
        xSemaphoreGiveRecursive(s->lock);
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    SLog.printf("[%s] slot task ended, %u bytes of stack never used\n", s->desc->tag,
                (unsigned)uxTaskGetStackHighWaterMark(nullptr));
    xSemaphoreGive(s->task_done);
    vTaskDelete(nullptr);
}

// The protocol's start(), with own_task allowed while it runs. A protocol
// that asked for the slot task gets it when start() returned true; a task
// that cannot be created stops the protocol again (its stop(), logged), and
// the start counts as failed. The row's before_start hook runs ahead of
// start(), its after_start hook after a start() that leaves the protocol
// running (true, or false in a runs_unstarted row). The caller holds
// row_lock().
static bool start_protocol(ProtoSlot* s) {
    s->own_task_want = false;
    if (s->desc->before_start) s->desc->before_start();
    s->in_start = true;
    bool ok = s->ops->start();
    s->in_start = false;
    if ((ok || s->desc->runs_unstarted) && s->desc->after_start) s->desc->after_start();
    if (!ok || !s->own_task_want) {
        s->own_task_want = false;
        return ok;
    }
    s->task_quit = false;
    xSemaphoreTake(s->task_done, 0);   // a give left from an earlier task's end
    TaskHandle_t t = nullptr;
    if (xTaskCreatePinnedToCore(slot_task_body, s->desc->tag, SLOT_TASK_STACK, s, SLOT_TASK_PRIO,
                                &t, SLOT_TASK_CORE) != pdPASS) {
        SLog.printf("[%s] '%s': no RAM for the slot task (%u bytes of stack)\n", s->desc->tag,
                    s->active, (unsigned)SLOT_TASK_STACK);
        s->own_task_want = false;
        if (s->ops->stop) s->ops->stop();
        return false;
    }
    s->task = t;
    s->own_task = true;
    return true;
}

// Ends the slot task, if there is one: told to quit, then waited for (one
// pass of loop() at most). Called after running was set false and before
// the protocol's stop(). A task that does not end in time is a protocol
// stuck inside loop(): going on would run its stop() and unload its code
// under it, so the firmware stops there, loudly (logged, then abort: the
// panic record names it at the next boot).
static void task_end(ProtoSlot* s) {
    if (!s->own_task) return;
    s->task_quit = true;
    if (xSemaphoreTake(s->task_done, pdMS_TO_TICKS(SLOT_TASK_WAIT_MS)) != pdTRUE) {
        // Written straight to the console (SLog is queued; abort follows).
        esp_rom_printf("[%s] '%s': the slot task did not end within %u ms: its loop() is stuck\n",
                       s->desc->tag, s->active, (unsigned)SLOT_TASK_WAIT_MS);
        abort();
    }
    s->task = nullptr;
    s->own_task = false;
    s->own_task_want = false;
}

bool proto_slot_own_task(ProtoSlot* s, bool on) {
    if (!s->in_start) {
        SLog.printf("[%s] own_task: called outside start(), refused\n", s->desc->tag);
        return false;
    }
    if (on && s->ops && s->ops->needs) {
        SLog.printf("[%s] own_task: '%s' depends on %s, refused\n", s->desc->tag, s->active,
                    s->ops->needs);
        return false;
    }
    s->own_task_want = on;
    return true;
}

static ProtoSlot* find_slot_n(const char* name, size_t len) {
    for (int i = 0; i < s_count; i++) {
        const char* sn = s_slots[i]->desc->slot;
        if (strlen(sn) == len && strncmp(sn, name, len) == 0) return s_slots[i];
    }
    return nullptr;
}

// ── Registration and lookup ─────────────────────────────────────────────────

ProtoSlot* proto_slot_register(const ProtoSlotDesc* desc) {
    if (s_count >= PROTO_SLOT_MAX) {
        SLog.printf("[%s] slot table full (%d slots), slot '%s' not registered\n",
                    desc->tag, PROTO_SLOT_MAX, desc->slot);
        return nullptr;
    }
    ProtoSlot* s = (ProtoSlot*)heap_caps_calloc(1, sizeof(ProtoSlot),
                                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s) {
        SLog.printf("[%s] no PSRAM for slot '%s' (%u bytes), not registered\n",
                    desc->tag, desc->slot, (unsigned)sizeof(ProtoSlot));
        return nullptr;
    }
    s->lock = xSemaphoreCreateRecursiveMutex();
    s->task_done = xSemaphoreCreateBinary();
    if (!s->lock || !s->task_done) {
        SLog.printf("[%s] no RAM for slot '%s' locks, not registered\n", desc->tag, desc->slot);
        if (s->lock) vSemaphoreDelete(s->lock);
        if (s->task_done) vSemaphoreDelete(s->task_done);
        heap_caps_free(s);
        return nullptr;
    }
    s_slots[s_count++] = s;
    s->desc = desc;
    clean_id(nullptr, desc->default_id, s->saved);
    copy_id(s->active, kNone);
    copy_id(s->loaded_id, kNone);
    return s;
}

ProtoSlot* proto_slot_find(const char* slot) {
    return find_slot_n(slot, strlen(slot));
}

ProtoSlot* proto_slot_by_pref_key(const char* key) {
    for (int i = 0; i < s_count; i++) {
        ProtoSlot* s = s_slots[i];
        if (s->desc->pref_key && strcmp(s->desc->pref_key, key) == 0) return s;
    }
    return nullptr;
}

int proto_slot_count(void) { return s_count; }

ProtoSlot* proto_slot_at(int index) {
    return (index >= 0 && index < s_count) ? s_slots[index] : nullptr;
}

const ProtoSlotDesc* proto_slot_desc(const ProtoSlot* s) { return s->desc; }

void proto_slot_set_saved(ProtoSlot* s, const char* id) {
    clean_id(id, s->desc->default_id, s->saved);
}

const char*     proto_slot_saved(const ProtoSlot* s)   { return s->saved; }
const char*     proto_slot_active(const ProtoSlot* s)  { return s->active; }
bool            proto_slot_running(const ProtoSlot* s) { return s->running; }
const ProtoOps* proto_slot_ops(const ProtoSlot* s)     { return s->ops; }
void*           proto_slot_module(const ProtoSlot* s)  { return s->mod; }

// ── Lua surface ─────────────────────────────────────────────────────────────

// The C function behind every global a protocol registers. Upvalues: the slot
// (light userdata), the slot's Lua generation at registration (integer), the
// protocol's function (light userdata).
static int slot_trampoline(lua_State* L) {
    ProtoSlot* s = (ProtoSlot*)lua_touserdata(L, lua_upvalueindex(1));
    lua_Integer gen = lua_tointeger(L, lua_upvalueindex(2));
    ProtoLuaFn fn = (ProtoLuaFn)lua_touserdata(L, lua_upvalueindex(3));
    if (!s->running || (lua_Integer)s->lua_gen != gen)
        return luaL_error(L, "%s protocol is not running", s->desc->slot);
    int nargs = lua_gettop(L);
    lua_pushcfunction(L, (lua_CFunction)fn);
    lua_insert(L, 1);
    s->call_depth++;
    const bool own = s->own_task;
    call_lock(s, own);
    // An error raised inside fn returns here as a status, so the lock is
    // always released before it propagates.
    int status = lua_pcall(L, nargs, LUA_MULTRET, 0);
    call_unlock(s, own);
    s->call_depth--;
    if (status != LUA_OK) return lua_error(L);
    return lua_gettop(L);
}

void proto_slot_lua_bind(ProtoSlot* s, void* L, const char* name, ProtoLuaFn fn) {
    if (s->lua_count >= PROTO_SLOT_LUA_NAMES) {
        SLog.printf("[%s] lua_bind: no room for '%s'\n", s->desc->tag, name);
        return;
    }
    lua_State* ls = (lua_State*)L;
    // A name that is a global already (a firmware binding, another
    // protocol's) is left as it is.
    const bool taken = lua_getglobal(ls, name) != LUA_TNIL;
    lua_pop(ls, 1);
    if (taken) {
        SLog.printf("[%s] lua_bind: '%s' is already a global, not bound\n", s->desc->tag, name);
        return;
    }
    lua_pushlightuserdata(ls, s);
    lua_pushinteger(ls, (lua_Integer)s->lua_gen);
    lua_pushlightuserdata(ls, (void*)fn);
    lua_pushcclosure(ls, slot_trampoline, 3);
    lua_setglobal(ls, name);
    s->lua_names[s->lua_count++] = name;
}

// The value on top of the stack is a closure proto_slot_lua_bind made for s.
static bool is_slot_closure(lua_State* L, const ProtoSlot* s) {
    if (lua_tocfunction(L, -1) != slot_trampoline) return false;
    if (!lua_getupvalue(L, -1, 1)) return false;
    const bool own = lua_touserdata(L, -1) == (const void*)s;
    lua_pop(L, 1);
    return own;
}

// The names the protocol bound are removed from the state that is up (a
// global that no longer holds the engine's closure for this slot is left as
// it is), the names (strings inside the module) are forgotten, and every
// closure made for the protocol so far raises "<slot> protocol is not
// running". Then the protocol's lua_close(), without the mesh lock.
static void lua_surface_close(ProtoSlot* s) {
    if (s_L) {
        lua_State* ls = (lua_State*)s_L;
        for (int i = 0; i < s->lua_count; i++) {
            lua_getglobal(ls, s->lua_names[i]);
            const bool own = is_slot_closure(ls, s);
            lua_pop(ls, 1);
            if (own) {
                lua_pushnil(ls);
                lua_setglobal(ls, s->lua_names[i]);
            }
        }
    }
    s->lua_count = 0;
    s->lua_gen++;
    if (s->lua_opened && s->ops && s->ops->lua_close) {
        s->call_depth++;
        s->ops->lua_close();
        s->call_depth--;
    }
    s->lua_opened = false;
}

// Stack index 1: the slot (light userdata). Runs its protocol's lua_open().
static int lua_open_thunk(lua_State* L) {
    ProtoSlot* s = (ProtoSlot*)lua_touserdata(L, 1);
    s->ops->lua_open(L);
    return 0;
}

// lua_open() of the slot's protocol on the state that is up, without the mesh
// lock, inside a protected call: an error it raises comes back as a status,
// is logged and posted to the bell, and the names bound by then are removed.
static void lua_surface_open(ProtoSlot* s) {
    if (!s_L || !s->ops || !s->ops->lua_open) return;
    s->lua_failed = false;
    lua_State* ls = (lua_State*)s_L;
    lua_pushcfunction(ls, lua_open_thunk);
    lua_pushlightuserdata(ls, s);
    s->call_depth++;
    const int status = lua_pcall(ls, 1, 0, 0);
    s->call_depth--;
    s->lua_opened = true;
    s->lua_open_ran = true;
    if (status != LUA_OK) {
        const char* msg = lua_tostring(ls, -1);
        SLog.printf("[%s] '%s' lua_open failed: %s\n", s->desc->tag, s->active, msg ? msg : "?");
        lua_pop(ls, 1);
        char nbuf[128];
        snprintf(nbuf, sizeof(nbuf), "%s protocol '%s': its Lua functions failed to register",
                 s->desc->label, s->active);
        notify_post(nbuf);
        lua_surface_close(s);
        s->lua_failed = true;
    }
}

void proto_slot_lua_open(ProtoSlot* s, void* L) {
    s_L = L;
    if (s->running && !s->lua_open_ran) lua_surface_open(s);
}

void proto_slot_lua_open_all(void* L) {
    s_L = L;
    for (int i = 0; i < s_count; i++) {
        ProtoSlot* s = s_slots[i];
        if (s->running && !s->lua_open_ran) lua_surface_open(s);
    }
}

void proto_slot_lua_close_all(void) {
    // The state is about to die: no global is touched.
    for (int i = 0; i < s_count; i++) {
        ProtoSlot* s = s_slots[i];
        s->lua_count = 0;
        s->lua_gen++;
        if (s->lua_opened && s->ops && s->ops->lua_close) s->ops->lua_close();
        s->lua_opened = false;
        s->lua_open_ran = false;
        s->lua_failed = false;
    }
    s_L = nullptr;
}

void proto_slot_lua_tick_all(void* L) {
    for (int i = 0; i < s_count; i++) {
        ProtoSlot* s = s_slots[i];
        if (!s->running || !s->ops || !s->ops->lua_tick || s->lua_failed) continue;
        s->call_depth++;
        s->ops->lua_tick(L);
        s->call_depth--;
    }
}

// ── Acquiring a protocol ────────────────────────────────────────────────────

enum AcqResult {
    ACQ_OK,
    ACQ_NOT_INSTALLED,
    ACQ_LOAD,
    ACQ_TOO_NEW,
    ACQ_TOO_OLD,
    ACQ_ID,
    ACQ_NEEDS,
    ACQ_PAIR,
    ACQ_CHIP,
};

struct Acquired {
    const ProtoOps* ops;        // NULL for "none"
    void*           mod;        // NULL for "none" and a built-in
    char            path[160];  // drive form of the module file; "built-in" for a built-in
    char            dir[96];    // VFS form of the module's folder; "" for a built-in
    char            dep_id[24];     // NEEDS: the id of the protocol it needs
    char            dep_label[24];  // NEEDS: the label of the slot that protocol belongs in
    ProtoSlot*      dep_slot;       // NEEDS: that slot; NULL when the device has none of that name
    char            needs_seen[48]; // the module's proto_needs its imports were linked by; "" when
                                    // the load asked for none
    AcqResult       link_refusal;   // why acquire_resolve refused the link; ACQ_OK when it did not
};

// First non-directory entry of fs:<folder> whose name ends with `ending`;
// false when there is none. On the card the caller holds the SPI lock.
static bool find_in_folder(fs::FS& fs, const char* folder, const char* ending,
                           char* out, size_t out_sz) {
    const size_t elen = strlen(ending);
    out[0] = '\0';
    File root = fs.open(folder);
    if (!root || !root.isDirectory()) return false;
    File e = root.openNextFile();
    while (e) {
        if (!e.isDirectory()) {
            const char* base = e.name();
            const char* slash = strrchr(base, '/');
            if (slash) base = slash + 1;
            const size_t blen = strlen(base);
            if (blen >= elen && strcmp(base + blen - elen, ending) == 0) {
                strncpy(out, base, out_sz - 1);
                out[out_sz - 1] = '\0';
                break;
            }
        }
        e = root.openNextFile();
    }
    root.close();
    return out[0] != '\0';
}

// The module file (<elf_suffix><ELF_ARCH_EXT>) of <id> for row d, in
// LittleFS:<dir>/<id>, then, when the card mounted at boot, in the card's
// <dir>/<id>. *card: it was found on the card. False when there is none.
static bool find_module_file(const ProtoSlotDesc* d, const char* id, char* out, size_t out_sz,
                             bool* card) {
    char folder[96];
    snprintf(folder, sizeof(folder), "%s/%s", d->dir, id);
    char ending[48];
    snprintf(ending, sizeof(ending), "%s%s", d->elf_suffix, ELF_ARCH_EXT);
    *card = false;
    if (find_in_folder(LittleFS, folder, ending, out, out_sz)) return true;
    if (!sd_mounted) return false;
    sd_spi_take();
    const bool found = find_in_folder(sd_dev_fs(), folder, ending, out, out_sz);
    sd_spi_release();
    *card = found;
    return found;
}

// The row's built-in whose id is "none", or NULL.
static const ProtoOps* builtin_none(const ProtoSlotDesc* d) {
    for (const ProtoOps* const* b = d->builtins; b && *b; b++) {
        if ((*b)->id && is_none((*b)->id)) return *b;
    }
    return nullptr;
}

static AcqResult acquire_fail(ProtoSlot* s, Acquired* a, AcqResult r) {
    elf_proto_unload(a->mod, s->desc->tag, s->desc->own_block);
    a->mod = nullptr;
    a->ops = nullptr;
    return r;
}

// needs = "<slot>:<id>" or "<slot>:<id>@<build>", read for slot s. ACQ_OK
// when another slot of that name holds the protocol <id> and, when a build is
// named, that protocol's module exports the same string as `proto_pair`.
// ACQ_NEEDS when no such slot holds <id>; ACQ_PAIR when the build differs or
// that module exports none. *named: the slot it names, NULL when there is no
// such slot. a's dep_id and dep_label are filled either way.
static AcqResult needs_check(const ProtoSlot* s, const char* needs, Acquired* a, ProtoSlot** named) {
    const char* colon = strchr(needs, ':');
    ProtoSlot* needed = colon ? find_slot_n(needs, (size_t)(colon - needs)) : nullptr;
    const char* dep = colon ? colon + 1 : needs;
    const char* at = strchr(dep, '@');
    size_t idlen = at ? (size_t)(at - dep) : strlen(dep);
    if (idlen > sizeof(a->dep_id) - 1) idlen = sizeof(a->dep_id) - 1;
    memcpy(a->dep_id, dep, idlen);
    a->dep_id[idlen] = '\0';
    if (needed) {
        copy_id(a->dep_label, needed->desc->label);
    } else {
        size_t n = colon ? (size_t)(colon - needs) : 0;
        if (n > sizeof(a->dep_label) - 1) n = sizeof(a->dep_label) - 1;
        memcpy(a->dep_label, needs, n);
        a->dep_label[n] = '\0';
    }
    *named = needed;
    a->dep_slot = needed;
    if (!needed || needed == s || strcmp(needed->active, a->dep_id) != 0) return ACQ_NEEDS;
    if (at) {
        const char* have = (const char*)elf_proto_lookup(needed->mod, "proto_pair");
        if (!have || strcmp(have, at + 1) != 0) return ACQ_PAIR;
    }
    return ACQ_OK;
}

// One console line for a needs_check refusal of the module at a->path.
static void log_needs_refusal(const ProtoSlot* s, const Acquired* a, const char* needs,
                              AcqResult r, const ProtoSlot* named) {
    if (r == ACQ_PAIR) {
        const char* have = named ? (const char*)elf_proto_lookup(named->mod, "proto_pair") : nullptr;
        SLog.printf("[%s] %s: built against '%s'; the installed %s protocol is build '%s'\n",
                    s->desc->tag, a->path, needs, a->dep_id, have ? have : "(none)");
    } else {
        SLog.printf("[%s] %s: needs '%s' (active: '%s')\n", s->desc->tag, a->path, needs,
                    named ? named->active : "no such slot");
    }
}

struct LinkCtx {
    ProtoSlot* s;
    Acquired*  a;
};

// elf_proto_load's resolve for an acquire: called once, at the module's first
// import that the firmware does not export, with the table abi and the
// proto_needs string read from the module before it is linked. Returns the
// module of the protocol proto_needs names. A refusal is recorded in
// a->link_refusal and returns NULL, which fails the load.
static void* acquire_resolve(const char* needs, uint32_t abi, void* ctx) {
    LinkCtx* lc = (LinkCtx*)ctx;
    ProtoSlot* s = lc->s;
    Acquired* a = lc->a;
    const ProtoSlotDesc* d = s->desc;
    if (abi != 0 && abi > d->abi_max) {
        SLog.printf("[%s] %s: abi %u, firmware supports up to %u\n", d->tag, a->path,
                    (unsigned)abi, (unsigned)d->abi_max);
        a->link_refusal = ACQ_TOO_NEW;
        return nullptr;
    }
    if (abi != 0 && abi < d->abi_min) {
        SLog.printf("[%s] %s: abi %u, firmware supports %u and newer\n", d->tag, a->path,
                    (unsigned)abi, (unsigned)d->abi_min);
        a->link_refusal = ACQ_TOO_OLD;
        return nullptr;
    }
    if (!needs) {
        SLog.printf("[%s] %s: imports a symbol the firmware does not export and exports no proto_needs\n",
                    d->tag, a->path);
        return nullptr;
    }
    strncpy(a->needs_seen, needs, sizeof(a->needs_seen) - 1);
    a->needs_seen[sizeof(a->needs_seen) - 1] = '\0';
    ProtoSlot* named = nullptr;
    const AcqResult nr = needs_check(s, needs, a, &named);
    if (nr != ACQ_OK) {
        log_needs_refusal(s, a, needs, nr, named);
        a->link_refusal = nr;
        return nullptr;
    }
    // A module that is linked against another module names that module's
    // build: the two are one build or they are not linked.
    if (!strchr(needs, '@')) {
        SLog.printf("[%s] %s: proto_needs '%s' names no build of the %s protocol (<slot>:<id>@<build>)\n",
                    d->tag, a->path, needs, a->dep_id);
        a->link_refusal = ACQ_PAIR;
        return nullptr;
    }
    return named->mod;
}

// Resolves a clean id to a protocol for slot s: a built-in (the row's
// built-ins are matched first, "none" included), "none" (no protocol), or a
// module loaded into the protocol pool and checked. On a refusal nothing stays
// loaded and one console line says why (elf_proto_load logs its own).
static AcqResult acquire(ProtoSlot* s, const char* id, Acquired* a) {
    const ProtoSlotDesc* d = s->desc;
    a->ops = nullptr;
    a->mod = nullptr;
    a->path[0] = '\0';
    a->dir[0] = '\0';
    a->dep_id[0] = '\0';
    a->dep_label[0] = '\0';
    a->dep_slot = nullptr;
    a->needs_seen[0] = '\0';
    a->link_refusal = ACQ_OK;

    for (const ProtoOps* const* b = d->builtins; b && *b; b++) {
        if ((*b)->id && strcmp((*b)->id, id) == 0) {
            a->ops = *b;
            snprintf(a->path, sizeof(a->path), "built-in");
            return ACQ_OK;
        }
    }

    if (is_none(id)) return ACQ_OK;

    if (d->present && !d->present()) {
        SLog.printf("[%s] '%s' selected but the %s chip was not found\n", d->tag, id, d->label);
        return ACQ_CHIP;
    }

    char file[64];
    bool card = false;
    if (!find_module_file(d, id, file, sizeof(file), &card)) {
        SLog.printf("[%s] '%s' requested but no %s%s in L:%s/%s or S:%s/%s — %s\n",
                    d->tag, id, d->elf_suffix, ELF_ARCH_EXT, d->dir, id, d->dir, id,
                    d->off_text);
        return ACQ_NOT_INSTALLED;
    }
    snprintf(a->path, sizeof(a->path), "%s:%s/%s/%s", card ? "S" : "L", d->dir, id, file);
    snprintf(a->dir, sizeof(a->dir), "%s%s/%s", card ? "/sd" : "/littlefs", d->dir, id);

    // Imports the firmware's export table lacks are linked against the module
    // of the protocol the module names in proto_needs (acquire_resolve).
    LinkCtx lc = { s, a };
    const void* ops_raw = nullptr;
    uint32_t file_abi = 0;
    a->mod = elf_proto_load(a->path, d->export_sym, acquire_resolve, &lc, d->tag, d->own_block,
                            &file_abi, &ops_raw);
    if (!a->mod) {
        if (a->link_refusal != ACQ_OK) return a->link_refusal;
        // A module of an ABI version this firmware does not load may fail
        // before its table can be checked below (an import the firmware
        // lacks, a rule of its version it does not follow): the version its
        // file names says which.
        if (file_abi && file_abi < d->abi_min) {
            SLog.printf("[%s] %s: abi %u, firmware supports %u and newer\n", d->tag, a->path,
                        (unsigned)file_abi, (unsigned)d->abi_min);
            return ACQ_TOO_OLD;
        }
        if (file_abi > d->abi_max) {
            SLog.printf("[%s] %s: abi %u, firmware supports up to %u\n", d->tag, a->path,
                        (unsigned)file_abi, (unsigned)d->abi_max);
            return ACQ_TOO_NEW;
        }
        return ACQ_LOAD;
    }
    const ProtoOps* ops = (const ProtoOps*)ops_raw;

    if (ops->abi > d->abi_max) {
        SLog.printf("[%s] %s: abi %u, firmware supports up to %u\n", d->tag, a->path,
                    (unsigned)ops->abi, (unsigned)d->abi_max);
        return acquire_fail(s, a, ACQ_TOO_NEW);
    }
    if (ops->abi < d->abi_min) {
        SLog.printf("[%s] %s: abi %u, firmware supports %u and newer\n", d->tag, a->path,
                    (unsigned)ops->abi, (unsigned)d->abi_min);
        return acquire_fail(s, a, ACQ_TOO_OLD);
    }
    if (!ops->id || strcmp(ops->id, id) != 0) {
        SLog.printf("[%s] %s: id '%s' does not match install dir '%s'\n", d->tag, a->path,
                    ops->id ? ops->id : "(null)", id);
        return acquire_fail(s, a, ACQ_ID);
    }

    // A module linked through proto_needs carries the same string in its
    // table.
    if (a->needs_seen[0] && (!ops->needs || strcmp(ops->needs, a->needs_seen) != 0)) {
        SLog.printf("[%s] %s: proto_needs '%s' and the table's needs '%s' differ\n", d->tag, a->path,
                    a->needs_seen, ops->needs ? ops->needs : "(null)");
        return acquire_fail(s, a, ACQ_LOAD);
    }
    // The table's needs holds for every module, also one that imports
    // nothing from the protocol it names.
    if (ops->needs) {
        ProtoSlot* named = nullptr;
        const AcqResult nr = needs_check(s, ops->needs, a, &named);
        if (nr != ACQ_OK) {
            log_needs_refusal(s, a, ops->needs, nr, named);
            return acquire_fail(s, a, nr);
        }
    }

    if (!ops->init || !ops->start) {
        SLog.printf("[%s] %s: init or start is missing\n", d->tag, a->path);
        return acquire_fail(s, a, ACQ_LOAD);
    }

    a->ops = ops;
    return ACQ_OK;
}

// The row's selected hook with id, then init() of a's protocol with the
// slot's host API stamped at the protocol's abi (a built-in with NULL init is
// not called and counts as initialised). The caller holds row_lock().
static bool init_acquired(ProtoSlot* s, const Acquired* a, const char* id) {
    if (s->desc->selected) s->desc->selected(id);
    copy_id(s->loaded_id, id);
    if (!a->ops->init) return true;
    if (s->desc->host_api) ((ProtoHost*)s->desc->host_api)->abi = a->ops->abi;
    if (a->ops->init(s->desc->host_api, a->mod ? a->dir : nullptr)) return true;
    copy_id(s->loaded_id, kNone);
    return false;
}

// The slot holds a's protocol (initialised, not started).
static void hold_acquired(ProtoSlot* s, const Acquired* a, const char* id) {
    s->ops = a->ops;
    s->mod = a->mod;
    copy_id(s->active, id);
    if (a->mod) {
        strncpy(s->install_dir, a->dir, sizeof(s->install_dir) - 1);
        s->install_dir[sizeof(s->install_dir) - 1] = '\0';
    } else {
        s->install_dir[0] = '\0';
    }
}

// For a slot that holds nothing: the row's selected hook with "none", and the
// row's built-in "none" initialised and held (not started) when the row has
// one; without one the slot stays empty. Takes row_lock().
static void hold_none(ProtoSlot* s) {
    Acquired a;
    acquire(s, kNone, &a);   // the row's built-in "none", or no protocol
    row_lock(s);
    if (!a.ops) {
        if (s->desc->selected) s->desc->selected(kNone);
    } else if (init_acquired(s, &a, kNone)) {
        hold_acquired(s, &a, kNone);
    } else {
        SLog.printf("[%s] built-in 'none': init failed\n", s->desc->tag);
    }
    row_unlock(s);
}

// ── Boot ────────────────────────────────────────────────────────────────────

static void set_boot_notice(ProtoSlot* s, AcqResult r, const char* id, const Acquired* a) {
    const char* lab = s->desc->label;
    const char* off = s->desc->off_text;
    switch (r) {
    case ACQ_NOT_INSTALLED:
        snprintf(s->notice, sizeof(s->notice), "%s protocol '%s' is not installed - %s", lab, id, off);
        break;
    case ACQ_LOAD:
        snprintf(s->notice, sizeof(s->notice), "%s protocol '%s': elf load failed - %s", lab, id, off);
        break;
    case ACQ_TOO_NEW:
        snprintf(s->notice, sizeof(s->notice), "%s protocol '%s': needs newer firmware - %s", lab, id, off);
        break;
    case ACQ_TOO_OLD:
        snprintf(s->notice, sizeof(s->notice),
                 "%s protocol '%s': built for an older firmware, update it in the App Library - %s",
                 lab, id, off);
        break;
    case ACQ_ID:
        snprintf(s->notice, sizeof(s->notice),
                 "%s protocol '%s': package id mismatch, reinstall it - %s", lab, id, off);
        break;
    case ACQ_NEEDS:
        snprintf(s->notice, sizeof(s->notice), "%s '%s' needs the %s protocol - %s",
                 lab, id, a->dep_id, off);
        break;
    case ACQ_PAIR:
        snprintf(s->notice, sizeof(s->notice),
                 "%s protocol '%s' does not match the installed %s protocol: reinstall the %s package - %s",
                 lab, id, a->dep_id, a->dep_id, off);
        break;
    case ACQ_CHIP:
        snprintf(s->notice, sizeof(s->notice), "%s chip not found - %s", lab, off);
        break;
    case ACQ_OK:
        break;
    }
}

static const char* acquire_reason(ProtoSlot* s, AcqResult r, const Acquired* a);

// The select of `id` for a slot that holds nothing: resolved (acquire),
// initialised and held, not started. A choice that cannot run leaves the
// slot with its row's built-in "none" when it has one (initialised, not
// started), sets the bell notice and, with `reason`, the short reason
// proto_slot_apply gives for the same refusal. Returns whether the slot
// holds `id`.
static bool select_id(ProtoSlot* s, const char* id, const char** reason) {
    copy_id(s->active, kNone);
    s->notice[0] = '\0';
    s->notice_taken = false;
    s->refused_slot = nullptr;
    s->refused_dep[0] = '\0';
    if (reason) *reason = nullptr;

    Acquired a;
    AcqResult r = acquire(s, id, &a);
    if (r != ACQ_OK) {
        set_boot_notice(s, r, id, &a);
        if (reason) *reason = acquire_reason(s, r, &a);
        if (r == ACQ_NEEDS && a.dep_slot && strcmp(id, s->saved) == 0) {
            // What the saved choice waits for: a switch of that slot to that
            // protocol selects this slot again (proto_slot_switch_run).
            s->refused_slot = a.dep_slot;
            copy_id(s->refused_dep, a.dep_id);
        }
        hold_none(s);
        return false;
    }
    // "none" in a row without a built-in "none".
    if (!a.ops) {
        hold_none(s);
        return true;
    }

    row_lock(s);
    bool ok = init_acquired(s, &a, id);
    if (ok) hold_acquired(s, &a, id);
    row_unlock(s);
    if (!ok) {
        SLog.printf("[%s] %s: init failed\n", s->desc->tag, a.path);
        snprintf(s->notice, sizeof(s->notice), "%s protocol '%s': init failed - %s",
                 s->desc->label, id, s->desc->off_text);
        if (reason) *reason = "init failed";
        if (a.mod) {
            MESH_LOCK();
            elf_proto_unload(a.mod, s->desc->tag, s->desc->own_block);
            MESH_UNLOCK();
        }
        // The built-in "none" whose own init failed is not initialised again.
        if (!is_none(id)) hold_none(s);
        return false;
    }
    if (a.mod) {
        // a.path is the drive form: its first character is the drive letter.
        SLog.printf("[%s] active: %s (%s) from %c:, pool %uB free\n", s->desc->tag, s->active,
                    a.ops->name ? a.ops->name : "", a.path[0],
                    (unsigned)(s->desc->own_block ? proto_lora_free_bytes() : proto_pool_free_bytes()));
    } else {
        SLog.printf("[%s] active: %s (%s)\n", s->desc->tag, s->active,
                    a.ops->name ? a.ops->name : "");
    }
    return true;
}

void proto_slot_select(ProtoSlot* s, bool unpack_boot) {
    if (unpack_boot) {
        copy_id(s->active, kNone);
        SLog.printf("[%s] active: none this boot ('%s' selected) - the data pack unpacks first, then a restart\n",
                    s->desc->tag, s->saved);
        hold_none(s);
        return;
    }
    select_id(s, s->saved, nullptr);
}

const char* proto_slot_boot_notice(ProtoSlot* s) {
    if (!s->notice[0] || s->notice_taken) return nullptr;
    s->notice_taken = true;
    return s->notice;
}

// start() of the protocol the slot holds, as a select left it. A protocol
// that runs gets its Lua surface on the state that is up (with no state up,
// the next bring-up opens it). A failed start() is logged and posted to the
// bell; a row without runs_unstarted then runs its stopped hook. Returns
// false when start() returned false; true for an empty slot.
static bool start_held(ProtoSlot* s) {
    if (!s->ops) return true;
    row_lock(s);
    const bool ok = start_protocol(s);
    // A runs_unstarted row keeps a protocol whose start() failed running:
    // its loop(), its Lua surface and its lua_tick.
    const bool runs = ok || s->desc->runs_unstarted;
    if (runs) set_running(s, true);
    else if (s->desc->stopped) s->desc->stopped();
    row_unlock(s);
    if (!ok) {
        SLog.printf("[%s] '%s' start failed - %s\n", s->desc->tag, s->active, s->desc->off_text);
        char nbuf[128];
        snprintf(nbuf, sizeof(nbuf), "%s protocol '%s' failed to start - %s",
                 s->desc->label, s->active, s->desc->off_text);
        notify_post(nbuf);
    }
    if (runs) lua_surface_open(s);
    return ok;
}

void proto_slot_start(ProtoSlot* s) {
    start_held(s);
}

// ── Run, stop, resume ───────────────────────────────────────────────────────

void proto_slot_loop_all(void) {
    for (int i = 0; i < s_count; i++) {
        ProtoSlot* s = s_slots[i];
        // A protocol on its slot task runs its loop() there.
        if (s->own_task) continue;
        if (s->running && s->ops && s->ops->loop) s->ops->loop();
    }
}

void proto_slot_stop(ProtoSlot* s) {
    if (!s->ops) return;
    if (s->desc->lua_down) {
        SLog.printf("[%s] stop refused: the slot's protocol stops only at a switch\n", s->desc->tag);
        return;
    }
    lua_surface_close(s);
    row_lock(s);
    set_running(s, false);
    task_end(s);
    if (s->ops->stop) s->ops->stop();
    if (s->desc->stopped) s->desc->stopped();
    row_unlock(s);
}

bool proto_slot_resume(ProtoSlot* s) {
    if (!s->ops) return false;
    if (s->running) return true;
    if (s->desc->lua_down) {
        SLog.printf("[%s] resume refused: a stopped protocol of this slot is not started again\n",
                    s->desc->tag);
        return false;
    }
    row_lock(s);
    if (s->desc->selected) s->desc->selected(s->active);
    copy_id(s->loaded_id, s->active);
    if (s->desc->host_api) ((ProtoHost*)s->desc->host_api)->abi = s->ops->abi;
    s->resuming = true;
    // A built-in with NULL init is started alone.
    bool ok = (!s->ops->init || s->ops->init(s->desc->host_api, s->mod ? s->install_dir : nullptr)) &&
              start_protocol(s);
    s->resuming = false;
    if (ok) set_running(s, true);
    else if (s->desc->stopped) s->desc->stopped();
    row_unlock(s);
    if (ok) lua_surface_open(s);
    else    SLog.printf("[%s] '%s' resume failed\n", s->desc->tag, s->active);
    return ok;
}

bool proto_slot_resuming(const ProtoSlot* s) { return s->resuming; }

// Last registered first: a slot registered later stops before the ones
// registered before it; proto_slot_standby_leave brings it back after them.
void proto_slot_standby_enter(void) {
    for (int i = s_count - 1; i >= 0; i--) {
        ProtoSlot* s = s_slots[i];
        if (!s->desc->standby_stops) continue;
        s->standby_ran = s->running;
        if (s->running) proto_slot_stop(s);
    }
}

void proto_slot_standby_leave(void) {
    for (int i = 0; i < s_count; i++) {
        ProtoSlot* s = s_slots[i];
        if (!s->standby_ran) continue;
        s->standby_ran = false;
        proto_slot_resume(s);
    }
}

// Last registered first, as proto_slot_standby_enter.
void proto_slot_stop_all_live(void) {
    for (int i = s_count - 1; i >= 0; i--) {
        ProtoSlot* s = s_slots[i];
        if (s->running && s->desc->standby_stops) proto_slot_stop(s);
    }
}

void proto_slot_flush_all(void) {
    MESH_LOCK();
    for (int i = 0; i < s_count; i++) {
        ProtoSlot* s = s_slots[i];
        if (!s->ops || !s->ops->flush) continue;
        // An unlocked_startstop row's init, start and stop run without this
        // lock: its protocol is flushed only while it runs (running is false
        // from before stop() until after start() returned true).
        if (s->desc->unlocked_startstop && !s->running) continue;
        // The slot lock keeps it apart from a loop() on the slot task.
        xSemaphoreTakeRecursive(s->lock, portMAX_DELAY);
        s->ops->flush();
        xSemaphoreGiveRecursive(s->lock);
    }
    MESH_UNLOCK();
}

// ── Switching ───────────────────────────────────────────────────────────────

// The reason proto_slot_apply returns for an acquire refusal r (a text in
// s->reason when it names something).
static const char* acquire_reason(ProtoSlot* s, AcqResult r, const Acquired* a) {
    switch (r) {
    case ACQ_NOT_INSTALLED:
        snprintf(s->reason, sizeof(s->reason), "unknown %s protocol", s->desc->label);
        return s->reason;
    case ACQ_NEEDS:
        snprintf(s->reason, sizeof(s->reason), "needs a different %s protocol running",
                 a->dep_label);
        return s->reason;
    case ACQ_PAIR:
        snprintf(s->reason, sizeof(s->reason), "does not match the installed %s protocol",
                 a->dep_id);
        return s->reason;
    case ACQ_LOAD:    return "elf load failed";
    case ACQ_TOO_NEW: return "needs newer firmware";
    case ACQ_TOO_OLD: return "built for an older firmware";
    case ACQ_ID:      return "package id mismatch";
    case ACQ_CHIP:    return "chip not found";
    case ACQ_OK:      break;
    }
    return nullptr;
}

// needs ("<slot>:<id>" or "<slot>:<id>@<build>", proto_abi.h) names the
// protocol `id` of the slot named `slot`.
static bool needs_names(const char* needs, const char* slot, const char* id) {
    const size_t sl = strlen(slot);
    if (strncmp(needs, slot, sl) != 0 || needs[sl] != ':') return false;
    const char* nid = needs + sl + 1;
    const char* at = strchr(nid, '@');
    const size_t nl = at ? (size_t)(at - nid) : strlen(nid);
    return nl == strlen(id) && strncmp(nid, id, nl) == 0;
}

// The protocol the slot holds is stopped (its Lua surface closed, running
// false, the slot task ended, its stop(), the row's stopped hook) and its
// module unloaded; the slot then holds nothing. A come-back mark set for
// the protocol that leaves does not act on what the slot holds next. Called
// on the Lua task with the slot's call depth zero.
static void drop_current(ProtoSlot* s) {
    const ProtoSlotDesc* d = s->desc;
    lua_surface_close(s);
    row_lock(s);
    set_running(s, false);
    task_end(s);
    if (s->ops && s->ops->stop) s->ops->stop();
    if (s->ops && d->stopped) d->stopped();
    MESH_LOCK();
    s->ops = nullptr;
    copy_id(s->active, kNone);
    copy_id(s->loaded_id, kNone);
    s->install_dir[0] = '\0';
    s->launch_paused = false;
    s->standby_ran = false;
    if (s->mod) {
        elf_proto_unload(s->mod, d->tag, d->own_block);
        s->mod = nullptr;
    }
    MESH_UNLOCK();
    row_unlock(s);
}

// proto_slot_apply on a lua_down row, past the checks of every row: the
// target is a built-in or has its module file on a drive; the request is
// stored for proto_slot_switch_run.
static bool request_switch(ProtoSlot* s, const char* want, bool persist, const char* app,
                           const char** reason) {
    const ProtoSlotDesc* d = s->desc;
    if (s_switch_req.s) {
        if (reason) *reason = "a switch is waiting";
        return false;
    }
    bool builtin = false;
    for (const ProtoOps* const* b = d->builtins; b && *b; b++) {
        if ((*b)->id && strcmp((*b)->id, want) == 0) builtin = true;
    }
    if (!builtin && !is_none(want)) {
        char file[64];
        bool card = false;
        if (!find_module_file(d, want, file, sizeof(file), &card)) {
            snprintf(s->reason, sizeof(s->reason), "unknown %s protocol", d->label);
            if (reason) *reason = s->reason;
            return false;
        }
    }
    s_switch_req.s = s;
    copy_id(s_switch_req.id, want);
    s_switch_req.persist = persist;
    snprintf(s_switch_req.app, sizeof(s_switch_req.app), "%s", app ? app : "");
    SLog.printf("[%s] switch '%s' -> '%s' requested\n", d->tag, s->active, want);
    if (reason) *reason = "switching";
    return true;
}

bool proto_slot_apply(ProtoSlot* s, const char* id, bool persist, const char** reason,
                      const char* app) {
    if (reason) *reason = nullptr;
    const ProtoSlotDesc* d = s->desc;
    if (!id_valid(id)) {
        if (reason) *reason = "invalid id";
        return false;
    }
    char want[24];
    copy_id(want, id);
    const bool want_none = is_none(want);

    // Re-selecting what is already in its proper state changes nothing: a
    // connected peer stays connected. A protocol the slot holds (the row's
    // built-in "none" included) is in its proper state when it runs; an empty
    // slot is when its row has no built-in "none". A matching choice that is
    // not in its proper state gets its transition below.
    if (strcmp(want, s->active) == 0) {
        if (s->ops ? s->running : !builtin_none(d)) {
            if (persist) copy_id(s->saved, want);
            return true;
        }
    }

    // Reached from inside the protocol's own code (a binding, lua_open or
    // lua_tick on the stack): a switch would unload code that is running.
    if (s->call_depth > 0) {
        if (reason) *reason = "called from inside the protocol";
        return false;
    }

    if (d->present && !d->present() && !want_none) {
        if (reason) *reason = "chip not found";
        return false;
    }

    if (d->lua_down) return request_switch(s, want, persist, app, reason);

    // Another slot's active protocol depends on this slot's active one.
    if (strcmp(want, s->active) != 0) {
        for (int i = 0; i < s_count; i++) {
            ProtoSlot* t = s_slots[i];
            if (t == s || !t->ops || !t->ops->needs) continue;
            if (needs_names(t->ops->needs, d->slot, s->active)) {
                if (reason) *reason = "in use by another protocol";
                return false;
            }
        }
    }

    // The current protocol is stopped and unloaded first, then the target is
    // loaded and checked: the pool holds one protocol module of the slot at
    // a time. A target refused there leaves the slot without a protocol (the
    // row's built-in "none", not started) and returns the reason; the saved
    // choice is not changed. The target is loaded and checked outside the row
    // lock, as at boot: the slot is empty (no ops, not running), so the mesh
    // task does not wait for the file read and the link.
    bool ok = true;
    bool started = false;
    drop_current(s);
    // A choice made here replaces the one a boot or switch refused: a later
    // switch of another slot does not select this slot again.
    s->refused_slot = nullptr;
    s->refused_dep[0] = '\0';
    Acquired a;
    const AcqResult r = acquire(s, want, &a);
    row_lock(s);
    if (r != ACQ_OK) {
        if (reason) *reason = acquire_reason(s, r, &a);
        ok = false;
        hold_none(s);
    } else if (!a.ops) {
        // "none" in a row without a built-in "none": the slot stays empty.
        hold_none(s);
    } else if (!init_acquired(s, &a, want)) {
        if (reason) *reason = "init failed";
        if (a.mod) {
            MESH_LOCK();
            elf_proto_unload(a.mod, d->tag, d->own_block);
            MESH_UNLOCK();
        }
        ok = false;
        // The row's built-in "none", not started; the built-in "none" whose
        // own init failed is not initialised again.
        if (!want_none) hold_none(s);
    } else {
        hold_acquired(s, &a, want);
        if (start_protocol(s)) {
            set_running(s, true);
            started = true;
        } else {
            if (reason) *reason = "start failed";
            ok = false;
            if (d->runs_unstarted) {
                set_running(s, true);
                started = true;
            } else if (d->stopped) {
                d->stopped();
            }
        }
    }
    row_unlock(s);
    if (started) lua_surface_open(s);

    if (ok && persist) copy_id(s->saved, want);
    return ok;
}

// ── The switch of a lua_down slot ───────────────────────────────────────────

bool proto_slot_switch_pending(void) {
    return s_switch_req.s != nullptr;
}

static void switch_result(const SwitchRequest& req, bool ok, const char* why) {
    s_switch_res.slot = req.s->desc->slot;
    copy_id(s_switch_res.id, req.id);
    s_switch_res.ok = ok;
    snprintf(s_switch_res.reason, sizeof(s_switch_res.reason), "%s", (ok || !why) ? "" : why);
    snprintf(s_switch_res.app, sizeof(s_switch_res.app), "%s", req.app);
    s_switch_res_waits = true;
}

bool proto_slot_switch_run(void) {
    if (!s_switch_req.s) return false;
    const SwitchRequest req = s_switch_req;
    s_switch_req.s = nullptr;
    ProtoSlot* s = req.s;
    const ProtoSlotDesc* d = s->desc;
    char from[24];
    copy_id(from, s->active);
    SLog.printf("[%s] switch: '%s' -> '%s'\n", d->tag, from, req.id);

    // 1. Protocols of other slots that need the slot's protocol, the last
    // registered first.
    ProtoSlot* again[PROTO_SLOT_MAX];
    int n_again = 0;
    for (int i = s_count - 1; i >= 0; i--) {
        ProtoSlot* t = s_slots[i];
        if (t == s || !t->ops || !t->ops->needs || !needs_names(t->ops->needs, d->slot, from)) continue;
        SLog.printf("[%s] '%s' needs it: stopped and unloaded for the switch\n", t->desc->tag, t->active);
        drop_current(t);
        again[n_again++] = t;
    }

    // 2. The slot's protocol.
    drop_current(s);

    // 3. The target, as at a boot. What the slot holds after a refusal (the
    // row's built-in "none") is started as well.
    const char* why = nullptr;
    bool ok = select_id(s, req.id, &why);
    char why_buf[64];
    snprintf(why_buf, sizeof(why_buf), "%s", why ? why : "failed");
    if (const char* pn = proto_slot_boot_notice(s)) notify_post(pn);
    const bool started = start_held(s);
    if (ok && !started) {
        ok = false;
        snprintf(why_buf, sizeof(why_buf), "start failed");
    }

    // 4. Slots selected again from their saved choice, in registration order:
    // those of step 1, and those that hold nothing because their saved choice
    // needs the protocol the slot runs now.
    for (int i = 0; i < s_count; i++) {
        ProtoSlot* t = s_slots[i];
        if (t == s) continue;
        bool sel = false;
        for (int k = 0; k < n_again; k++) {
            if (again[k] == t) sel = true;
        }
        if (!sel && t->refused_slot == s && strcmp(t->refused_dep, s->active) == 0 &&
            is_none(t->active)) {
            drop_current(t);
            sel = true;
        }
        if (!sel) continue;
        select_id(t, t->saved, nullptr);
        if (const char* pn = proto_slot_boot_notice(t)) notify_post(pn);
        start_held(t);
    }

    // 5. The saved choice.
    const bool save = ok && req.persist;
    if (save) copy_id(s->saved, req.id);
    switch_result(req, ok, why_buf);
    SLog.printf("[%s] switch to '%s': %s%s\n", d->tag, req.id, ok ? "running" : why_buf,
                save ? ", saved choice" : "");
    return save;
}

void proto_slot_switch_drop(const char* why) {
    if (!s_switch_req.s) return;
    const SwitchRequest req = s_switch_req;
    s_switch_req.s = nullptr;
    switch_result(req, false, why);
    SLog.printf("[%s] switch to '%s' not run: %s\n", req.s->desc->tag, req.id, why);
}

bool proto_slot_switch_take(ProtoSwitchResult* out) {
    if (!s_switch_res_waits) return false;
    s_switch_res_waits = false;
    *out = s_switch_res;
    return true;
}

// ── Module runs ─────────────────────────────────────────────────────────────

bool proto_slot_launch_pause(ProtoSlot* s, bool on) {
    if (on) {
        if (s->desc->lua_down) {
            SLog.printf("[%s] launch pause refused: the slot's protocol stops only at a switch\n",
                        s->desc->tag);
            return false;
        }
        // Reached from inside the protocol's own code (one of its bindings or
        // its lua_tick is on the stack): its stop() would run under it.
        if (s->call_depth > 0) {
            SLog.printf("[%s] launch pause called from inside the protocol, not stopped\n", s->desc->tag);
            return false;
        }
        const bool was = s->running;
        if (was) {
            proto_slot_stop(s);
            s->launch_paused = true;
        }
        return was;
    }
    bool runs = s->running;
    if (s->launch_paused) {
        s->launch_paused = false;
        runs = proto_slot_resume(s);
    }
    return runs;
}

void proto_slot_launch_resume_all(void) {
    for (int i = 0; i < s_count; i++) {
        ProtoSlot* s = s_slots[i];
        if (!s->launch_paused) continue;
        s->launch_paused = false;
        if (!proto_slot_resume(s) && s->desc->resume_fail_text)
            notify_post(s->desc->resume_fail_text);
    }
}

// ── Listing ─────────────────────────────────────────────────────────────────

// Each folder under fs:<dir> that holds a file whose name ends with `ending`
// goes to cb (when not NULL) as a module id. skip_internal: a folder whose
// LittleFS:<dir>/<id> holds such a file is left out (it is listed from
// LittleFS). Returns the count. On the card the caller holds the SPI lock.
static int list_module_folders(fs::FS& fs, const char* dir, const char* ending, bool skip_internal,
                               void (*cb)(const char* id, bool builtin, void* ctx), void* ctx) {
    const size_t elen = strlen(ending);
    int n = 0;
    File root = fs.open(dir);
    if (!root || !root.isDirectory()) return n;
    File f = root.openNextFile();
    while (f) {
        if (f.isDirectory()) {
            char id[64];
            const char* base = f.name();
            const char* slash = strrchr(base, '/');
            if (slash) base = slash + 1;
            strncpy(id, base, sizeof(id) - 1);
            id[sizeof(id) - 1] = '\0';
            bool has_elf = false;
            // A folder whose name is not a protocol id cannot be selected.
            File e = id_valid(id) ? f.openNextFile() : File();
            while (e) {
                if (!e.isDirectory()) {
                    const char* eb = e.name();
                    const char* es = strrchr(eb, '/');
                    if (es) eb = es + 1;
                    const size_t blen = strlen(eb);
                    if (blen >= elen && strcmp(eb + blen - elen, ending) == 0) { has_elf = true; break; }
                }
                e = f.openNextFile();
            }
            if (has_elf && skip_internal) {
                char folder[160];
                char file[64];
                snprintf(folder, sizeof(folder), "%s/%s", dir, id);
                if (find_in_folder(LittleFS, folder, ending, file, sizeof(file))) has_elf = false;
            }
            if (has_elf) {
                if (cb) cb(id, false, ctx);
                n++;
            }
        }
        f = root.openNextFile();
    }
    root.close();
    return n;
}

int proto_slot_list(const ProtoSlot* s, void (*cb)(const char* id, bool builtin, void* ctx), void* ctx) {
    const ProtoSlotDesc* d = s->desc;
    int n = 0;
    for (const ProtoOps* const* b = d->builtins; b && *b; b++) {
        if (!(*b)->id || is_none((*b)->id)) continue;
        if (cb) cb((*b)->id, true, ctx);
        n++;
    }

    char ending[48];
    snprintf(ending, sizeof(ending), "%s%s", d->elf_suffix, ELF_ARCH_EXT);
    n += list_module_folders(LittleFS, d->dir, ending, false, cb, ctx);
    // The card is the second module folder, looked at after the internal
    // drive.
    if (sd_mounted) {
        sd_spi_take();
        n += list_module_folders(sd_dev_fs(), d->dir, ending, true, cb, ctx);
        sd_spi_release();
    }
    return n;
}

// ── Services ────────────────────────────────────────────────────────────────

const char* proto_slot_data_dir(ProtoSlot* s) {
    if (is_none(s->loaded_id)) return "";
    if (strcmp(s->data_dir_id, s->loaded_id) != 0) {
        fs::FS* store = mstore::storage();
        const bool is_sd = (store == &sd_dev_fs());
        const char* mount = is_sd ? "/sd" : "/littlefs";
        char rel[96];
        snprintf(rel, sizeof(rel), "%s/%s", mstore::prefix().c_str(), s->loaded_id);
        if (store) {
            UsbFlashGuardIf guard(!is_sd);   // a LittleFS mkdir writes internal flash
            if (is_sd) sd_spi_take();
            store->mkdir(rel);
            if (is_sd) sd_spi_release();
        }
        snprintf(s->data_dir, sizeof(s->data_dir), "%s%s", mount, rel);
        copy_id(s->data_dir_id, s->loaded_id);
    }
    return s->data_dir;
}

void proto_host_delay_us(uint32_t us) {
    esp_rom_delay_us(us > 2000 ? 2000 : us);
}

uint32_t proto_host_clock_now(void) { return host_rtc ? host_rtc->getCurrentTime() : 0; }

uint32_t proto_host_millis32(void) { return (uint32_t)millis(); }
