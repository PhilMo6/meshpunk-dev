// cam_capture.cpp — see cam_capture.h.

#include "cam_capture.h"
#include "cam_qr.h"

#include <Arduino.h>
#include <errno.h>
#include <string.h>
#include <lvgl.h>
#include <esp_heap_caps.h>

#include "../meshpunk_fs.h"
#include "../meshpunk_sync.h"   // SLog, sd_spi_take
#include "../usb_manager.h"     // UsbFlashGuardIf

extern void sd_spi_release();

#define STATS_STEP   4          // statistics read every 4th pixel of every 4th row
#define WRITE_CHUNK  65536      // file writes go out in pieces of this size
#define N_CONTROLS   4          // CamControl values

// ── The cameras ──────────────────────────────────────────────────────────────

typedef struct {
  const char* id;
  const char* (*name)(void);
  bool (*present)(void);
  int  (*modes)(CamMode*, int);
  int  (*upright_turn)(void);
  bool (*start)(int);
  void (*stop)(void);
  bool (*frame)(uint32_t, CamFrame*);
  void (*frame_release)(void);
  bool (*set)(CamControl, int);       // NULL: a camera without controls
  void (*status)(CamHwStatus*);
} CamSource;

static bool        sensor_present(void) { return cam_hw_kind() != CAM_DEV_NONE; }
static const char* sensor_name(void)    { return cam_hw_kind() == CAM_DEV_OV2710 ? "OV2710" : "camera"; }
static const char* usb_name(void)       { return "USB camera"; }
static int         usb_upright(void)    { return 0; }

static const CamSource k_sources[CAM_MAX_CAMERAS] = {
  { "sensor", sensor_name, sensor_present, cam_hw_modes, cam_hw_upright_turn, cam_hw_start, cam_hw_stop,
    cam_hw_frame, cam_hw_frame_release, cam_hw_set, cam_hw_status },
  { "usb", usb_name, cam_usb_present, cam_usb_modes, usb_upright, cam_usb_start, cam_usb_stop,
    cam_usb_frame, cam_usb_frame_release, NULL, cam_usb_status },
};

static const CamSource* source_of(const char* id) {
  if (!id) return NULL;
  for (int i = 0; i < CAM_MAX_CAMERAS; i++)
    if (strcmp(k_sources[i].id, id) == 0) return &k_sources[i];
  return NULL;
}

int cam_capture_cameras(CamCamera* out, int max) {
  int n = 0;
  for (int i = 0; i < CAM_MAX_CAMERAS; i++) {
    if (!k_sources[i].present()) continue;
    if (n < max) {
      out[n].id     = k_sources[i].id;
      out[n].name   = k_sources[i].name();
      out[n].rotate = k_sources[i].upright_turn();
    }
    n++;
  }
  return n;
}

int cam_capture_modes(const char* id, CamMode* out, int max) {
  const CamSource* s = source_of(id);
  if (!s || !s->present()) return 0;
  return s->modes(out, max);
}

// ── The session ──────────────────────────────────────────────────────────────

// A viewfinder picture. The descriptor is first, so the pointer Lua holds is
// the lv_image_dsc_t* LVGL takes and the address of this record.
struct CamView {
  lv_image_dsc_t dsc;
  CamView*       next;
  uint8_t*       px;
  size_t         px_bytes;
  int            sixteenths;
  int            turn_cw;
  bool           mirror;
};

static const CamSource* s_src = NULL;  // the session's camera; NULL = no session
static bool     s_running = false;    // its hardware is streaming
static bool     s_asleep  = false;    // between cam_capture_standby(true) and (false)
static int      s_mode    = 0;
static int      s_w = 0, s_h = 0;     // size of the session's frames
static bool     s_latched = false;
static CamFrame s_frame;
static CamView* s_views   = NULL;
static bool     s_ctl_set[N_CONTROLS];
static int      s_ctl_val[N_CONTROLS];

bool cam_capture_is_open(void) { return s_src != NULL; }
bool cam_capture_running(void) { return s_src && s_running; }

const char* cam_capture_camera(void) { return s_src ? s_src->id : NULL; }
bool cam_capture_camera_present(void) { return s_src && s_src->present(); }

const CamFrame* cam_capture_frame(void) { return s_latched ? &s_frame : NULL; }

bool cam_capture_size(int* w, int* h) {
  if (!s_src) return false;
  *w = s_w;
  *h = s_h;
  return true;
}

void cam_capture_status(CamHwStatus* out) {
  *out = CamHwStatus{};
  if (s_src && s_running) s_src->status(out);
}

bool cam_capture_open(const char* id, int mode) {
  if (s_src) return false;
  const CamSource* s = source_of(id);
  if (!s || !s->present()) return false;
  CamMode modes[CAM_MAX_MODES];
  int n = s->modes(modes, CAM_MAX_MODES);
  if (n > CAM_MAX_MODES) n = CAM_MAX_MODES;
  if (mode < 0 || mode >= n) return false;
  if (!s->start(mode)) return false;
  s_src     = s;
  s_running = true;
  s_asleep  = false;
  s_mode    = mode;
  s_w       = modes[mode].w;
  s_h       = modes[mode].h;
  s_latched = false;
  for (int i = 0; i < N_CONTROLS; i++) s_ctl_set[i] = false;
  return true;
}

void cam_capture_close(void) {
  if (!s_src) return;
  cam_qr_end();
  while (s_views) {
    CamView* v = s_views;
    s_views = v->next;
    lv_image_cache_drop(&v->dsc);
    cam_hw_free(v->px);
    heap_caps_free(v);
  }
  if (s_latched) s_src->frame_release();
  s_latched = false;
  if (s_running) s_src->stop();
  s_running = false;
  s_src     = NULL;
}

void cam_capture_standby(bool asleep) {
  if (!s_src || asleep == s_asleep) return;
  s_asleep = asleep;
  if (asleep) {
    if (s_latched) s_src->frame_release();
    s_latched = false;
    if (s_running) s_src->stop();
    s_running = false;
    return;
  }
  if (!s_src->start(s_mode)) {
    SLog.println("[CAM] FAIL: the camera did not come back after standby");
    return;
  }
  s_running = true;
  if (!s_src->set) return;
  for (int i = 0; i < N_CONTROLS; i++)
    if (s_ctl_set[i]) s_src->set((CamControl)i, s_ctl_val[i]);
}

bool cam_capture_has_controls(void) { return s_src && s_src->set != NULL; }

bool cam_capture_set(CamControl c, int value) {
  if (!s_src || !s_running || !s_src->set || (int)c < 0 || (int)c >= N_CONTROLS) return false;
  if (!s_src->set(c, value)) return false;
  s_ctl_set[(int)c] = true;
  s_ctl_val[(int)c] = value;
  return true;
}

bool cam_capture_get(CamControl c, int* value) {
  if (!s_src || (int)c < 0 || (int)c >= N_CONTROLS || !s_ctl_set[(int)c]) return false;
  *value = s_ctl_val[(int)c];
  return true;
}

bool cam_capture_grab(uint32_t timeout_ms) {
  if (!s_src || !s_running) return false;
  if (s_latched) s_src->frame_release();
  s_latched = s_src->frame(timeout_ms, &s_frame);
  return s_latched;
}

// ── Statistics ───────────────────────────────────────────────────────────────

static inline void px_rgb(const uint8_t* p, int* c) {
  const unsigned v = (unsigned)p[0] | ((unsigned)p[1] << 8);
  c[0] = (int)(((v >> 11) & 0x1F) * 255 / 31);
  c[1] = (int)(((v >> 5) & 0x3F) * 255 / 63);
  c[2] = (int)((v & 0x1F) * 255 / 31);
}

bool cam_capture_stats(CamStats* out, uint8_t (*bands)[3], int nbands) {
  if (!s_latched) return false;
  if (nbands < 0 || nbands > CAM_STATS_MAX_BANDS || (nbands > 0 && !bands)) return false;
  const CamFrame* f = &s_frame;
  uint32_t hist[16];
  uint32_t bsum[CAM_STATS_MAX_BANDS][3];
  uint32_t bcount[CAM_STATS_MAX_BANDS];
  memset(hist, 0, sizeof(hist));
  memset(bsum, 0, sizeof(bsum));
  memset(bcount, 0, sizeof(bcount));
  uint64_t sum[3] = { 0, 0, 0 }, luma_sum = 0;
  uint32_t count = 0;
  int lmin = 255, lmax = 0;
  for (int y = STATS_STEP / 2; y < f->h; y += STATS_STEP) {
    const uint8_t* row = f->data + (size_t)y * f->w * 2;
    for (int x = STATS_STEP / 2; x < f->w; x += STATS_STEP) {
      int c[3];
      px_rgb(row + (size_t)x * 2, c);
      const int l = (c[0] * 77 + c[1] * 150 + c[2] * 29) >> 8;
      for (int i = 0; i < 3; i++) sum[i] += (uint32_t)c[i];
      luma_sum += (uint32_t)l;
      if (l < lmin) lmin = l;
      if (l > lmax) lmax = l;
      hist[l >> 4]++;
      count++;
      if (nbands > 0) {
        const int b = x * nbands / f->w;
        for (int i = 0; i < 3; i++) bsum[b][i] += (uint32_t)c[i];
        bcount[b]++;
      }
    }
  }
  if (!count) return false;
  for (int i = 0; i < 3; i++) out->mean[i] = (uint8_t)(sum[i] / count);
  out->luma_min  = (uint8_t)lmin;
  out->luma_max  = (uint8_t)lmax;
  out->luma_mean = (uint8_t)(luma_sum / count);
  for (int i = 0; i < 16; i++) out->hist[i] = (uint16_t)((uint64_t)hist[i] * 1000 / count);
  for (int b = 0; b < nbands; b++)
    for (int i = 0; i < 3; i++) bands[b][i] = bcount[b] ? (uint8_t)(bsum[b][i] / bcount[b]) : 0;
  return true;
}

// ── Picture files ────────────────────────────────────────────────────────────

// Writes n bytes in WRITE_CHUNK pieces. For an SD file the caller has
// released the bus lock that meshpunk_open took; each piece takes it for its
// own write, so the mesh task gets the bus between pieces.
static bool write_all(MeshpunkFile& mf, const uint8_t* p, size_t n) {
  while (n) {
    const size_t take = n < WRITE_CHUNK ? n : WRITE_CHUNK;
    if (mf.is_sd) sd_spi_take();
    const size_t wr = mf.file.write(p, take);
    if (mf.is_sd) sd_spi_release();
    if (wr != take) return false;
    p += take;
    n -= take;
    delay(1);
  }
  return true;
}

static void put16(uint8_t* p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t* p, uint32_t v) { put16(p, v & 0xFFFF); put16(p + 2, v >> 16); }

// A 16-bit BMP with the frame's own pixels: 5-6-5 bit masks, rows bottom-up
// as the format has them by default.
#define BMP_HEADER 66
static bool write_bmp(MeshpunkFile& mf, const CamFrame* f) {
  uint8_t h[BMP_HEADER];
  memset(h, 0, sizeof(h));
  const uint32_t data = (uint32_t)f->w * f->h * 2;
  h[0] = 'B'; h[1] = 'M';
  put32(h + 2, BMP_HEADER + data);
  put32(h + 10, BMP_HEADER);
  put32(h + 14, 40);            // BITMAPINFOHEADER
  put32(h + 18, f->w);
  put32(h + 22, f->h);
  put16(h + 26, 1);             // planes
  put16(h + 28, 16);            // bits per pixel
  put32(h + 30, 3);             // BI_BITFIELDS
  put32(h + 34, data);
  put32(h + 38, 2835);          // 72 dpi, both directions
  put32(h + 42, 2835);
  put32(h + 54, 0xF800);        // red, green, blue masks
  put32(h + 58, 0x07E0);
  put32(h + 62, 0x001F);
  if (!write_all(mf, h, sizeof(h))) return false;

  const size_t row = (size_t)f->w * 2;
  int rows_per = (int)(WRITE_CHUNK / row);
  if (rows_per < 1) rows_per = 1;
  uint8_t* buf = (uint8_t*)heap_caps_malloc(row * (size_t)rows_per, MALLOC_CAP_SPIRAM);
  if (!buf) return false;
  bool ok = true;
  int y = f->h;
  while (ok && y > 0) {
    int n = 0;
    while (n < rows_per && y > 0) {
      y--;
      memcpy(buf + (size_t)n * row, f->data + (size_t)y * row, row);
      n++;
    }
    ok = write_all(mf, buf, (size_t)n * row);
  }
  heap_caps_free(buf);
  return ok;
}

// The JPEG standard's Huffman tables as the DHT segments of a file.
static const uint8_t k_std_dht[] = {
#include "cam_jpeg_dht.inc"
};

// Walks a JPEG image's segments from its start to its first scan. Returns
// the offset of that scan's SOS marker, 0 when the bytes are not a JPEG
// image that far; *has_dht = a Huffman table segment stands before it.
static size_t jpeg_first_scan(const uint8_t* d, size_t n, bool* has_dht) {
  *has_dht = false;
  if (n < 4 || d[0] != 0xFF || d[1] != 0xD8) return 0;
  size_t i = 2;
  while (i + 4 <= n) {
    if (d[i] != 0xFF) return 0;
    const uint8_t m = d[i + 1];
    if (m == 0xFF) { i++; continue; }               // a fill byte before a marker
    if (m == 0xDA) return i;
    if (m == 0xC4) *has_dht = true;
    const size_t len = ((size_t)d[i + 2] << 8) | d[i + 3];
    if (len < 2) return 0;
    i += 2 + len;
  }
  return 0;
}

// The picture to write: the latched frame, or with a turn a copy of it made
// by the scaler at full size. *px receives that copy's buffer (the caller
// frees it), NULL without a turn.
static bool save_source(int turn_cw, CamFrame* turned, const CamFrame** src, uint8_t** px, char* err, size_t err_n) {
  *px  = NULL;
  *src = &s_frame;
  if (turn_cw == 0) return true;
  const bool side = (turn_cw != 180);
  const int tw = side ? s_frame.h : s_frame.w, th = side ? s_frame.w : s_frame.h;
  size_t tb = 0;
  uint8_t* p = cam_hw_view_alloc(tw, th, &tb);
  if (!p) {
    snprintf(err, err_n, "no memory for the turned picture");
    return false;
  }
  if (!cam_hw_scale(&s_frame, p, tb, tw, th, 16, turn_cw, false)) {
    cam_hw_free(p);
    snprintf(err, err_n, "the turn failed (see the log)");
    return false;
  }
  turned->data     = p;
  turned->len      = (size_t)tw * th * 2;
  turned->w        = (uint16_t)tw;
  turned->h        = (uint16_t)th;
  turned->seq      = s_frame.seq;
  turned->jpeg     = NULL;
  turned->jpeg_len = 0;
  *px  = p;
  *src = turned;
  return true;
}

bool cam_capture_save(const char* path, CamFileKind kind, int quality, int turn_cw,
                      size_t* bytes, char* err, size_t err_n) {
  *bytes = 0;
  if (!s_latched) { snprintf(err, err_n, "no frame (call _cam_grab first)"); return false; }
  if (turn_cw != 0 && turn_cw != 90 && turn_cw != 180 && turn_cw != 270) {
    snprintf(err, err_n, "rotate is 0, 90, 180 or 270");
    return false;
  }

  // The camera's own JPEG image, as it was sent.
  const bool as_sent = (kind == CAM_FILE_JPEG && turn_cw == 0 && s_frame.jpeg != NULL);
  size_t sos = 0;
  bool   has_dht = false;

  CamFrame turned;
  const CamFrame* f = &s_frame;
  uint8_t* turned_px = NULL;
  uint8_t* jpg = NULL;
  size_t   jpg_len = 0;
  size_t   size = 0;
  if (as_sent) {
    sos = jpeg_first_scan(s_frame.jpeg, s_frame.jpeg_len, &has_dht);
    if (!sos) {
      snprintf(err, err_n, "the camera's image is not a JPEG picture");
      return false;
    }
    size = s_frame.jpeg_len + (has_dht ? 0 : sizeof(k_std_dht));
  } else {
    if (!save_source(turn_cw, &turned, &f, &turned_px, err, err_n)) return false;
    size = BMP_HEADER + (size_t)f->w * f->h * 2;
    if (kind == CAM_FILE_JPEG) {
      if (quality < 1) quality = 1;
      if (quality > 100) quality = 100;
      if (!cam_hw_encode_jpeg(f, quality, &jpg, &jpg_len)) {
        if (turned_px) cam_hw_free(turned_px);
        snprintf(err, err_n, "JPEG encoder failed (see the log)");
        return false;
      }
      size = jpg_len;
    }
  }

  bool ok = false;
  MpDrive drive;
  meshpunk_parse_drive(path, &drive, false);
  uint64_t free_bytes = 0;
  if (meshpunk_df(drive, NULL, &free_bytes) && (uint64_t)size + 16384 > free_bytes) {
    snprintf(err, err_n, "not enough free space");
  } else if (!meshpunk_mkdirs(path, false)) {
    snprintf(err, err_n, "cannot create the folder");
  } else {
    MeshpunkFile mf = meshpunk_open(path, "w", false);
    if (!mf.valid) {
      snprintf(err, err_n, "cannot open the file for writing");
    } else {
      if (mf.is_sd) sd_spi_release();
      {
        UsbFlashGuardIf guard(mf.is_flash);
        errno = 0;
        if (as_sent && has_dht) {
          ok = write_all(mf, s_frame.jpeg, s_frame.jpeg_len);
        } else if (as_sent) {
          ok = write_all(mf, s_frame.jpeg, sos)
            && write_all(mf, k_std_dht, sizeof(k_std_dht))
            && write_all(mf, s_frame.jpeg + sos, s_frame.jpeg_len - sos);
        } else if (kind == CAM_FILE_JPEG) {
          ok = write_all(mf, jpg, jpg_len);
        } else {
          ok = write_bmp(mf, f);
        }
        const int wr_errno = errno;
        if (!ok) {
          if (wr_errno == ENOSPC) snprintf(err, err_n, "disk full");
          else                    snprintf(err, err_n, "write failed (errno %d)", wr_errno);
        }
      }
      if (mf.is_sd) sd_spi_take();
      meshpunk_close(mf);
    }
  }
  if (jpg) cam_hw_free(jpg);
  if (turned_px) cam_hw_free(turned_px);
  if (ok) *bytes = size;
  return ok;
}

// ── Viewfinder pictures ──────────────────────────────────────────────────────

const void* cam_capture_view_new(int max_w, int max_h, int turn_cw, bool mirror, int* w, int* h) {
  if (turn_cw != 0 && turn_cw != 90 && turn_cw != 180 && turn_cw != 270) return NULL;
  int fw = 0, fh = 0;
  if (!cam_capture_size(&fw, &fh)) return NULL;
  const bool side = (turn_cw == 90 || turn_cw == 270);
  int n = 16, vw = 0, vh = 0;
  for (; n >= 1; n--) {
    const int sw = fw * n / 16, sh = fh * n / 16;
    vw = side ? sh : sw;
    vh = side ? sw : sh;
    if (vw <= max_w && vh <= max_h) break;
  }
  if (n < 1 || vw < 1 || vh < 1) return NULL;

  CamView* v = (CamView*)heap_caps_calloc(1, sizeof(CamView), MALLOC_CAP_SPIRAM);
  if (!v) return NULL;
  v->px = cam_hw_view_alloc(vw, vh, &v->px_bytes);
  if (!v->px) { heap_caps_free(v); return NULL; }
  v->dsc.header.magic  = LV_IMAGE_HEADER_MAGIC;
  v->dsc.header.cf     = LV_COLOR_FORMAT_RGB565;
  v->dsc.header.w      = (uint32_t)vw;
  v->dsc.header.h      = (uint32_t)vh;
  v->dsc.header.stride = (uint32_t)vw * 2;
  v->dsc.data          = v->px;
  v->dsc.data_size     = (uint32_t)vw * vh * 2;
  v->sixteenths = n;
  v->turn_cw    = turn_cw;
  v->mirror     = mirror;
  v->next = s_views;
  s_views = v;
  *w = vw;
  *h = vh;
  return &v->dsc;
}

bool cam_capture_view_update(const void* dsc) {
  if (!s_latched) return false;
  for (CamView* v = s_views; v; v = v->next) {
    if ((const void*)&v->dsc != dsc) continue;
    return cam_hw_scale(&s_frame, v->px, v->px_bytes, (int)v->dsc.header.w, (int)v->dsc.header.h,
                        v->sixteenths, v->turn_cw, v->mirror);
  }
  return false;
}
