// cam_usb_s3.cpp — cam_dev.h hardware layer for a USB camera on the S3
// boards (T-Deck, Heltec V4, Wio L2) built on ESP-IDF 5, and the pictures
// made from its frames. The boards' sensor calls stay cam_none.cpp's: they
// have no camera connector.
//
// The camera's MJPEG stream comes through the USB host core's camera socket
// (usb_cam.h), which a camera driver module serves. Each frame taken is
// copied out of the socket into this file's own buffer, given the standard
// Huffman tables in front of its first scan when it has none (MJPEG frames
// leave them out; cam_capture.h), and decoded to RGB565, low byte first. The
// copy the camera sent is handed out with the picture, so a picture file can
// be the camera's own image.
//
// The decoder is not in the firmware: it is the codec module
// "mjpeg.camcodec.elf" in the camera driver's folder (camcodec_abi.h),
// loaded into PSRAM when the session starts and unloaded when it stops. A
// camera whose driver folder has no such file does not start.
//
// Pictures: viewfinder pictures are reduced, turned and mirrored here in
// software, nearest pixel, in the order the P4's scaler uses (scale, turn,
// mirror; esp_driver_ppa ppa.h "scale-rotate-mirror"). These boards have no
// JPEG encoder: a picture file is the camera's own image, or a BMP.

#include <sdkconfig.h>
#include <esp_idf_version.h>

#if CONFIG_IDF_TARGET_ESP32S3 && ESP_IDF_VERSION_MAJOR >= 5

#include <Arduino.h>
#include <stdarg.h>
#include <esp_heap_caps.h>

#include "cam_dev.h"
#include "cam_capture.h"        // cam_jpeg_std_dht, cam_jpeg_first_scan
#include "camcodec_abi.h"
#include "elf_loader.h"
#include "../usb_cam.h"
#include "../meshpunk_fs.h"     // meshpunk_read_all
#include "../meshpunk_sync.h"   // SLog

#define USB_MODES_MAX  64       // modes read from the camera
#define BUF_ALIGN      16       // the codec's buffer alignment (camcodec_abi.h)
#define CODEC_FILE     "mjpeg.camcodec.elf"

static bool              s_open    = false;
static UsbCamMode        s_mode;
static uint8_t*          s_jpg     = NULL;   // the frame as the camera sent it
static size_t            s_jpg_cap = 0;
static uint8_t*          s_full    = NULL;   // the frame with the standard Huffman tables put in
static size_t            s_full_cap = 0;
static uint8_t*          s_rgb     = NULL;   // the decoded picture
static size_t            s_rgb_cap = 0;
static uint32_t          s_frames  = 0;
static uint32_t          s_bad     = 0;      // frames that did not decode

// ── The codec module ─────────────────────────────────────────────────────────

// Symbols a codec module may import. APPEND-ONLY once a codec ships: a
// fielded module resolves against this table.
static const elf_symbol_t camcodec_exports[] = {
  { "memcpy",    (void*)memcpy },
  { "memset",    (void*)memset },
  { "memmove",   (void*)memmove },
  { "memcmp",    (void*)memcmp },
  { "strlen",    (void*)strlen },
  { "snprintf",  (void*)snprintf },
  { "vsnprintf", (void*)vsnprintf },
  ELF_SYMBOL_END
};

static elf_module_t*       s_codec_mod  = NULL;
static const CamCodecDesc* s_codec      = NULL;   // set once the module's open() has succeeded
static void*               s_codec_work = NULL;

static void* codec_seg_alloc(size_t size, void*) { return heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }
static void  codec_seg_free(void* p, void*)      { heap_caps_free(p); }

static void codec_log(const char* fmt, ...) {
  char line[160];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof(line), fmt, ap);
  va_end(ap);
  SLog.printf("[CAM] codec: %s\n", line);
}

static void codec_stop(void) {
  if (s_codec) s_codec->close();
  s_codec = NULL;
  if (s_codec_work) { heap_caps_free(s_codec_work); s_codec_work = NULL; }
  if (s_codec_mod)  { elf_unload(s_codec_mod);      s_codec_mod  = NULL; }
}

// Loads the codec from the camera driver's folder and starts its decoder.
static bool codec_start(void) {
  char dir[96];
  char path[128];
  if (!usbcam_driver_dir(dir, sizeof(dir))) {
    SLog.println("[CAM] FAIL: no camera driver folder to take the decoder from");
    return false;
  }
  snprintf(path, sizeof(path), "%s/%s", dir, CODEC_FILE);
  uint32_t size = 0;
  void* file = meshpunk_read_all(path, &size);
  if (!file) {
    SLog.printf("[CAM] FAIL: cannot read the decoder %s\n", path);
    return false;
  }
  s_codec_mod = elf_load_ex(file, size, camcodec_exports, codec_seg_alloc, codec_seg_free, NULL);
  heap_caps_free(file);
  if (!s_codec_mod) {
    SLog.printf("[CAM] FAIL: the decoder %s did not load (the lines above say why)\n", path);
    return false;
  }
  const CamCodecDesc* d = (const CamCodecDesc*)elf_lookup(s_codec_mod, "camcodec_ops");
  if (!d || d->abi != CAMCODEC_ABI_VERSION || !d->name || !d->work_bytes || !d->open || !d->decode || !d->close) {
    SLog.printf("[CAM] FAIL: %s has no valid camcodec_ops (ABI %d)\n", path, CAMCODEC_ABI_VERSION);
    codec_stop();
    return false;
  }
  elf_run_ctors(s_codec_mod);
  s_codec_work = heap_caps_aligned_calloc(BUF_ALIGN, 1, d->work_bytes, MALLOC_CAP_SPIRAM);
  if (!s_codec_work) {
    SLog.printf("[CAM] FAIL: no memory for the decoder's %u bytes\n", (unsigned)d->work_bytes);
    codec_stop();
    return false;
  }
  const char* why = d->open(s_codec_work, codec_log);
  if (why) {
    SLog.printf("[CAM] FAIL: decoder %s did not start (%s)\n", d->name, why);
    codec_stop();
    return false;
  }
  s_codec = d;
  uint32_t ts = 0, te = 0;
  elf_text_range(s_codec_mod, &ts, &te);
  SLog.printf("[CAM] decoder %s loaded (%s, %u bytes), text %08X-%08X\n", d->name, path, (unsigned)size,
              (unsigned)ts, (unsigned)te);
  return true;
}

// ── The camera ───────────────────────────────────────────────────────────────

bool cam_usb_supported(void) { return true; }
bool cam_usb_present(void)   { return usbcam_present(); }

// The camera's modes this layer offers, in the camera's order: its MJPEG
// modes whose width is a multiple of 16, the P4's list.
static int usable_modes(UsbCamMode* out, int max) {
  UsbCamMode all[USB_MODES_MAX];
  const int n = usbcam_modes(all, USB_MODES_MAX);
  int k = 0;
  for (int i = 0; i < n && k < max; i++) {
    if (all[i].format != USBCAM_FMT_MJPEG || (all[i].w % 16) != 0) continue;
    out[k++] = all[i];
  }
  return k;
}

int cam_usb_modes(CamMode* out, int max) {
  UsbCamMode m[USB_MODES_MAX];
  const int n = usable_modes(m, USB_MODES_MAX);
  for (int i = 0; i < n && i < max; i++) {
    out[i].w   = m[i].w;
    out[i].h   = m[i].h;
    out[i].fps = (uint8_t)(m[i].fps > 255 ? 255 : m[i].fps);
  }
  return n;
}

bool cam_usb_start(int mode) {
  if (s_open) {
    SLog.println("[CAM] FAIL: USB camera start while its session is open");
    return false;
  }
  UsbCamMode m[USB_MODES_MAX];
  const int n = usable_modes(m, USB_MODES_MAX);
  if (n == 0) {
    SLog.println("[CAM] FAIL: USB camera start: no camera attached, or it has no MJPEG mode");
    return false;
  }
  if (mode < 0 || mode >= n) {
    SLog.printf("[CAM] FAIL: USB camera start with mode %d (it has %d)\n", mode, n);
    return false;
  }
  const uint32_t t0 = millis();
  s_mode = m[mode];
  if (!codec_start()) return false;
  if (!usbcam_open(&s_mode)) {
    SLog.println("[CAM] FAIL: the USB camera's stream did not start (the [USB] lines say why)");
    codec_stop();
    return false;
  }
  s_open   = true;
  s_frames = 0;
  s_bad    = 0;

  s_jpg_cap  = usbcam_frame_max();
  s_jpg      = (uint8_t*)heap_caps_malloc(s_jpg_cap, MALLOC_CAP_SPIRAM);
  s_full_cap = s_jpg_cap + cam_jpeg_std_dht_len;
  s_full     = (uint8_t*)heap_caps_malloc(s_full_cap, MALLOC_CAP_SPIRAM);
  s_rgb_cap  = (size_t)s_mode.w * s_mode.h * 2;
  s_rgb      = (uint8_t*)heap_caps_aligned_calloc(BUF_ALIGN, 1, s_rgb_cap, MALLOC_CAP_SPIRAM);
  if (!s_jpg || !s_full || !s_rgb) {
    SLog.printf("[CAM] FAIL: no memory for a USB camera frame of %ux%u (%u + %u + %u bytes)\n", s_mode.w, s_mode.h,
                (unsigned)s_jpg_cap, (unsigned)s_full_cap, (unsigned)s_rgb_cap);
    cam_usb_stop();
    return false;
  }
  SLog.printf("[CAM] USB camera stream on: %ux%u MJPEG at %u frames a second, %lu ms\n",
              s_mode.w, s_mode.h, s_mode.fps, (unsigned long)(millis() - t0));
  return true;
}

void cam_usb_stop(void) {
  cam_hw_pictures_end();
  if (s_open) {
    usbcam_close();
    s_open = false;
  }
  codec_stop();
  if (s_jpg)  { heap_caps_free(s_jpg);  s_jpg  = NULL; }
  if (s_full) { heap_caps_free(s_full); s_full = NULL; }
  if (s_rgb)  { heap_caps_free(s_rgb);  s_rgb  = NULL; }
  s_jpg_cap  = 0;
  s_full_cap = 0;
  s_rgb_cap  = 0;
}

// A frame that does not decode (a transfer error cut it, or the camera sent
// another size) is counted and not handed out; the first one is logged.
bool cam_usb_frame(uint32_t timeout_ms, CamFrame* out) {
  if (!s_open || !s_codec || !s_jpg || !s_full || !s_rgb) return false;
  UsbCamFrame uf;
  if (!usbcam_read(timeout_ms, s_jpg, s_jpg_cap, &uf)) return false;

  const char* why = NULL;
  bool has_dht = false;
  const size_t sos = cam_jpeg_first_scan(s_jpg, uf.len, &has_dht);
  if (!sos) {
    why = "not a JPEG image";
  } else if (has_dht) {
    why = s_codec->decode(s_jpg, (uint32_t)uf.len, s_mode.w, s_mode.h, s_rgb);
  } else {
    memcpy(s_full, s_jpg, sos);
    memcpy(s_full + sos, cam_jpeg_std_dht, cam_jpeg_std_dht_len);
    memcpy(s_full + sos + cam_jpeg_std_dht_len, s_jpg + sos, uf.len - sos);
    why = s_codec->decode(s_full, (uint32_t)(uf.len + cam_jpeg_std_dht_len), s_mode.w, s_mode.h, s_rgb);
  }
  if (why) {
    if (s_bad++ == 0)
      SLog.printf("[CAM] FAIL: a USB camera frame did not decode (%ux%u, %u bytes, %s); more of them are only counted\n",
                  uf.w, uf.h, (unsigned)uf.len, why);
    return false;
  }
  s_frames++;
  out->data     = s_rgb;
  out->len      = s_rgb_cap;
  out->w        = s_mode.w;
  out->h        = s_mode.h;
  out->seq      = s_frames;
  out->jpeg     = s_jpg;
  out->jpeg_len = uf.len;
  return true;
}

// The frame handed out is this file's own copy: nothing to give back.
void cam_usb_frame_release(void) {}

void cam_usb_status(CamHwStatus* out) {
  *out = CamHwStatus{};
  if (!s_open) return;
  out->w         = s_mode.w;
  out->h         = s_mode.h;
  out->frames    = s_frames;
  out->rx_errors = usbcam_dropped() + s_bad;
}

// ── Pictures from a frame ────────────────────────────────────────────────────

void cam_hw_free(void* p) { heap_caps_free(p); }

bool cam_hw_pictures_end(void) { return true; }

// These boards have no JPEG encoder. cam_capture.cpp writes a USB camera's
// own JPEG image for a JPEG file of an unturned frame and asks for an encoder
// only for a turned one.
bool cam_hw_encode_jpeg(const CamFrame* f, int quality, uint8_t** out, size_t* len) {
  (void)quality;
  *out = NULL;
  *len = 0;
  SLog.printf("[CAM] FAIL: no JPEG encoder on this board for a %ux%u picture (a turned picture saves as BMP)\n",
              f->w, f->h);
  return false;
}

uint8_t* cam_hw_view_alloc(int w, int h, size_t* bytes) {
  const size_t size = (size_t)w * h * 2;
  uint8_t* p = (uint8_t*)heap_caps_aligned_calloc(BUF_ALIGN, 1, size, MALLOC_CAP_SPIRAM);
  if (p) *bytes = size;
  return p;
}

// The reduced picture is sw x sh (the frame x sixteenths / 16, rounded
// down); dst is that picture turned turn_cw clockwise and then, with mirror,
// flipped left to right. Each dst pixel is the frame pixel it falls on.
bool cam_hw_scale(const CamFrame* f, uint8_t* dst, size_t dst_bytes, int dst_w, int dst_h,
                  int sixteenths, int turn_cw, bool mirror) {
  if (sixteenths < 1 || sixteenths > 16 ||
      (turn_cw != 0 && turn_cw != 90 && turn_cw != 180 && turn_cw != 270)) {
    SLog.printf("[CAM] FAIL: scale by %d/16 with a turn of %d\n", sixteenths, turn_cw);
    return false;
  }
  const int sw = f->w * sixteenths / 16;
  const int sh = f->h * sixteenths / 16;
  const bool side = (turn_cw == 90 || turn_cw == 270);
  if (sw < 1 || sh < 1 || dst_w != (side ? sh : sw) || dst_h != (side ? sw : sh) ||
      dst_bytes < (size_t)dst_w * dst_h * 2) {
    SLog.printf("[CAM] FAIL: scale %ux%u by %d/16 into %dx%d (%u bytes)\n", f->w, f->h, sixteenths,
                dst_w, dst_h, (unsigned)dst_bytes);
    return false;
  }
  const uint16_t* src = (const uint16_t*)f->data;
  uint16_t*       px  = (uint16_t*)dst;
  for (int y = 0; y < dst_h; y++) {
    for (int x = 0; x < dst_w; x++) {
      const int mx = mirror ? dst_w - 1 - x : x;   // the mirror came last: undone first
      int ux, uy;                                  // the pixel of the reduced picture before the turn
      switch (turn_cw) {
        case 90:  ux = y;           uy = sh - 1 - mx; break;
        case 180: ux = sw - 1 - mx; uy = sh - 1 - y;  break;
        case 270: ux = sw - 1 - y;  uy = mx;          break;
        default:  ux = mx;          uy = y;           break;
      }
      px[(size_t)y * dst_w + x] = src[(size_t)(uy * 16 / sixteenths) * f->w + (size_t)(ux * 16 / sixteenths)];
    }
  }
  return true;
}

#endif // CONFIG_IDF_TARGET_ESP32S3 && ESP_IDF_VERSION_MAJOR >= 5
