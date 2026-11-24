// cam_qr.cpp — see cam_qr.h.
//
// T-Display P4 builds: quirc (lib/quirc, p4/components/quirc). Every other
// board: no decoder, the calls fail.

#include "cam_qr.h"

#if defined(BOARD_TDISPLAY_P4)

#include <Arduino.h>
#include <stdio.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"   // xTaskCreatePinnedToCoreWithCaps
#include "quirc.h"

#include "../meshpunk_sync.h"   // SLog

// quirc_decode keeps an 8.9 KB work area on its stack. The stack is in
// PSRAM. Core 0 runs the Lua and LVGL loop (CONFIG_ARDUINO_RUNNING_CORE=0,
// priority 1), which a scan must not hold up: the worker runs on core 1 at
// priority 1, with the firmware's other background workers there (lua_net,
// tile_fetch, audioplug); sound_task and mic_reader are above it.
#define QR_STACK     16384
#define QR_PRIORITY  1
#define QR_CORE      1
#define QR_MAX_SCALE 4
#define QR_AUTO_PX   1000000   // automatic scale: frames over this many pixels get 2

enum { QR_IDLE = 0, QR_BUSY, QR_DONE };

// The decoder's own structures and the result, in one PSRAM block.
typedef struct {
  struct quirc_code code;
  struct quirc_data data;
  CamQrResult       res;
  uint8_t*          img;          // the grey picture (quirc_begin's buffer), img_w x img_h
  int               img_w, img_h;
  uint32_t          scans;        // finished (worker)
  uint32_t          started;      // started (caller): every second scan is a "bright" one
  uint8_t           bright[256];  // the "bright" tone curve: 255 * (v / 255)^4
  uint8_t*          blocks;       // binarize(): one value per 8 x 8 block, PSRAM
  size_t            blocks_len;
} QrWork;

// Black and white from local thresholds (the hybrid binarizer of the ZXing
// project): each 8 x 8 block gets the mean of its pixels, or for a block
// without contrast a value from its neighbours; each pixel is compared with
// the mean of the 5 x 5 blocks around its own. quirc's own threshold is one
// value for the whole picture (Otsu's), which a lit screen in a dark room
// sets between the room and the screen, so a code on the screen comes out
// all white. Writes 0 and 255 over the grey values; quirc's threshold then
// falls between the two. w and h at least 40.
static void binarize(uint8_t* img, int w, int h, uint8_t* bp) {
  const int sw = (w + 7) >> 3, sh = (h + 7) >> 3;
  const int maxx = w - 8, maxy = h - 8;
  for (int by = 0; by < sh; by++) {
    const int yo = (by << 3) > maxy ? maxy : (by << 3);
    for (int bx = 0; bx < sw; bx++) {
      const int xo = (bx << 3) > maxx ? maxx : (bx << 3);
      uint32_t sum = 0;
      int mn = 255, mx = 0;
      for (int yy = 0; yy < 8; yy++) {
        const uint8_t* p = img + (size_t)(yo + yy) * w + xo;
        for (int xx = 0; xx < 8; xx++) {
          const int v = p[xx];
          sum += (uint32_t)v;
          if (v < mn) mn = v;
          if (v > mx) mx = v;
        }
      }
      int avg = (int)(sum >> 6);
      if (mx - mn <= 24) {                     // no contrast: light, unless the neighbours say dark
        avg = mn / 2;
        if (by > 0 && bx > 0) {
          const int nb = (bp[(by - 1) * sw + bx] + 2 * bp[by * sw + bx - 1] + bp[(by - 1) * sw + bx - 1]) / 4;
          if (mn < nb) avg = nb;
        }
      }
      bp[by * sw + bx] = (uint8_t)avg;
    }
  }
  for (int by = 0; by < sh; by++) {
    const int top = by < 2 ? 2 : (by > sh - 3 ? sh - 3 : by);
    const int y1 = (by << 3) + 8 < h ? (by << 3) + 8 : h;
    for (int bx = 0; bx < sw; bx++) {
      const int left = bx < 2 ? 2 : (bx > sw - 3 ? sw - 3 : bx);
      int sum = 0;
      for (int dy = -2; dy <= 2; dy++) {
        const uint8_t* r = bp + (top + dy) * sw + left;
        sum += r[-2] + r[-1] + r[0] + r[1] + r[2];
      }
      const int t = sum / 25;
      const int x1 = (bx << 3) + 8 < w ? (bx << 3) + 8 : w;
      for (int y = by << 3; y < y1; y++) {
        uint8_t* p = img + (size_t)y * w;
        for (int x = bx << 3; x < x1; x++) p[x] = (p[x] <= t) ? 0 : 255;
      }
    }
  }
}

static QrWork*       s_w      = NULL;
static struct quirc* s_q      = NULL;
static TaskHandle_t  s_task   = NULL;
static int           s_state  = QR_IDLE;  // read and written with __atomic_*
static int           s_cancel = 0;        // cam_qr_end's request to stop a scan; __atomic_*

bool cam_qr_supported(void) { return true; }

// quirc calls this before it fits each candidate grid (lib/quirc/MESHPUNK.md):
// a picture with many capstones gives up to 64 of them (a 900x900 page of
// nine codes: 24.6 s for one scan on the P4). The 1-tick wait lets core 1's
// idle task run (the task watchdog checks it every 5 s); a stop request ends
// the search.
extern "C" int quirc_grid_hook(void) {
  if (__atomic_load_n(&s_cancel, __ATOMIC_ACQUIRE)) return 1;
  vTaskDelay(1);
  return 0;
}

static inline uint32_t luma565(uint16_t v) {
  // 77, 150 and 29 / 256 of the 8-bit red, green and blue.
  return (((v >> 11) & 31u) * 633u + ((v >> 5) & 63u) * 607u + (v & 31u) * 239u) >> 8;
}

// The worker: one scan per notification. It writes the result, then the
// state; the reader takes the state first, then the result.
static void qr_task(void* arg) {
  (void)arg;
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    const uint32_t t0 = millis();
    CamQrResult* r = &s_w->res;
    uint8_t* img = s_w->img;
    const size_t n = (size_t)s_w->img_w * s_w->img_h;
    // A "bright" scan first stretches the top of the grey range: the
    // camera's tone curve leaves the dark modules of an overexposed code
    // (a lit screen in a dark room) only a few levels below its white.
    if (r->bright)
      for (size_t i = 0; i < n; i++) img[i] = s_w->bright[img[i]];
    binarize(img, s_w->img_w, s_w->img_h, s_w->blocks);
    quirc_end(s_q);
    // A stopped scan's result is never read (cam_qr_end drops it).
    r->codes = __atomic_load_n(&s_cancel, __ATOMIC_ACQUIRE) ? 0 : quirc_count(s_q);
    for (int i = 0; i < r->codes; i++) {
      quirc_extract(s_q, i, &s_w->code);
      quirc_decode_error_t e = quirc_decode(&s_w->code, &s_w->data);
      if (e == QUIRC_ERROR_DATA_ECC) {        // a mirrored code (ISO 18004:2015)
        quirc_flip(&s_w->code);
        e = quirc_decode(&s_w->code, &s_w->data);
      }
      if (e == QUIRC_SUCCESS) {
        static const char k_ecc[4] = { 'M', 'L', 'H', 'Q' };   // QUIRC_ECC_LEVEL_M .. _Q
        const int lvl = s_w->data.ecc_level;
        r->text      = s_w->data.payload;
        r->len       = (size_t)s_w->data.payload_len;
        r->version   = s_w->data.version;
        r->ecc       = (lvl >= 0 && lvl < 4) ? k_ecc[lvl] : '?';
        r->data_type = s_w->data.data_type;
        r->eci       = s_w->data.eci;
        r->error     = NULL;
        break;
      }
      if (!r->error) r->error = quirc_strerror(e);
    }
    r->scan_ms = millis() - t0;
    s_w->scans++;
    __atomic_store_n(&s_state, QR_DONE, __ATOMIC_RELEASE);
  }
}

static bool qr_setup(char* err, size_t err_n) {
  if (!s_w) {
    s_w = (QrWork*)heap_caps_calloc(1, sizeof(QrWork), MALLOC_CAP_SPIRAM);
    if (!s_w) { snprintf(err, err_n, "no memory for the QR decoder"); return false; }
    for (uint32_t v = 0; v < 256; v++)
      s_w->bright[v] = (uint8_t)(((uint64_t)v * v * v * v + 8290687u) / 16581375u);   // 255^3
  }
  if (!s_q) {
    s_q = quirc_new();
    if (!s_q) { snprintf(err, err_n, "no memory for the QR decoder"); return false; }
  }
  if (!s_task) {
    if (xTaskCreatePinnedToCoreWithCaps(qr_task, "cam_qr", QR_STACK, NULL, QR_PRIORITY, &s_task, QR_CORE,
                                        MALLOC_CAP_SPIRAM) != pdPASS) {
      s_task = NULL;
      SLog.println("[CAM] FAIL: QR decoder task not created");
      snprintf(err, err_n, "the QR decoder did not start (see the log)");
      return false;
    }
  }
  return true;
}

bool cam_qr_scan(const CamFrame* f, int scale, char* err, size_t err_n) {
  if (__atomic_load_n(&s_state, __ATOMIC_ACQUIRE) == QR_BUSY) {
    snprintf(err, err_n, "a scan is running");
    return false;
  }
  if (scale < 0 || scale > QR_MAX_SCALE) {
    snprintf(err, err_n, "scale is 1..%d", QR_MAX_SCALE);
    return false;
  }
  if (scale == 0) scale = ((uint32_t)f->w * f->h > QR_AUTO_PX) ? 2 : 1;
  const int gw = f->w / scale, gh = f->h / scale;
  if (gw < 40 || gh < 40) {
    snprintf(err, err_n, "the frame is too small");
    return false;
  }
  if (!qr_setup(err, err_n)) return false;
  const size_t nblocks = (size_t)((gw + 7) >> 3) * ((gh + 7) >> 3);
  if (s_w->blocks_len < nblocks) {
    heap_caps_free(s_w->blocks);
    s_w->blocks = (uint8_t*)heap_caps_malloc(nblocks, MALLOC_CAP_SPIRAM);
    s_w->blocks_len = s_w->blocks ? nblocks : 0;
    if (!s_w->blocks) {
      snprintf(err, err_n, "no memory for the QR decoder");
      return false;
    }
  }

  const uint32_t t0 = millis();
  int qw = 0, qh = 0;
  quirc_begin(s_q, &qw, &qh);
  if (qw != gw || qh != gh) {
    if (quirc_resize(s_q, gw, gh) != 0) {
      snprintf(err, err_n, "no memory for a %dx%d grey picture", gw, gh);
      return false;
    }
  }
  uint8_t* img = quirc_begin(s_q, NULL, NULL);
  s_w->img   = img;
  s_w->img_w = gw;
  s_w->img_h = gh;
  const uint16_t* px = (const uint16_t*)f->data;
  if (scale == 1) {
    for (int y = 0; y < gh; y++) {
      const uint16_t* row = px + (size_t)y * f->w;
      uint8_t* out = img + (size_t)y * gw;
      for (int x = 0; x < gw; x++) out[x] = (uint8_t)luma565(row[x]);
    }
  } else {
    // The mean of each scale x scale block: its sum times 65536 / scale^2,
    // rounded up (exact for 2 and 4, at most 255 for 3).
    const uint32_t n = (uint32_t)scale * scale;
    const uint32_t recip = (65536u + n - 1) / n;
    for (int gy = 0; gy < gh; gy++) {
      const uint16_t* top = px + (size_t)gy * scale * f->w;
      uint8_t* out = img + (size_t)gy * gw;
      for (int gx = 0; gx < gw; gx++) {
        uint32_t sum = 0;
        for (int dy = 0; dy < scale; dy++) {
          const uint16_t* p = top + (size_t)dy * f->w + (size_t)gx * scale;
          for (int dx = 0; dx < scale; dx++) sum += luma565(p[dx]);
        }
        out[gx] = (uint8_t)((sum * recip) >> 16);
      }
    }
  }
  CamQrResult* r = &s_w->res;
  memset(r, 0, sizeof(*r));
  r->w       = (uint16_t)gw;
  r->h       = (uint16_t)gh;
  r->bright  = (s_w->started++ & 1u) != 0;
  r->grey_ms = millis() - t0;
  __atomic_store_n(&s_state, QR_BUSY, __ATOMIC_RELEASE);
  xTaskNotifyGive(s_task);
  return true;
}

bool cam_qr_poll(CamQrResult* out) {
  if (__atomic_load_n(&s_state, __ATOMIC_ACQUIRE) != QR_DONE) return false;
  *out = s_w->res;
  __atomic_store_n(&s_state, QR_IDLE, __ATOMIC_RELEASE);
  return true;
}

void cam_qr_end(void) {
  __atomic_store_n(&s_cancel, 1, __ATOMIC_RELEASE);
  while (__atomic_load_n(&s_state, __ATOMIC_ACQUIRE) == QR_BUSY) vTaskDelay(pdMS_TO_TICKS(5));
  if (s_task) {
    // After its last result the worker goes back to waiting; it is deleted
    // only from there.
    while (eTaskGetState(s_task) != eBlocked) vTaskDelay(pdMS_TO_TICKS(1));
    SLog.printf("[CAM] QR decoder: %lu scans, its stack never below %u bytes free\n",
                (unsigned long)(s_w ? s_w->scans : 0), (unsigned)uxTaskGetStackHighWaterMark(s_task));
    vTaskDeleteWithCaps(s_task);
    s_task = NULL;
  }
  if (s_q) { quirc_destroy(s_q); s_q = NULL; }
  if (s_w) { heap_caps_free(s_w->blocks); heap_caps_free(s_w); s_w = NULL; }
  __atomic_store_n(&s_state, QR_IDLE, __ATOMIC_RELEASE);
  __atomic_store_n(&s_cancel, 0, __ATOMIC_RELEASE);
}

#else  // no decoder on this board

#include <stdio.h>

bool cam_qr_supported(void) { return false; }

bool cam_qr_scan(const CamFrame*, int, char* err, size_t err_n) {
  snprintf(err, err_n, "no QR decoder on this device");
  return false;
}

bool cam_qr_poll(CamQrResult*) { return false; }
void cam_qr_end(void) {}

#endif
