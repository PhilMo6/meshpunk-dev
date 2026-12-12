// input_pointer.cpp — pointing devices (contract: input_pointer.h).

#include "input_pointer.h"

#include <freertos/FreeRTOS.h>

// A sum is held within these bounds, so it cannot overflow while no reader
// takes it.
#define SUM_LIMIT 30000

// open: the source is a mouse (input_pointer.h).
struct PointerSource {
    bool     open;
    uint32_t buttons;
};

static PointerSource s_src[INPUT_POINTER_SOURCES];
static int s_dx = 0, s_dy = 0, s_wheel = 0, s_left_presses = 0;
static bool s_placed = false;       // a spot came since the previous take
static int  s_px = 0, s_py = 0;     // the newest spot
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

static int sum_add(int sum, int v) {
    sum += v;
    if (sum >  SUM_LIMIT) sum =  SUM_LIMIT;
    if (sum < -SUM_LIMIT) sum = -SUM_LIMIT;
    return sum;
}

void input_pointer_drop(int src) {
    if (src < 0 || src >= INPUT_POINTER_SOURCES) return;
    portENTER_CRITICAL(&s_mux);
    s_src[src].open    = false;
    s_src[src].buttons = 0;
    portEXIT_CRITICAL(&s_mux);
}

void input_pointer_feed(int src, int dx, int dy, int wheel, uint32_t buttons) {
    if (src < 0 || src >= INPUT_POINTER_SOURCES) return;
    portENTER_CRITICAL(&s_mux);
    // A source becomes a mouse at its first report of anything.
    if (!s_src[src].open && (dx || dy || wheel || buttons)) {
        s_src[src].open    = true;
        s_src[src].buttons = 0;
    }
    if (s_src[src].open) {
        s_dx    = sum_add(s_dx, dx);
        s_dy    = sum_add(s_dy, dy);
        s_wheel = sum_add(s_wheel, wheel);
        if ((buttons & INPUT_POINTER_LEFT) && !(s_src[src].buttons & INPUT_POINTER_LEFT))
            s_left_presses = sum_add(s_left_presses, 1);
        s_src[src].buttons = buttons;
    }
    portEXIT_CRITICAL(&s_mux);
}

void input_pointer_place(int src, int x, int y) {
    if (src < 0 || src >= INPUT_POINTER_SOURCES) return;
    portENTER_CRITICAL(&s_mux);
    if (!s_src[src].open) {
        s_src[src].open    = true;
        s_src[src].buttons = 0;
    }
    s_dx = 0;
    s_dy = 0;
    s_placed = true;
    s_px = sum_add(0, x);
    s_py = sum_add(0, y);
    portEXIT_CRITICAL(&s_mux);
}

bool input_pointer_take(int* dx, int* dy, int* wheel, int* left_presses, int* x, int* y) {
    portENTER_CRITICAL(&s_mux);
    int mx = s_dx, my = s_dy, w = s_wheel, p = s_left_presses;
    bool placed = s_placed;
    int px = s_px, py = s_py;
    s_dx = s_dy = s_wheel = s_left_presses = 0;
    s_placed = false;
    portEXIT_CRITICAL(&s_mux);
    if (dx)           *dx = mx;
    if (dy)           *dy = my;
    if (wheel)        *wheel = w;
    if (left_presses) *left_presses = p;
    if (placed && x)  *x = px;
    if (placed && y)  *y = py;
    return placed;
}

uint32_t input_pointer_buttons(void) {
    uint32_t b = 0;
    portENTER_CRITICAL(&s_mux);
    for (int i = 0; i < INPUT_POINTER_SOURCES; i++)
        if (s_src[i].open) b |= s_src[i].buttons;
    portEXIT_CRITICAL(&s_mux);
    return b;
}

bool input_pointer_any(void) {
    bool any = false;
    portENTER_CRITICAL(&s_mux);
    for (int i = 0; i < INPUT_POINTER_SOURCES && !any; i++)
        any = s_src[i].open;
    portEXIT_CRITICAL(&s_mux);
    return any;
}
