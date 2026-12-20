// plugin.cpp — loader for plugin modules (plugin_abi.h): one session plugin
// and one resident plugin at a time, each loaded beside Lua by an app, each
// worker a task of its own on core 1 below the mesh task, its `needs` blocks
// granted at load and freed at unload, its working memory (psram_alloc) held
// from the worker's request to its release, the microphone's samples, an
// app's grey pictures, a reader of the screen copy, the screenshot writer's
// PNG encoder, a source of outside input, its own sockets, a hold on auto
// standby and the bell's notices handed to its worker.

#include "plugin.h"
#include "plugin_abi.h"
#include "../audio/mic_dev.h"
#include "../audio/mic_lua.h"
#include "../camera/cam_capture.h"   // the camera session's latched frame
#include "../display/screen_out.h"   // the screen copy's readers
#include "../img_bridge.h"           // an opened image's pixels
#include "../input/input_ext.h"      // a plugin's input source
#include "../input/input_ui.h"       // firmware_note_activity: the idle clock
#include "../notify.h"               // notify_post
#include "../png565.h"               // png_encode: the screenshot writer's encoder
#include "../radio/wifi_radio.h"     // wifi_radio_awake_begin / _end / _full: awake

static_assert(PLUGIN_PNG_SHARP == PNG565_SHARP && PLUGIN_PNG_HALF == PNG565_HALF &&
              PLUGIN_PNG_PAL == PNG565_PAL && PLUGIN_PNG_HALFPAL == PNG565_HALFPAL,
              "plugin_abi.h's picture modes are png565.h's");

#include <Arduino.h>
#include <esp_heap_caps.h>
#include <esp_random.h>
#if __has_include(<esp_memory_utils.h>)
#include <esp_memory_utils.h>       // esp_ptr_dma_capable (ESP-IDF 5)
#else
#include <soc/soc_memory_types.h>   // esp_ptr_dma_capable (ESP-IDF 4.4)
#endif
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <fcntl.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

extern "C" {
#include <lauxlib.h>
}

#include "elf_loader.h"
#include "../elf_host.h"        // elf_arch_path, host_net_status, host_net_local_ip
#include "../net_bridge.h"      // a plugin's sockets
#include "../meshpunk_fs.h"     // meshpunk_read_all
#include "../meshpunk_sync.h"   // SLog, sd_spi_take / sd_spi_release

// Symbols a plugin may import. Everything else reaches the firmware through
// the PluginHostApi vtable. APPEND-ONLY once plugins ship: a fielded plugin
// resolves against this table; the plugin build's UND audit is what grows
// it.
static const elf_symbol_t plugin_exports[] = {
    { "memcpy",    (void*)memcpy },
    { "memset",    (void*)memset },
    { "memcmp",    (void*)memcmp },
    { "memmove",   (void*)memmove },
    { "strlen",    (void*)strlen },
    { "strcmp",    (void*)strcmp },
    { "strncmp",   (void*)strncmp },
    { "strchr",    (void*)strchr },
    { "strrchr",   (void*)strrchr },
    { "strstr",    (void*)strstr },
    { "strncpy",   (void*)strncpy },
    { "strtol",    (void*)strtol },
    { "snprintf",  (void*)snprintf },
    { "vsnprintf", (void*)vsnprintf },
    // libm, single precision.
    { "expf",      (void*)(float (*)(float))expf },
    { "logf",      (void*)(float (*)(float))logf },
    { "sqrtf",     (void*)(float (*)(float))sqrtf },
    { "sinf",      (void*)(float (*)(float))sinf },
    { "cosf",      (void*)(float (*)(float))cosf },
    { "floorf",    (void*)(float (*)(float))floorf },
    { "powf",      (void*)(float (*)(float, float))powf },
    { "tanhf",     (void*)(float (*)(float))tanhf },
    { "rintf",     (void*)(float (*)(float))rintf },
    ELF_SYMBOL_END
};

// ── Session state ────────────────────────────────────────────────────────────

#define CMD_SLOTS    4
#define RESULT_SLOTS 8

struct PlugCmd    { uint16_t len; char data[PLUGIN_CMD_MAX]; };
struct PlugResult { uint16_t len; char data[PLUGIN_RESULT_MAX]; };

struct PlugFile {
    int      fd;      // -1 = slot free
    bool     sd;      // the SD bus lock brackets every call
    uint32_t size;
};

// The picture an app handed over (_plugin_picture): made by the Lua task
// while the state is PIC_NONE, the worker's from picture_take to
// picture_done. The state is read and written with __atomic_*.
enum { PIC_NONE = 0, PIC_READY, PIC_TAKEN };

struct PlugSession {
    elf_module_t*     mod;
    const PluginDesc* desc;
    uint32_t          lifetime;    // PLUGIN_LIFETIME_*: its slot
    void*             blocks[PLUGIN_MAX_BLOCKS];      // 16-byte aligned, inside block_mem
    void*             block_mem[PLUGIN_MAX_BLOCKS];   // heap_caps_malloc's pointers
    void*             work[PLUGIN_MAX_WORK];          // psram_alloc's blocks, inside work_mem
    void*             work_mem[PLUGIN_MAX_WORK];      // heap_caps_malloc's pointers, NULL = slot free
    TaskHandle_t      task;
    volatile bool     stop;
    volatile bool     worker_done;
    SemaphoreHandle_t qlock;       // the two queues below
    PlugCmd*          cmds;        // PSRAM, CMD_SLOTS
    uint8_t           cmd_head, cmd_count;
    PlugResult*       results;     // PSRAM, RESULT_SLOTS
    uint8_t           res_head, res_count;
    PlugFile          files[PLUGIN_MAX_FILES];
    uint8_t*          pic;         // PSRAM, pic_cap bytes; kept from one picture to the next
    uint32_t          pic_cap;
    uint32_t          pic_w, pic_h;
    int               pic_state;   // PIC_*
    int               screen_id;   // the screen copy's reader id, -1 = none
    void*             png_scratch; // png_encode's encoder state, PSRAM; kept to the unload
    size_t            png_scratch_cap;
    int               input_src;   // its input_ext source, -1 = none
    NetOwner          net;         // its sockets
    char              name[24];
};

// The loaded plugins, one per lifetime: s_slot[PLUGIN_LIFETIME_SESSION] and
// s_slot[PLUGIN_LIFETIME_RESIDENT]. s_task[i] is s_slot[i]'s worker task,
// kept beside the slot so that a worker finds its own plugin (cur) without
// reading the other plugin's session, which the Lua task may be freeing.
#define PLUGIN_SLOTS 2
static_assert(PLUGIN_LIFETIME_SESSION == 0 && PLUGIN_LIFETIME_RESIDENT == PLUGIN_SLOTS - 1,
              "a plugin's lifetime is its slot");
static PlugSession* s_slot[PLUGIN_SLOTS];
static TaskHandle_t s_task[PLUGIN_SLOTS];
// s_slot[i] holds auto standby off (hold). Beside the slot, as s_task: the
// loop task reads it (plugin_standby_held) while workers write their own.
static volatile bool s_hold[PLUGIN_SLOTS];
// s_slot[i] holds one WiFi keep-awake (awake); written by that plugin's
// worker and by its load and unload on the Lua task, never at once.
static bool s_awake[PLUGIN_SLOTS];

// The plugin whose init, status or deinit the Lua task is running, and that
// task: the host calls made from inside one of those find their plugin here.
static PlugSession* s_call;
static TaskHandle_t s_call_task;

static void call_begin(PlugSession* s) {
    s_call = s;
    s_call_task = xTaskGetCurrentTaskHandle();
}

static void call_end(void) {
    s_call = nullptr;
    s_call_task = nullptr;
}

// The plugin a host call is made for: the calling worker's, or the one whose
// call the Lua task is running. NULL from any other task.
static PlugSession* cur(void) {
    TaskHandle_t t = xTaskGetCurrentTaskHandle();
    for (int i = 0; i < PLUGIN_SLOTS; i++) {
        if (s_task[i] == t) return s_slot[i];
    }
    return t == s_call_task ? s_call : nullptr;
}

// The loaded plugin of that name.
static PlugSession* find(const char* name) {
    for (int i = 0; i < PLUGIN_SLOTS; i++) {
        if (s_slot[i] && strcmp(s_slot[i]->name, name) == 0) return s_slot[i];
    }
    return nullptr;
}

// ── Host API ─────────────────────────────────────────────────────────────────

static void api_log(const char* fmt, ...) {
    char line[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    PlugSession* s = cur();
    SLog.printf("[%s] %s\n", s ? s->name : "plugin", line);
}

static uint32_t api_ticks_ms(void)       { return millis(); }
static void     api_delay_ms(uint32_t ms) { vTaskDelay(pdMS_TO_TICKS(ms ? ms : 1)); }

static bool api_should_stop(void) {
    PlugSession* s = cur();
    return !s || s->stop;
}

static void api_wait(uint32_t timeout_ms) {
    PlugSession* s = cur();
    if (!s || s->stop) return;
    if (s->cmd_count) return;    // a command is already waiting
    if (__atomic_load_n(&s->pic_state, __ATOMIC_ACQUIRE) == PIC_READY) return;   // or a picture
    // Or rows of the screen copy: a reader with a wake callback never blocks
    // in screen_out_wait, it reports whether anything is pending.
    if (s->screen_id >= 0 && screen_out_wait(s->screen_id, 0)) return;
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(timeout_ms ? timeout_ms : 1));
}

static bool api_mic_session_open(void) {
    return mic_lua_owner_active() && mic_capture_running();
}

static size_t api_mic_read(int16_t* out, size_t max_samples) {
    if (!out || !max_samples || !mic_capture_running()) return 0;
    return mic_capture_read(out, max_samples);
}

static uint32_t api_mic_dropped(void) { return mic_capture_dropped(); }

static uint32_t api_command(char* buf, uint32_t cap) {
    PlugSession* s = cur();
    if (!s || !buf || !cap) return 0;
    uint32_t n = 0;
    xSemaphoreTake(s->qlock, portMAX_DELAY);
    if (s->cmd_count) {
        const PlugCmd& c = s->cmds[s->cmd_head];
        n = c.len < cap ? c.len : cap;
        memcpy(buf, c.data, n);
        s->cmd_head = (uint8_t)((s->cmd_head + 1) % CMD_SLOTS);
        s->cmd_count--;
    }
    xSemaphoreGive(s->qlock);
    return n;
}

static bool api_publish(const char* data, uint32_t len) {
    PlugSession* s = cur();
    if (!s || !data || len > PLUGIN_RESULT_MAX) return false;
    bool ok = false;
    xSemaphoreTake(s->qlock, portMAX_DELAY);
    if (s->res_count < RESULT_SLOTS) {
        PlugResult& r = s->results[(s->res_head + s->res_count) % RESULT_SLOTS];
        r.len = (uint16_t)len;
        memcpy(r.data, data, len);
        s->res_count++;
        ok = true;
    }
    xSemaphoreGive(s->qlock);
    return ok;
}

// Drive-prefixed path -> VFS path. false for any other prefix.
static bool vfs_path(const char* path, char* out, size_t cap, bool* sd) {
    if (!path) return false;
    if (strncmp(path, "S:/", 3) == 0)      { *sd = true;  snprintf(out, cap, "/sd/%s", path + 3); }
    else if (strncmp(path, "L:/", 3) == 0) { *sd = false; snprintf(out, cap, "/littlefs/%s", path + 3); }
    else return false;
    return true;
}

static PlugFile* file_slot(int h) {
    PlugSession* s = cur();
    if (!s || h < 0 || h >= PLUGIN_MAX_FILES) return nullptr;
    PlugFile* f = &s->files[h];
    return f->fd >= 0 ? f : nullptr;
}

static int api_file_open(const char* path) {
    PlugSession* s = cur();
    if (!s) return -1;
    int h = -1;
    for (int i = 0; i < PLUGIN_MAX_FILES; i++) {
        if (s->files[i].fd < 0) { h = i; break; }
    }
    char p[200];
    bool sd = false;
    if (h < 0 || !vfs_path(path, p, sizeof(p), &sd)) return -1;
    if (sd) sd_spi_take();
    int fd = open(p, O_RDONLY);
    off_t size = -1;
    if (fd >= 0) {
        size = lseek(fd, 0, SEEK_END);
        if (size < 0 || lseek(fd, 0, SEEK_SET) != 0) { close(fd); fd = -1; }
    }
    if (sd) sd_spi_release();
    if (fd < 0) return -1;
    s->files[h].fd   = fd;
    s->files[h].sd   = sd;
    s->files[h].size = (uint32_t)size;
    return h;
}

static uint32_t api_file_size(int h) {
    PlugFile* f = file_slot(h);
    return f ? f->size : 0;
}

static bool api_file_seek(int h, uint32_t offset) {
    PlugFile* f = file_slot(h);
    if (!f) return false;
    if (f->sd) sd_spi_take();
    bool ok = lseek(f->fd, (off_t)offset, SEEK_SET) == (off_t)offset;
    if (f->sd) sd_spi_release();
    return ok;
}

// Outside the internal RAM the SD DMA reaches: PSRAM, mapped flash.
static bool not_dma_reachable(const void* p) {
    return !esp_ptr_dma_capable(p);
}

static int32_t api_file_read(int h, void* buf, uint32_t len) {
    PlugFile* f = file_slot(h);
    if (!f || !buf) return -1;
    if (not_dma_reachable(buf)) {
        api_log("FAIL: file_read into %p: the buffer must be internal RAM", buf);
        return -1;
    }
    if (f->sd) sd_spi_take();
    uint32_t got = 0;
    bool err = false;
    while (got < len) {
        ssize_t n = read(f->fd, (uint8_t*)buf + got, len - got);
        if (n < 0) { err = true; break; }
        if (n == 0) break;
        got += (uint32_t)n;
    }
    if (f->sd) sd_spi_release();
    return err ? -1 : (int32_t)got;
}

static void api_file_close(int h) {
    PlugFile* f = file_slot(h);
    if (!f) return;
    if (f->sd) sd_spi_take();
    close(f->fd);
    if (f->sd) sd_spi_release();
    f->fd = -1;
}

// Working memory is taken as the `needs` blocks are (plugin_load): bytes + 15
// from heap_caps_malloc, the block 16-byte aligned inside it.
static void* api_psram_alloc(uint32_t bytes) {
    PlugSession* s = cur();
    if (!s || !bytes) return nullptr;
    int slot = -1;
    for (int i = 0; i < PLUGIN_MAX_WORK; i++) {
        if (!s->work_mem[i]) { slot = i; break; }
    }
    if (slot < 0) {
        api_log("FAIL: psram_alloc of %u bytes: all %d working blocks are held", (unsigned)bytes, PLUGIN_MAX_WORK);
        return nullptr;
    }
    void* mem = heap_caps_malloc(bytes + 15, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!mem) return nullptr;
    s->work_mem[slot] = mem;
    s->work[slot] = (void*)(((uintptr_t)mem + 15) & ~(uintptr_t)15);
    return s->work[slot];
}

static void api_psram_free(void* block) {
    PlugSession* s = cur();
    if (!s || !block) return;
    for (int i = 0; i < PLUGIN_MAX_WORK; i++) {
        if (s->work_mem[i] && s->work[i] == block) {
            heap_caps_free(s->work_mem[i]);
            s->work_mem[i] = nullptr;
            s->work[i] = nullptr;
            return;
        }
    }
    api_log("FAIL: psram_free of %p: not a block psram_alloc returned", block);
}

static uint32_t api_psram_largest(void) {
    size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return largest > 15 ? (uint32_t)(largest - 15) : 0;
}

static bool api_picture_take(uint8_t** px, uint32_t* w, uint32_t* h) {
    PlugSession* s = cur();
    if (!s || !px || !w || !h) return false;
    if (__atomic_load_n(&s->pic_state, __ATOMIC_ACQUIRE) != PIC_READY) return false;
    *px = s->pic;
    *w  = s->pic_w;
    *h  = s->pic_h;
    __atomic_store_n(&s->pic_state, PIC_TAKEN, __ATOMIC_RELEASE);
    return true;
}

static void api_picture_done(void) {
    PlugSession* s = cur();
    if (!s) return;
    if (__atomic_load_n(&s->pic_state, __ATOMIC_ACQUIRE) == PIC_TAKEN)
        __atomic_store_n(&s->pic_state, PIC_NONE, __ATOMIC_RELEASE);
}

// The screen copy calls this in the task that wrote the change (the LVGL
// loop or the game's blit task), for a reader that had nothing pending: it
// only notifies the worker, whose wait() then returns. The reader is closed
// before the session's task is deleted (plugin_unload), and
// screen_out_close returns only once no write is still calling this.
static void screen_wake(void* ctx) {
    PlugSession* s = (PlugSession*)ctx;
    if (s && s->task) xTaskNotifyGive(s->task);
}

static bool api_screen_open(void) {
    PlugSession* s = cur();
    if (!s) return false;
    if (s->screen_id >= 0) return true;
    s->screen_id = screen_out_open(screen_wake, s);
    if (s->screen_id < 0)
        api_log("FAIL: screen_open: both readers of the screen copy are taken, or no PSRAM for the copy");
    return s->screen_id >= 0;
}

static void api_screen_close(void) {
    PlugSession* s = cur();
    if (!s || s->screen_id < 0) return;
    screen_out_close(s->screen_id);
    s->screen_id = -1;
}

static bool api_screen_info(uint16_t* w, uint16_t* h, uint32_t* gen) {
    PlugSession* s = cur();
    ScreenOutInfo i;
    if (!s || s->screen_id < 0 || !screen_out_info(s->screen_id, &i)) return false;
    if (w)   *w   = i.w;
    if (h)   *h   = i.h;
    if (gen) *gen = i.gen;
    return true;
}

static bool api_screen_take(uint16_t* y, uint16_t* x0, uint16_t* x1, uint32_t* gen) {
    PlugSession* s = cur();
    ScreenOutSpan sp;
    if (!s || s->screen_id < 0 || !screen_out_take(s->screen_id, &sp)) return false;
    if (y)   *y   = sp.y;
    if (x0)  *x0  = sp.x0;
    if (x1)  *x1  = sp.x1;
    if (gen) *gen = sp.gen;
    return true;
}

static const uint16_t* api_screen_row(uint16_t y) {
    PlugSession* s = cur();
    if (!s || s->screen_id < 0) return nullptr;
    return screen_out_row(s->screen_id, y);
}

// png_encode: the plugin's row source and its output buffer, as png565 takes
// them.
struct PngRows {
    const uint16_t* (*row)(void* ctx, uint16_t y);
    void*            ctx;
};

struct PngBuf {
    uint8_t* p;
    uint32_t cap;
    uint32_t len;
};

static const uint16_t* png_row(void* ctx, int y) {
    const PngRows* r = (const PngRows*)ctx;
    return r->row(r->ctx, (uint16_t)y);
}

static bool png_out(void* ctx, const uint8_t* p, uint32_t n) {
    PngBuf* b = (PngBuf*)ctx;
    if (n > b->cap - b->len) return false;
    memcpy(b->p + b->len, p, n);
    b->len += n;
    return true;
}

static uint32_t api_png_encode(uint16_t w, uint16_t h,
                               const uint16_t* (*row)(void* ctx, uint16_t y), void* ctx,
                               uint32_t mode, uint8_t* out, uint32_t cap) {
    PlugSession* s = cur();
    if (!s || !row || !out || !cap || mode > PLUGIN_PNG_HALFPAL) return 0;
    const size_t need = png565_scratch_bytes(w);
    if (s->png_scratch_cap < need) {
        if (s->png_scratch) heap_caps_free(s->png_scratch);
        s->png_scratch = heap_caps_malloc(need, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        s->png_scratch_cap = s->png_scratch ? need : 0;
        if (!s->png_scratch) {
            api_log("FAIL: png_encode: no PSRAM for its %u byte scratch", (unsigned)need);
            return 0;
        }
    }
    PngRows r = { row, ctx };
    PngBuf b = { out, cap, 0 };
    if (!png565_encode(s->png_scratch, w, h, (Png565Mode)mode, png_row, &r, png_out, &b)) return 0;
    return b.len;
}

static bool api_input_open(void) {
    PlugSession* s = cur();
    if (!s) return false;
    if (s->input_src >= 0) return true;
    s->input_src = input_ext_open();
    if (s->input_src < 0)
        api_log("FAIL: input_open: all %d input sources are open", INPUT_EXT_SOURCES);
    return s->input_src >= 0;
}

static void api_input_close(void) {
    PlugSession* s = cur();
    if (!s || s->input_src < 0) return;
    input_ext_close(s->input_src);
    s->input_src = -1;
}

// The calling plugin's open input source, -1 when it has none.
static int input_src(void) {
    PlugSession* s = cur();
    return s ? s->input_src : -1;
}

static void api_input_key(uint8_t code, bool pressed) {
    if (input_src() >= 0) input_ext_key(code, pressed);
}

static void api_input_set_held(const bool held[128], int n) {
    const int src = input_src();
    if (src >= 0) input_ext_set_held(src, held, n);
}

static void api_input_nav(int up, int down, int left, int right, int click) {
    if (input_src() >= 0) input_ext_nav(up, down, left, right, click);
}

static bool api_input_module_active(void) { return input_ext_module_active(); }

static void api_input_pointer(int dx, int dy, int wheel, uint32_t buttons) {
    const int src = input_src();
    if (src >= 0) input_ext_pointer(src, dx, dy, wheel, buttons);
}

static void api_input_kbd_nav(int up, int down, int left, int right) {
    if (input_src() >= 0) input_ext_kbd_nav(up, down, left, right);
}

static void api_input_mods(uint32_t levels) {
    const int src = input_src();
    if (src >= 0) input_ext_mods(src, levels);
}

static void api_input_touch(int n, const int16_t* xs, const int16_t* ys) {
    const int src = input_src();
    if (src >= 0) input_ext_touch(src, n, xs, ys);
}

static void api_input_place(int x, int y) {
    const int src = input_src();
    if (src >= 0) input_ext_place(src, x, y);
}

static int      api_net_up(void)       { return host_net_status(); }
static unsigned api_net_local_ip(void) { return host_net_local_ip(); }

static int api_net_listen(int port) {
    PlugSession* s = cur();
    return s ? net_bridge_listen(&s->net, port) : -1;
}

static int api_net_accept(int lsock, unsigned* ip, int* port) {
    PlugSession* s = cur();
    return s ? net_bridge_accept(&s->net, lsock, ip, port) : -1;
}

static int api_net_send(int sock, const void* data, int len) {
    PlugSession* s = cur();
    return s ? net_bridge_send(&s->net, sock, data, len) : -1;
}

static int api_net_recv(int sock, void* buf, int max) {
    PlugSession* s = cur();
    return s ? net_bridge_recv(&s->net, sock, buf, max) : -1;
}

static void api_net_close(int sock) {
    PlugSession* s = cur();
    if (s) net_bridge_close(&s->net, sock);
}

bool plugin_standby_held(void) {
    for (int i = 0; i < PLUGIN_SLOTS; i++)
        if (s_hold[i]) return true;
    return false;
}

// `s`'s hold set to `on`; the idle clock starts again when the last hold
// ends.
static void hold_set(PlugSession* s, bool on) {
    if (s_hold[s->lifetime] == on) return;
    s_hold[s->lifetime] = on;
    SLog.printf("[PLUGIN] %s %s auto standby\n", s->name, on ? "holds off" : "no longer holds off");
    if (!on && !plugin_standby_held()) firmware_note_activity();
}

static void api_hold(bool on) {
    PlugSession* s = cur();
    if (s) hold_set(s, on);
}

static void api_notice(const char* text) {
    if (cur() && text) notify_post(text);
}

// `s`'s keep-awake set to `on`: one wifi_radio begin while it holds.
static void awake_set(PlugSession* s, bool on) {
    if (s_awake[s->lifetime] == on) return;
    s_awake[s->lifetime] = on;
    if (on) wifi_radio_awake_begin();
    else    wifi_radio_awake_end();
    SLog.printf("[PLUGIN] %s %s WiFi awake\n", s->name, on ? "holds" : "no longer holds");
}

static bool api_awake(bool on) {
    PlugSession* s = cur();
    if (!s) return false;
    awake_set(s, on);
    return on && wifi_radio_awake_full();
}

static void api_random(void* buf, uint32_t n) {
    if (buf && n) esp_fill_random(buf, n);
}

static const PluginHostApi s_api = {
    PLUGIN_ABI_VERSION,
    &api_log,
    &api_ticks_ms,
    &api_delay_ms,
    &api_should_stop,
    &api_wait,
    &api_mic_session_open,
    &api_mic_read,
    &api_mic_dropped,
    &api_command,
    &api_publish,
    &api_file_open,
    &api_file_size,
    &api_file_seek,
    &api_file_read,
    &api_file_close,
    &api_psram_alloc,
    &api_psram_free,
    &api_psram_largest,
    &api_picture_take,
    &api_picture_done,
    &api_screen_open,
    &api_screen_close,
    &api_screen_info,
    &api_screen_take,
    &api_screen_row,
    &api_png_encode,
    &api_input_open,
    &api_input_close,
    &api_input_key,
    &api_input_set_held,
    &api_input_nav,
    &api_input_module_active,
    &api_input_pointer,
    &api_input_kbd_nav,
    &api_input_mods,
    &api_input_touch,
    &api_input_place,
    &api_net_up,
    &api_net_local_ip,
    &api_net_listen,
    &api_net_accept,
    &api_net_send,
    &api_net_recv,
    &api_net_close,
    &api_hold,
    &api_notice,
    &api_random,
    &api_awake,
};

// ── Load / unload ────────────────────────────────────────────────────────────

// Plugin segments: PSRAM only. A plugin that does not fit fails its load
// instead of taking internal RAM.
static void* seg_alloc(size_t size, void*) { return heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }
static void  seg_free(void* p, void*)      { heap_caps_free(p); }

static void worker_tramp(void* p) {
    PlugSession* s = (PlugSession*)p;
    // The worker's host calls find its plugin by this task (cur): the handle
    // is in place before the first of them.
    s_task[s->lifetime] = xTaskGetCurrentTaskHandle();
    s->desc->worker(&s_api);
    s->worker_done = true;
    vTaskSuspend(nullptr);   // deleted by unload
}

// The descriptor's lifetime: a version 3 descriptor ends before the field.
static uint32_t desc_lifetime(const PluginDesc* d) {
    return d->abi >= 4 ? d->lifetime : PLUGIN_LIFETIME_SESSION;
}

static bool desc_valid(const PluginDesc* d) {
    return d && d->abi >= PLUGIN_ABI_OLDEST && d->abi <= PLUGIN_ABI_VERSION &&
           d->name && d->name[0] &&
           d->init && d->worker && d->status && d->deinit && d->needs.worker_stack >= 2048 &&
           desc_lifetime(d) <= PLUGIN_LIFETIME_RESIDENT;
}

// Free everything a session holds except the worker task (gone or never made).
static void session_free(PlugSession* s) {
    if (s->screen_id >= 0) {
        // Only init() can have opened it on this path (plugin_unload closes
        // the worker's before the task goes): no task exists to be woken.
        SLog.printf("[PLUGIN] %s left its screen reader open; closed\n", s->name);
        screen_out_close(s->screen_id);
        s->screen_id = -1;
    }
    if (s->input_src >= 0) {
        SLog.printf("[PLUGIN] %s left its input source open; closed\n", s->name);
        input_ext_close(s->input_src);
        s->input_src = -1;
    }
    net_bridge_owner_close_all(&s->net);
    for (int i = 0; i < PLUGIN_MAX_FILES; i++) {
        if (s->files[i].fd >= 0) {
            SLog.printf("[PLUGIN] %s left file %d open; closed\n", s->name, i);
            if (s->files[i].sd) sd_spi_take();
            close(s->files[i].fd);
            if (s->files[i].sd) sd_spi_release();
        }
    }
    for (int i = 0; i < PLUGIN_MAX_WORK; i++) {
        if (s->work_mem[i]) {
            SLog.printf("[PLUGIN] %s left working block %d held; freed\n", s->name, i);
            heap_caps_free(s->work_mem[i]);
        }
    }
    for (int i = 0; i < PLUGIN_MAX_BLOCKS; i++) {
        if (s->block_mem[i]) heap_caps_free(s->block_mem[i]);
    }
    if (s->pic) heap_caps_free(s->pic);
    if (s->png_scratch) heap_caps_free(s->png_scratch);
    if (s->cmds) heap_caps_free(s->cmds);
    if (s->results) heap_caps_free(s->results);
    if (s->qlock) vSemaphoreDelete(s->qlock);
    if (s->mod) elf_unload(s->mod);
    heap_caps_free(s);
}

static const char* kind_name(uint8_t kind) {
    return kind == PLUGIN_MEM_INTERNAL ? "internal RAM" : "PSRAM";
}

// Load `path`: the session, in its slot; NULL with the reason in err.
static PlugSession* plugin_load(const char* path, char* err, size_t errcap) {
    char apath[256];
    elf_arch_path(path, apath, sizeof(apath));
    if (!apath[0]) { snprintf(err, errcap, "path too long"); return nullptr; }

    uint32_t size = 0;
    void* buf = meshpunk_read_all(apath, &size);
    if (!buf) { snprintf(err, errcap, "cannot read %s", apath); return nullptr; }

    PlugSession* s = (PlugSession*)heap_caps_calloc(1, sizeof(PlugSession), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s) { heap_caps_free(buf); snprintf(err, errcap, "no PSRAM for the session"); return nullptr; }
    for (int i = 0; i < PLUGIN_MAX_FILES; i++) s->files[i].fd = -1;
    s->screen_id = -1;
    s->input_src = -1;
    net_bridge_owner_init(&s->net, s->name, false);   // the name is filled in below

    s->mod = elf_load_ex(buf, size, plugin_exports, seg_alloc, seg_free, nullptr,
                         nullptr, nullptr);
    heap_caps_free(buf);
    if (!s->mod) {
        session_free(s);
        snprintf(err, errcap, "ELF load failed: %s (console has the reason)", apath);
        return nullptr;
    }
    const PluginDesc* d = (const PluginDesc*)elf_lookup(s->mod, "plugin_ops");
    if (!desc_valid(d)) {
        session_free(s);
        snprintf(err, errcap, "%s: no valid plugin_ops (ABI %d..%d)", apath,
                 PLUGIN_ABI_OLDEST, PLUGIN_ABI_VERSION);
        return nullptr;
    }
    s->desc = d;
    s->lifetime = desc_lifetime(d);
    strncpy(s->name, d->name, sizeof(s->name) - 1);
    // One plugin of each lifetime, and never two of one name: the app's
    // calls find a plugin by its name.
    const PlugSession* in_way = s_slot[s->lifetime] ? s_slot[s->lifetime] : find(s->name);
    if (in_way) {
        snprintf(err, errcap, "plugin %s is loaded", in_way->name);
        session_free(s);
        return nullptr;
    }
    elf_run_ctors(s->mod);

    s->qlock   = xSemaphoreCreateMutex();
    s->cmds    = (PlugCmd*)heap_caps_calloc(CMD_SLOTS, sizeof(PlugCmd), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s->results = (PlugResult*)heap_caps_calloc(RESULT_SLOTS, sizeof(PlugResult), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s->qlock || !s->cmds || !s->results) {
        session_free(s);
        snprintf(err, errcap, "no memory for the app channel");
        return nullptr;
    }

    for (int i = 0; i < PLUGIN_MAX_BLOCKS; i++) {
        const PluginBlock& b = d->needs.blocks[i];
        if (!b.bytes) continue;
        uint32_t caps = (b.kind == PLUGIN_MEM_INTERNAL)
                            ? (MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA | MALLOC_CAP_8BIT)
                            : (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (b.kind != PLUGIN_MEM_INTERNAL && b.kind != PLUGIN_MEM_PSRAM) {
            snprintf(err, errcap, "%s: block %d has unknown kind %u", s->name, i, (unsigned)b.kind);
            session_free(s);
            return nullptr;
        }
        // b.bytes + 15 from heap_caps_malloc, the block 16-byte aligned
        // inside it, so the blocks lie end to end and free into one hole.
        // heap_caps_aligned_alloc (TLSF memalign) frees a small gap block
        // in front of each block; small allocations fill those gaps while
        // the plugin runs, after unload each block is a hole of exactly its
        // own size, and an aligned request of that size cannot use it
        // (memalign asks for the size plus the alignment and a gap): the
        // plugin could not load again.
        s->block_mem[i] = heap_caps_malloc(b.bytes + 15, caps);
        s->blocks[i] = s->block_mem[i]
                           ? (void*)(((uintptr_t)s->block_mem[i] + 15) & ~(uintptr_t)15)
                           : nullptr;
        if (!s->blocks[i]) {
            unsigned largest = (unsigned)heap_caps_get_largest_free_block(caps);
            snprintf(err, errcap, "%s needs %u KB of %s in one block; the largest free is %u KB",
                     s->name, (unsigned)(b.bytes / 1024), kind_name(b.kind), largest / 1024);
            session_free(s);
            return nullptr;
        }
    }

    call_begin(s);
    const bool started = d->init(&s_api, s->blocks);
    call_end();
    if (!started) {
        hold_set(s, false);   // its slot is free: a hold there is this plugin's
        awake_set(s, false);
        snprintf(err, errcap, "%s refused to start (console has the reason)", s->name);
        session_free(s);
        return nullptr;
    }
    s_slot[s->lifetime] = s;   // before the worker's first host call (cur)
    if (xTaskCreatePinnedToCore(worker_tramp, s->name, d->needs.worker_stack, s, 1,
                                &s->task, 1) != pdPASS) {
        s_slot[s->lifetime] = nullptr;
        call_begin(s);
        d->deinit(&s_api);
        call_end();
        hold_set(s, false);
        awake_set(s, false);
        snprintf(err, errcap, "%s: no internal RAM for its %u KB worker stack",
                 s->name, (unsigned)(d->needs.worker_stack / 1024));
        session_free(s);
        return nullptr;
    }

    uint32_t ts = 0, te = 0;
    elf_text_range(s->mod, &ts, &te);
    SLog.printf("[PLUGIN] loaded %s (%s, %s), text %08X-%08X\n", s->name, apath,
                s->lifetime == PLUGIN_LIFETIME_RESIDENT ? "resident" : "session",
                (unsigned)ts, (unsigned)te);
    return s;
}

// The worker is asked to stop and must return; a plugin that does not
// return within this long is a plugin bug, and freeing its memory under a
// running task would fault later and elsewhere.
#define WORKER_STOP_TIMEOUT_MS 30000

static void plugin_unload(PlugSession* s, const char* reason) {
    s->stop = true;
    xTaskNotifyGive(s->task);   // the task stays valid until vTaskDelete below
    uint32_t t0 = millis();
    while (!s->worker_done) {
        if (millis() - t0 > WORKER_STOP_TIMEOUT_MS) {
            SLog.printf("[PLUGIN] FAIL: %s worker still running %u ms after the stop request (%s)\n",
                        s->name, (unsigned)WORKER_STOP_TIMEOUT_MS, reason);
            abort();
        }
        delay(5);
    }
    // The task is suspended (worker_tramp): its stack's low-water mark is final.
    const unsigned stack_unused = (unsigned)uxTaskGetStackHighWaterMark(s->task);
    const unsigned stack_size = (unsigned)s->desc->needs.worker_stack;
    // A reader the worker left open is closed while the task still exists:
    // its wake-up notifies the task, and screen_out_close returns only once
    // no write is still calling it.
    if (s->screen_id >= 0) {
        SLog.printf("[PLUGIN] %s left its screen reader open; closed\n", s->name);
        screen_out_close(s->screen_id);
        s->screen_id = -1;
    }
    vTaskDelete(s->task);
    s->task = nullptr;
    s_task[s->lifetime] = nullptr;
    call_begin(s);
    s->desc->deinit(&s_api);
    call_end();
    hold_set(s, false);
    awake_set(s, false);
    s_slot[s->lifetime] = nullptr;
    char name[sizeof(s->name)];
    memcpy(name, s->name, sizeof(name));
    session_free(s);
    SLog.printf("[PLUGIN] unloaded %s: %s (worker stack: %u of %u bytes never used)\n",
                name, reason, stack_unused, stack_size);
}

void plugin_unload_session(const char* reason) {
    if (s_slot[PLUGIN_LIFETIME_SESSION]) plugin_unload(s_slot[PLUGIN_LIFETIME_SESSION], reason);
}

// ── Pictures ─────────────────────────────────────────────────────────────────

#define PIC_MAX_SCALE 4
#define PIC_MIN_SIDE  40
#define PIC_AUTO_PX   1000000   // automatic scale: sources over this many pixels get 2

static inline uint32_t luma565(uint16_t v) {
    // 77, 150 and 29 / 256 of the 8-bit red, green and blue.
    return (((v >> 11) & 31u) * 633u + ((v >> 5) & 63u) * 607u + (v & 31u) * 239u) >> 8;
}

// The grey picture of an RGB565 picture (two bytes a pixel, low byte first)
// reduced by `scale` in each direction: gw x gh bytes into out.
static void grey_from_565(const uint16_t* px, uint32_t w, int scale, uint8_t* out, int gw, int gh) {
    if (scale == 1) {
        for (int y = 0; y < gh; y++) {
            const uint16_t* row = px + (size_t)y * w;
            uint8_t* o = out + (size_t)y * gw;
            for (int x = 0; x < gw; x++) o[x] = (uint8_t)luma565(row[x]);
        }
        return;
    }
    // The mean of each scale x scale block: its sum times 65536 / scale^2,
    // rounded up (exact for 2 and 4, at most 255 for 3).
    const uint32_t n = (uint32_t)scale * scale;
    const uint32_t recip = (65536u + n - 1) / n;
    for (int gy = 0; gy < gh; gy++) {
        const uint16_t* top = px + (size_t)gy * scale * w;
        uint8_t* o = out + (size_t)gy * gw;
        for (int gx = 0; gx < gw; gx++) {
            uint32_t sum = 0;
            for (int dy = 0; dy < scale; dy++) {
                const uint16_t* p = top + (size_t)dy * w + (size_t)gx * scale;
                for (int dx = 0; dx < scale; dx++) sum += luma565(p[dx]);
            }
            o[gx] = (uint8_t)((sum * recip) >> 16);
        }
    }
}

// ── Lua bindings ─────────────────────────────────────────────────────────────

static int push_err(lua_State* L, const char* msg) {
    lua_pushnil(L);
    lua_pushstring(L, msg);
    return 2;
}

// The session of the loaded plugin argument 1 names.
static PlugSession* session_arg(lua_State* L) {
    return find(luaL_checkstring(L, 1));
}

static int l_load(lua_State* L) {
    const char* path = luaL_checkstring(L, 1);
    const PlugSession* a = s_slot[PLUGIN_LIFETIME_SESSION];
    const PlugSession* b = s_slot[PLUGIN_LIFETIME_RESIDENT];
    if (a && b) {
        lua_pushnil(L);
        lua_pushfstring(L, "plugins %s and %s are loaded", a->name, b->name);
        return 2;
    }
    char err[160];
    PlugSession* s = plugin_load(path, err, sizeof(err));
    if (!s) {
        SLog.printf("[PLUGIN] load failed: %s\n", err);
        return push_err(L, err);
    }
    lua_pushstring(L, s->name);
    return 1;
}

static int l_unload(lua_State* L) {
    PlugSession* s = session_arg(L);
    if (!s) { lua_pushboolean(L, 0); return 1; }
    plugin_unload(s, "unloaded by the app");
    lua_pushboolean(L, 1);
    return 1;
}

static int l_loaded(lua_State* L) {
    PlugSession* s = lua_isnoneornil(L, 1) ? s_slot[PLUGIN_LIFETIME_SESSION] : session_arg(L);
    if (!s) { lua_pushnil(L); return 1; }
    lua_pushstring(L, s->name);
    lua_pushboolean(L, !s->worker_done);
    return 2;
}

static int l_write(lua_State* L) {
    PlugSession* s = session_arg(L);
    size_t len = 0;
    const char* cmd = luaL_checklstring(L, 2, &len);
    if (!s) return push_err(L, "that plugin is not loaded");
    if (len > PLUGIN_CMD_MAX) {
        lua_pushnil(L);
        lua_pushfstring(L, "command longer than %d bytes", PLUGIN_CMD_MAX);
        return 2;
    }
    bool ok = false;
    xSemaphoreTake(s->qlock, portMAX_DELAY);
    if (s->cmd_count < CMD_SLOTS) {
        PlugCmd& c = s->cmds[(s->cmd_head + s->cmd_count) % CMD_SLOTS];
        c.len = (uint16_t)len;
        memcpy(c.data, cmd, len);
        s->cmd_count++;
        ok = true;
    }
    xSemaphoreGive(s->qlock);
    if (!ok) return push_err(L, "command queue full");
    xTaskNotifyGive(s->task);
    lua_pushboolean(L, 1);
    return 1;
}

static int l_read(lua_State* L) {
    PlugSession* s = session_arg(L);
    if (!s) { lua_pushnil(L); return 1; }
    xSemaphoreTake(s->qlock, portMAX_DELAY);
    if (!s->res_count) {
        xSemaphoreGive(s->qlock);
        lua_pushnil(L);
        return 1;
    }
    // Copy out under the lock, then hand Lua its own string after.
    PlugResult r;
    memcpy(&r, &s->results[s->res_head], sizeof(r.len) + s->results[s->res_head].len);
    s->res_head = (uint8_t)((s->res_head + 1) % RESULT_SLOTS);
    s->res_count--;
    xSemaphoreGive(s->qlock);
    lua_pushlstring(L, r.data, r.len);
    return 1;
}

static int l_status(lua_State* L) {
    PlugSession* s = session_arg(L);
    if (!s) { lua_pushnil(L); return 1; }
    char line[PLUGIN_STATUS_MAX];
    line[0] = 0;
    call_begin(s);
    s->desc->status(line, sizeof(line));
    call_end();
    line[sizeof(line) - 1] = 0;
    lua_pushstring(L, line);
    return 1;
}

// _plugin_picture(name [, opts]) -> true, w, h | nil, err. Makes the grey
// picture in this task and hands it to the plugin's worker. The source is
// opts.image (an image of _img_open / _img_scale), else the camera session's
// latched frame (_cam_grab). opts.scale 1..4 reduces it by that factor in
// each direction; without one: 2 for a source over a million pixels, else 1.
static int l_picture(lua_State* L) {
    PlugSession* s = session_arg(L);
    int scale = 0;
    bool has_image = false;
    const void* image = NULL;
    if (lua_istable(L, 2)) {
        lua_getfield(L, 2, "scale");
        if (!lua_isnil(L, -1)) scale = (int)luaL_checkinteger(L, -1);
        lua_pop(L, 1);
        lua_getfield(L, 2, "image");
        if (!lua_isnil(L, -1)) {
            has_image = true;
            image = lua_touserdata(L, -1);
        }
        lua_pop(L, 1);
    }
    if (!s) return push_err(L, "that plugin is not loaded");
    if (__atomic_load_n(&s->pic_state, __ATOMIC_ACQUIRE) != PIC_NONE)
        return push_err(L, "the plugin still has the picture before this one");
    if (scale < 0 || scale > PIC_MAX_SCALE) return push_err(L, "scale is 1..4");

    const uint16_t* px = NULL;
    uint32_t w = 0, h = 0;
    if (has_image) {
        if (!image || !img_bridge_rgb565(image, &px, &w, &h)) return push_err(L, "not an open image");
    } else {
        const CamFrame* f = cam_capture_frame();
        if (!f) return push_err(L, "no frame (call _cam_grab first)");
        px = (const uint16_t*)f->data;
        w  = f->w;
        h  = f->h;
    }
    if (w > 0xFFFFu || h > 0xFFFFu) return push_err(L, "the picture is too big");
    if (scale == 0) scale = (w * h > PIC_AUTO_PX) ? 2 : 1;
    const int gw = (int)(w / (uint32_t)scale), gh = (int)(h / (uint32_t)scale);
    if (gw < PIC_MIN_SIDE || gh < PIC_MIN_SIDE) return push_err(L, "the picture is too small");

    const uint32_t need = (uint32_t)gw * (uint32_t)gh;
    if (s->pic_cap < need) {
        if (s->pic) heap_caps_free(s->pic);
        s->pic     = (uint8_t*)heap_caps_malloc(need, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        s->pic_cap = s->pic ? need : 0;
        if (!s->pic) {
            lua_pushnil(L);
            lua_pushfstring(L, "no memory for a %dx%d grey picture", gw, gh);
            return 2;
        }
    }
    grey_from_565(px, w, scale, s->pic, gw, gh);
    s->pic_w = (uint32_t)gw;
    s->pic_h = (uint32_t)gh;
    __atomic_store_n(&s->pic_state, PIC_READY, __ATOMIC_RELEASE);
    xTaskNotifyGive(s->task);
    lua_pushboolean(L, 1);
    lua_pushinteger(L, gw);
    lua_pushinteger(L, gh);
    return 3;
}

void plugin_register_lua(lua_State* L) {
    lua_register(L, "_plugin_load",    l_load);
    lua_register(L, "_plugin_unload",  l_unload);
    lua_register(L, "_plugin_loaded",  l_loaded);
    lua_register(L, "_plugin_write",   l_write);
    lua_register(L, "_plugin_read",    l_read);
    lua_register(L, "_plugin_status",  l_status);
    lua_register(L, "_plugin_picture", l_picture);
}
