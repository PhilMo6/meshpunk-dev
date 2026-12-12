// input_ext.cpp — input from outside the board's own devices (contract:
// input_ext.h).

#include "input_ext.h"

#include <string.h>
#include <freertos/FreeRTOS.h>

#include "input_dev.h"        // the nav and keyboard step counters
#include "input_pointer.h"    // a source's pointer
#include "../elf_host.h"      // elf_input_inject, elf_input_active

static_assert(INPUT_POINTER_SOURCES == INPUT_EXT_SOURCES,
              "input_pointer.h keys its sources by input_ext's source number");

struct ExtSource {
    bool     open;
    uint8_t  held[16];   // one bit per character code
    uint8_t  nheld;      // 0 = holds nothing
    uint32_t mods;       // INPUT_EXT_MOD_*
    uint8_t  touch_n;    // touch points held now, 0 to INPUT_EXT_TOUCH_MAX
    int16_t  tx[INPUT_EXT_TOUCH_MAX];
    int16_t  ty[INPUT_EXT_TOUCH_MAX];
};

static ExtSource    s_src[INPUT_EXT_SOURCES];
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

static bool src_ok(int src) { return src >= 0 && src < INPUT_EXT_SOURCES; }

// The pointer calls run inside s_mux (input_pointer takes its own lock
// inside it; lock order: s_mux, then input_pointer's), so a report and a
// close never interleave.

// Caller holds s_mux.
static void src_empty(int src) {
    memset(s_src[src].held, 0, sizeof(s_src[src].held));
    s_src[src].nheld = 0;
    s_src[src].mods = 0;
    s_src[src].touch_n = 0;
    input_pointer_drop(src);
}

int input_ext_open(void) {
    int got = -1;
    portENTER_CRITICAL(&s_mux);
    for (int i = 0; i < INPUT_EXT_SOURCES; i++) {
        if (s_src[i].open) continue;
        src_empty(i);
        s_src[i].open = true;
        got = i;
        break;
    }
    portEXIT_CRITICAL(&s_mux);
    return got;
}

void input_ext_clear(int src) {
    if (!src_ok(src)) return;
    portENTER_CRITICAL(&s_mux);
    src_empty(src);
    portEXIT_CRITICAL(&s_mux);
}

void input_ext_close(int src) {
    if (!src_ok(src)) return;
    portENTER_CRITICAL(&s_mux);
    src_empty(src);
    s_src[src].open = false;
    portEXIT_CRITICAL(&s_mux);
}

void input_ext_set_held(int src, const bool held[128], int n) {
    if (!src_ok(src) || !held) return;
    uint8_t bits[16] = {0};
    for (int c = 0; c < 128; c++)
        if (held[c]) bits[c >> 3] |= (uint8_t)(1u << (c & 7));
    portENTER_CRITICAL(&s_mux);
    if (s_src[src].open) {
        memcpy(s_src[src].held, bits, sizeof(bits));
        s_src[src].nheld = (uint8_t)(n > 127 ? 127 : (n < 0 ? 0 : n));
    }
    portEXIT_CRITICAL(&s_mux);
}

bool input_ext_snapshot(bool out[128]) {
    uint8_t bits[16] = {0};
    int n = 0;
    portENTER_CRITICAL(&s_mux);
    for (int i = 0; i < INPUT_EXT_SOURCES; i++) {
        if (!s_src[i].open || !s_src[i].nheld) continue;
        n += s_src[i].nheld;
        for (int b = 0; b < 16; b++) bits[b] |= s_src[i].held[b];
    }
    portEXIT_CRITICAL(&s_mux);
    if (n == 0) return false;
    for (int c = 0; c < 128; c++) out[c] = ((bits[c >> 3] >> (c & 7)) & 1) != 0;
    return true;
}

void input_ext_pointer(int src, int dx, int dy, int wheel, uint32_t buttons) {
    if (!src_ok(src)) return;
    portENTER_CRITICAL(&s_mux);
    if (s_src[src].open) input_pointer_feed(src, dx, dy, wheel, buttons);
    portEXIT_CRITICAL(&s_mux);
}

void input_ext_place(int src, int x, int y) {
    if (!src_ok(src)) return;
    portENTER_CRITICAL(&s_mux);
    if (s_src[src].open) input_pointer_place(src, x, y);
    portEXIT_CRITICAL(&s_mux);
}

void input_ext_touch(int src, int n, const int16_t* xs, const int16_t* ys) {
    if (!src_ok(src)) return;
    if (n < 0 || !xs || !ys) n = 0;
    if (n > INPUT_EXT_TOUCH_MAX) n = INPUT_EXT_TOUCH_MAX;
    portENTER_CRITICAL(&s_mux);
    if (s_src[src].open) {
        for (int i = 0; i < n; i++) {
            s_src[src].tx[i] = xs[i];
            s_src[src].ty[i] = ys[i];
        }
        s_src[src].touch_n = (uint8_t)n;
    }
    portEXIT_CRITICAL(&s_mux);
}

int input_ext_touch_merge(int16_t* xs, int16_t* ys, int n, int max) {
    if (!xs || !ys || n < 0) return n < 0 ? 0 : n;
    portENTER_CRITICAL(&s_mux);
    for (int i = 0; i < INPUT_EXT_SOURCES && n < max; i++) {
        if (!s_src[i].open) continue;
        for (int k = 0; k < s_src[i].touch_n && n < max; k++) {
            xs[n] = s_src[i].tx[k];
            ys[n] = s_src[i].ty[k];
            n++;
        }
    }
    portEXIT_CRITICAL(&s_mux);
    return n;
}

void input_ext_mods(int src, uint32_t levels) {
    if (!src_ok(src)) return;
    portENTER_CRITICAL(&s_mux);
    if (s_src[src].open) s_src[src].mods = levels;
    portEXIT_CRITICAL(&s_mux);
}

uint32_t input_ext_mods_all(void) {
    uint32_t m = 0;
    portENTER_CRITICAL(&s_mux);
    for (int i = 0; i < INPUT_EXT_SOURCES; i++)
        if (s_src[i].open) m |= s_src[i].mods;
    portEXIT_CRITICAL(&s_mux);
    return m;
}

void input_ext_key(uint8_t code, bool pressed) {
    elf_input_inject(code, pressed ? 1 : 0);
}

void input_ext_nav(int up, int down, int left, int right, int click) {
    if (up    > 0) nav_step_up    += up;
    if (down  > 0) nav_step_down  += down;
    if (left  > 0) nav_step_left  += left;
    if (right > 0) nav_step_right += right;
    if (click > 0) nav_step_click += click;
}

void input_ext_kbd_nav(int up, int down, int left, int right) {
    if (up    > 0) kbd_step_up    += up;
    if (down  > 0) kbd_step_down  += down;
    if (left  > 0) kbd_step_left  += left;
    if (right > 0) kbd_step_right += right;
}

bool input_ext_module_active(void) {
    return elf_input_active();
}
