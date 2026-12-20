// screen_out.cpp — the screen copy (contract: screen_out.h).
//
// Memory, only while a reader is open: the copy, width x height RGB565
// pixels in PSRAM (the product is the same in every orientation and in a
// game session: display_dev.h's quarter turns and the native landscape of
// module video), and per reader a changed-row bitmap and a changed-column
// range per row, sized for the longer side, in PSRAM.
//
// Locking: one spinlock (s_mux) guards the marks, the reader slots, the
// copy pointer and the geometry. Pixels are copied outside it. A feeder
// counts itself in (s_busy) when it takes the copy pointer and out after
// its last wake call; a close waits for s_busy to reach zero before it frees
// anything, so no feeder is left holding the copy, a reader's semaphore or a
// reader's wake callback.

#include "screen_out.h"
#include "display_dev.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>

typedef struct {
  bool              open;
  void            (*wake)(void* ctx);
  void*             ctx;
  SemaphoreHandle_t sem;       // screen_out_wait's, when there is no wake callback
  uint32_t*         dirty;     // one bit per row
  uint16_t*         x0;        // per row: first changed column
  uint16_t*         x1;        // per row: last changed column
  uint32_t          pending;   // rows marked
  uint16_t          cursor;    // the row take() looks at first
} Reader;

typedef struct {               // a wake-up, copied out under the lock
  void            (*wake)(void* ctx);
  void*             ctx;
  SemaphoreHandle_t sem;
} Wake;

typedef struct {               // the wake-ups of one feed call, each reader once
  Wake     wk[SCREEN_OUT_READERS];
  int      n;
  uint32_t taken;              // bit i: reader i's wake-up is in wk
} Wakes;

static portMUX_TYPE   s_mux = portMUX_INITIALIZER_UNLOCKED;
static Reader         s_rd[SCREEN_OUT_READERS];
static int            s_nopen    = 0;      // readers open; the feeders' first test reads it unlocked
static int            s_busy     = 0;      // feeders between taking the copy and their last wake call
static uint16_t*      s_copy     = NULL;
static uint32_t       s_cap_px   = 0;      // pixels allocated
static uint16_t       s_rows_cap = 0;      // rows the marks hold: the longer side
static uint16_t       s_w = 0, s_h = 0;
static uint32_t       s_gen      = 0;
static volatile bool  s_repaint  = false;

static size_t mark_words(uint16_t rows) { return ((size_t)rows + 31) / 32; }

// The feeders' first test, outside the lock: a reader opening at that moment
// gets its first picture from the repaint its open asked for.
static inline bool any_reader(void) { return __atomic_load_n(&s_nopen, __ATOMIC_RELAXED) != 0; }

// Under s_mux: reader i's wake-up, copied out for after the lock, once per
// feed call (a reader can take every row between two marks of one call).
static void wake_copy(int i, Wakes* wk) {
  if (wk->taken & (1u << i)) return;
  wk->taken |= 1u << i;
  Wake* w = &wk->wk[wk->n++];
  w->wake = s_rd[i].wake;
  w->ctx  = s_rd[i].ctx;
  w->sem  = s_rd[i].sem;
}

// Under s_mux. Marks rows y0..y0+n-1, columns c0..c1, for every open reader;
// a reader that had nothing pending gets its wake-up copied into wk.
static void mark_locked(int y0, int n, uint16_t c0, uint16_t c1, Wakes* wk) {
  for (int i = 0; i < SCREEN_OUT_READERS; i++) {
    Reader* r = &s_rd[i];
    if (!r->open) continue;
    if (r->pending == 0) wake_copy(i, wk);
    for (int y = y0; y < y0 + n; y++) {
      const uint32_t bit = 1u << (y & 31);
      uint32_t* w = &r->dirty[y >> 5];
      if (!(*w & bit)) {
        *w |= bit;
        r->pending++;
        r->x0[y] = c0;
        r->x1[y] = c1;
      } else {
        if (c0 < r->x0[y]) r->x0[y] = c0;
        if (c1 > r->x1[y]) r->x1[y] = c1;
      }
    }
  }
}

// Under s_mux: every row of the current geometry marked in full for reader
// r, nothing else.
static void mark_all_one_locked(Reader* r) {
  memset(r->dirty, 0, mark_words(s_rows_cap) * sizeof(uint32_t));
  for (int y = 0; y < s_h; y++) {
    r->dirty[y >> 5] |= 1u << (y & 31);
    r->x0[y] = 0;
    r->x1[y] = (uint16_t)(s_w - 1);
  }
  r->pending = s_h;
}

// Outside s_mux, while still counted in s_busy.
static void wake_all(const Wakes* wk) {
  for (int i = 0; i < wk->n; i++) {
    if (wk->wk[i].wake)     wk->wk[i].wake(wk->wk[i].ctx);
    else if (wk->wk[i].sem) xSemaphoreGive(wk->wk[i].sem);
  }
}

// A feeder's way in: the copy and its size, counted in s_busy. NULL with no
// reader open.
static uint16_t* feeder_enter(uint16_t* w, uint16_t* h) {
  portENTER_CRITICAL(&s_mux);
  uint16_t* copy = s_nopen ? s_copy : NULL;
  if (copy) {
    s_busy++;
    *w = s_w;
    *h = s_h;
  }
  portEXIT_CRITICAL(&s_mux);
  return copy;
}

static void feeder_leave(const Wakes* wk) {
  wake_all(wk);
  portENTER_CRITICAL(&s_mux);
  s_busy--;
  portEXIT_CRITICAL(&s_mux);
}

void screen_out_rect(int x, int y, int w, int h, const uint16_t* px) {
  if (!any_reader() || !px) return;
  uint16_t cw, ch;
  uint16_t* copy = feeder_enter(&cw, &ch);
  if (!copy) return;

  // Clip to the copy; the source keeps its own stride (w pixels).
  int sx = 0, sy = 0;
  int dx = x, dy = y, dw = w, dh = h;
  if (dx < 0) { sx = -dx; dw += dx; dx = 0; }
  if (dy < 0) { sy = -dy; dh += dy; dy = 0; }
  if (dx + dw > cw) dw = cw - dx;
  if (dy + dh > ch) dh = ch - dy;

  // Only what differs from the copy is written and marked: a row equal to
  // the copy is neither, a changed row from its first to its last differing
  // pixel. A game hands over its whole frame every time, most of it as it
  // was; a reader then has only the change to take.
  Wakes wk = {};
  for (int r = 0; r < dh && dw > 0; r++) {
    uint16_t* dst = copy + (size_t)(dy + r) * cw + dx;
    const uint16_t* src = px + (size_t)(sy + r) * w + sx;
    if (memcmp(dst, src, (size_t)dw * sizeof(uint16_t)) == 0) continue;
    int a = 0, b = dw - 1;
    while (dst[a] == src[a]) a++;
    while (dst[b] == src[b]) b--;
    memcpy(dst + a, src + a, (size_t)(b - a + 1) * sizeof(uint16_t));
    portENTER_CRITICAL(&s_mux);
    // Marked only in the geometry the pixels were written for: a reset in
    // between has cleared the copy and marked every row itself.
    if (s_copy == copy && s_w == cw && s_h == ch)
      mark_locked(dy + r, 1, (uint16_t)(dx + a), (uint16_t)(dx + b), &wk);
    portEXIT_CRITICAL(&s_mux);
  }
  feeder_leave(&wk);
}

void screen_out_fill_black(void) {
  if (!any_reader()) return;
  uint16_t cw, ch;
  uint16_t* copy = feeder_enter(&cw, &ch);
  if (!copy) return;
  memset(copy, 0, (size_t)cw * ch * sizeof(uint16_t));
  Wakes wk = {};
  portENTER_CRITICAL(&s_mux);
  if (s_copy == copy && s_w == cw && s_h == ch)
    mark_locked(0, ch, 0, (uint16_t)(cw - 1), &wk);
  portEXIT_CRITICAL(&s_mux);
  feeder_leave(&wk);
}

// The backends call this after they cleared the panel for a new geometry;
// the UI or the game then draws a whole new picture, which replaces
// anything a feeder wrote while the reset ran.
void screen_out_reset(void) {
  if (!any_reader()) return;
  const int w = display_dev_width();
  const int h = display_dev_height();
  uint16_t cw, ch;
  uint16_t* copy = feeder_enter(&cw, &ch);
  if (!copy) return;
  if ((uint32_t)w * (uint32_t)h > s_cap_px || w > s_rows_cap || h > s_rows_cap) {
    // display_dev.h: a quarter turn swaps the sides and module video is the
    // native landscape, so the area never grows. A backend that broke that
    // would have the copy written past its end.
    printf("[SCREEN_OUT] FATAL: geometry %dx%d does not fit the copy (%lu px, %u rows)\n",
           w, h, (unsigned long)s_cap_px, (unsigned)s_rows_cap);
    abort();
  }
  memset(copy, 0, (size_t)s_cap_px * sizeof(uint16_t));
  Wakes wk = {};
  portENTER_CRITICAL(&s_mux);
  if (s_copy == copy) {
    s_w = (uint16_t)w;
    s_h = (uint16_t)h;
    s_gen++;
    for (int i = 0; i < SCREEN_OUT_READERS; i++) {
      Reader* r = &s_rd[i];
      if (!r->open) continue;
      if (r->pending == 0) wake_copy(i, &wk);
      mark_all_one_locked(r);
      r->cursor = 0;
    }
  }
  portEXIT_CRITICAL(&s_mux);
  feeder_leave(&wk);
}

bool screen_out_repaint_take(void) {
  if (!s_repaint) return false;
  return __atomic_exchange_n(&s_repaint, false, __ATOMIC_ACQ_REL);
}

int screen_out_open(void (*wake)(void* ctx), void* ctx) {
  const int w = display_dev_width();
  const int h = display_dev_height();
  if (w <= 0 || h <= 0) return -1;
  const uint16_t rows = (uint16_t)(w > h ? w : h);

  // Allocated outside the lock. A copy made for a first open that lost a
  // race with another first open is freed below.
  uint32_t* dirty = (uint32_t*)heap_caps_calloc(mark_words(rows), sizeof(uint32_t),
                                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  uint16_t* x0 = (uint16_t*)heap_caps_malloc((size_t)rows * sizeof(uint16_t),
                                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  uint16_t* x1 = (uint16_t*)heap_caps_malloc((size_t)rows * sizeof(uint16_t),
                                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  SemaphoreHandle_t sem = wake ? NULL : xSemaphoreCreateBinary();
  uint16_t* copy = NULL;
  int id = -1;
  if (dirty && x0 && x1 && (wake || sem)) {
    // Twice at most: the copy can go away (the last other reader closed)
    // between the test and the lock.
    for (int attempt = 0; attempt < 2 && id < 0; attempt++) {
      if (!copy && !s_copy)
        copy = (uint16_t*)heap_caps_calloc((size_t)w * h, sizeof(uint16_t),
                                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
      bool retry = false;
      portENTER_CRITICAL(&s_mux);
      if (!s_copy && !copy) {
        retry = true;                       // allocate, then look again
      } else if (!s_copy || rows <= s_rows_cap) {
        for (int i = 0; i < SCREEN_OUT_READERS; i++)
          if (!s_rd[i].open) { id = i; break; }
      }
      if (id >= 0) {
        if (!s_copy) {
          s_copy     = copy;
          copy       = NULL;                // installed: not freed below
          s_cap_px   = (uint32_t)w * (uint32_t)h;
          s_rows_cap = rows;
          s_w        = (uint16_t)w;
          s_h        = (uint16_t)h;
          s_gen++;
          s_repaint  = true;
        }
        Reader* r = &s_rd[id];
        r->wake   = wake;
        r->ctx    = ctx;
        r->sem    = sem;
        r->dirty  = dirty;
        r->x0     = x0;
        r->x1     = x1;
        r->cursor = 0;
        r->open   = true;
        mark_all_one_locked(r);
        s_nopen++;
        dirty = NULL; x0 = NULL; x1 = NULL; sem = NULL;   // the reader's now
      }
      portEXIT_CRITICAL(&s_mux);
      if (!retry) break;
    }
  }
  if (copy)  heap_caps_free(copy);
  if (dirty) heap_caps_free(dirty);
  if (x0)    heap_caps_free(x0);
  if (x1)    heap_caps_free(x1);
  if (sem)   vSemaphoreDelete(sem);
  return id;
}

void screen_out_close(int id) {
  if (id < 0 || id >= SCREEN_OUT_READERS) return;
  Reader* r = &s_rd[id];
  uint16_t* copy = NULL;
  portENTER_CRITICAL(&s_mux);
  if (!r->open) {
    portEXIT_CRITICAL(&s_mux);
    return;
  }
  r->open = false;
  s_nopen--;
  uint32_t* dirty = r->dirty;
  uint16_t* x0 = r->x0;
  uint16_t* x1 = r->x1;
  SemaphoreHandle_t sem = r->sem;
  r->dirty = NULL; r->x0 = NULL; r->x1 = NULL; r->sem = NULL;
  r->wake = NULL; r->ctx = NULL; r->pending = 0;
  if (s_nopen == 0) {
    copy = s_copy;
    s_copy = NULL;
    s_cap_px = 0;
    s_rows_cap = 0;
    s_repaint = false;
  }
  portEXIT_CRITICAL(&s_mux);

  // A feeder that took the copy or this reader's wake-up before the lock
  // above may still be using them.
  for (;;) {
    portENTER_CRITICAL(&s_mux);
    const int busy = s_busy;
    portEXIT_CRITICAL(&s_mux);
    if (busy == 0) break;
    vTaskDelay(1);
  }
  if (copy) heap_caps_free(copy);
  heap_caps_free(dirty);
  heap_caps_free(x0);
  heap_caps_free(x1);
  if (sem) vSemaphoreDelete(sem);
}

bool screen_out_info(int id, ScreenOutInfo* out) {
  if (id < 0 || id >= SCREEN_OUT_READERS || !out) return false;
  portENTER_CRITICAL(&s_mux);
  const bool ok = s_rd[id].open;
  if (ok) {
    out->w   = s_w;
    out->h   = s_h;
    out->gen = s_gen;
  }
  portEXIT_CRITICAL(&s_mux);
  return ok;
}

bool screen_out_take(int id, ScreenOutSpan* out) {
  if (id < 0 || id >= SCREEN_OUT_READERS || !out) return false;
  bool found = false;
  portENTER_CRITICAL(&s_mux);
  Reader* r = &s_rd[id];
  if (r->open && r->pending && s_h) {
    // From the cursor's row to the end, then from the top back to it: the
    // cursor's word first from the cursor's bit, then every word once, the
    // cursor's word last in full. No bit at or past s_h is ever set.
    const uint16_t rows  = s_h;
    const uint16_t words = (uint16_t)mark_words(rows);
    const uint16_t start = r->cursor < rows ? r->cursor : 0;
    uint16_t wi = (uint16_t)(start >> 5);
    uint32_t word = r->dirty[wi] & (~0u << (start & 31));
    uint16_t y = 0;
    for (uint16_t n = 0; n <= words; n++) {
      if (word) {
        y = (uint16_t)(wi * 32 + __builtin_ctz(word));
        found = y < rows;
        break;
      }
      wi = (uint16_t)(wi + 1 < words ? wi + 1 : 0);
      word = r->dirty[wi];
    }
    if (found) {
      r->dirty[y >> 5] &= ~(1u << (y & 31));
      r->pending--;
      out->y   = y;
      out->x0  = r->x0[y];
      out->x1  = r->x1[y];
      out->gen = s_gen;
      r->cursor = (uint16_t)(y + 1 < rows ? y + 1 : 0);
    }
  }
  portEXIT_CRITICAL(&s_mux);
  return found;
}

const uint16_t* screen_out_row(int id, uint16_t y) {
  if (id < 0 || id >= SCREEN_OUT_READERS) return NULL;
  const uint16_t* p = NULL;
  portENTER_CRITICAL(&s_mux);
  if (s_rd[id].open && s_copy && y < s_h) p = s_copy + (size_t)y * s_w;
  portEXIT_CRITICAL(&s_mux);
  return p;
}

bool screen_out_wait(int id, uint32_t timeout_ms) {
  if (id < 0 || id >= SCREEN_OUT_READERS) return false;
  Reader* r = &s_rd[id];
  portENTER_CRITICAL(&s_mux);
  const bool open = r->open;
  const bool now  = open && r->pending > 0;
  SemaphoreHandle_t sem = r->sem;
  portEXIT_CRITICAL(&s_mux);
  if (!open || !sem) return now;
  if (now) {
    xSemaphoreTake(sem, 0);                 // drop a give for what is pending already
    return true;
  }
  xSemaphoreTake(sem, pdMS_TO_TICKS(timeout_ms));
  portENTER_CRITICAL(&s_mux);
  const bool pending = r->open && r->pending > 0;
  portEXIT_CRITICAL(&s_mux);
  return pending;
}
