// cam_usb_p4.cpp — cam_dev.h hardware layer for a USB camera on the T-Display
// P4's host port.
//
// The camera's MJPEG stream comes from the USB host's "uvc" driver through
// usb_cam.h. Each frame taken is copied out of the driver into this file's
// own buffer and decoded to RGB565 by the P4's JPEG decoder
// (esp_driver_jpeg). The copy is handed out with the picture, so a picture
// file can be the image the camera sent.
//
// The decoder (ESP-IDF 5.5.6, jpeg_decode.c and jpeg_parse_marker.c): baseline
// JPEG with 4:4:4, 4:2:2, 4:2:0 or grey sampling; an image without Huffman
// tables, as MJPEG frames are, is decoded with the standard ones; restart
// intervals are taken. It writes whole blocks: rows as wide as the next
// multiple of 16 pixels, and rows down to the next multiple of 8 or 16.

#if defined(BOARD_TDISPLAY_P4)

#include <Arduino.h>
#include "driver/jpeg_decode.h"
#include "esp_heap_caps.h"

#include "cam_dev.h"
#include "../usb_cam.h"
#include "../meshpunk_sync.h"   // SLog

#define USB_MODES_MAX  64       // modes read from the camera
#define DECODE_MS      500      // the decoder's time limit for one image

static bool                  s_open   = false;
static const char*           s_fault  = NULL;   // the stop step that failed; no session after that until a restart
static UsbCamMode            s_mode;
static jpeg_decoder_handle_t s_dec    = NULL;
static uint8_t*              s_jpg    = NULL;   // the frame as the camera sent it
static size_t                s_jpg_cap = 0;
static uint8_t*              s_rgb    = NULL;   // the decoded picture
static size_t                s_rgb_cap = 0;
static uint32_t              s_frames = 0;
static uint32_t              s_bad    = 0;      // frames that did not decode

bool cam_usb_supported(void) { return true; }
bool cam_usb_present(void)   { return usbcam_present(); }

// The camera's modes this layer offers, in the camera's order.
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
  if (s_fault) {
    SLog.printf("[CAM] FAIL: USB camera start refused: %s failed at the last stop; it is out of service until a restart\n",
                s_fault);
    return false;
  }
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
  if (!usbcam_open(&s_mode)) {
    SLog.println("[CAM] FAIL: the USB camera's stream did not start (the [USB] lines say why)");
    return false;
  }
  s_open   = true;
  s_frames = 0;
  s_bad    = 0;

  jpeg_decode_engine_cfg_t ec = {};
  ec.timeout_ms = DECODE_MS;
  const esp_err_t e = jpeg_new_decoder_engine(&ec, &s_dec);
  if (e != ESP_OK) {
    s_dec = NULL;
    SLog.printf("[CAM] FAIL: JPEG decoder start (%s)\n", esp_err_to_name(e));
    cam_usb_stop();
    return false;
  }
  s_jpg_cap = usbcam_frame_max();
  s_jpg     = (uint8_t*)heap_caps_malloc(s_jpg_cap, MALLOC_CAP_SPIRAM);
  jpeg_decode_memory_alloc_cfg_t mc = {};
  mc.buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER;
  const size_t rows = ((size_t)s_mode.h + 15) / 16 * 16;
  s_rgb = (uint8_t*)jpeg_alloc_decoder_mem((size_t)s_mode.w * rows * 2, &mc, &s_rgb_cap);
  if (!s_jpg || !s_rgb) {
    SLog.printf("[CAM] FAIL: no memory for a USB camera frame of %ux%u (%u + %u bytes)\n", s_mode.w, s_mode.h,
                (unsigned)s_jpg_cap, (unsigned)((size_t)s_mode.w * rows * 2));
    cam_usb_stop();
    return false;
  }
  SLog.printf("[CAM] USB camera stream on: %ux%u MJPEG at %u frames a second, %lu ms\n",
              s_mode.w, s_mode.h, s_mode.fps, (unsigned long)(millis() - t0));
  return true;
}

void cam_usb_stop(void) {
  if (s_fault) return;
  if (!cam_hw_pictures_end()) { s_fault = "encoder or scaler shutdown"; return; }
  if (s_open) {
    usbcam_close();
    s_open = false;
  }
  if (s_dec) {
    const esp_err_t e = jpeg_del_decoder_engine(s_dec);
    if (e != ESP_OK) {
      SLog.printf("[CAM] FAIL: JPEG decoder shutdown (%s)\n", esp_err_to_name(e));
      s_fault = "JPEG decoder shutdown";
      return;
    }
    s_dec = NULL;
  }
  if (s_jpg) { heap_caps_free(s_jpg); s_jpg = NULL; }
  if (s_rgb) { heap_caps_free(s_rgb); s_rgb = NULL; }
  s_jpg_cap = 0;
  s_rgb_cap = 0;
}

// A frame that does not decode (a transfer error cut it), or whose JPEG
// header names another size than the stream's, is counted and not handed
// out; the first one is logged with the size its header names.
bool cam_usb_frame(uint32_t timeout_ms, CamFrame* out) {
  if (!s_open || !s_dec || !s_jpg || !s_rgb) return false;
  UsbCamFrame uf;
  if (!usbcam_read(timeout_ms, s_jpg, s_jpg_cap, &uf)) return false;
  jpeg_decode_picture_info_t pi = {};
  esp_err_t e = jpeg_decoder_get_info(s_jpg, (uint32_t)uf.len, &pi);
  if (e == ESP_OK && (pi.width != s_mode.w || pi.height != s_mode.h)) e = ESP_ERR_INVALID_SIZE;
  if (e == ESP_OK) {
    jpeg_decode_cfg_t dc = {};
    dc.output_format = JPEG_DECODE_OUT_FORMAT_RGB565;
    dc.rgb_order     = JPEG_DEC_RGB_ELEMENT_ORDER_BGR;
    dc.conv_std      = JPEG_YUV_RGB_CONV_STD_BT601;
    uint32_t n = 0;
    e = jpeg_decoder_process(s_dec, &dc, s_jpg, (uint32_t)uf.len, s_rgb, (uint32_t)s_rgb_cap, &n);
  }
  if (e != ESP_OK) {
    if (s_bad++ == 0)
      SLog.printf("[CAM] FAIL: a USB camera frame did not decode (%ux%u in its header, %u bytes, %s); more of them are only counted\n",
                  (unsigned)pi.width, (unsigned)pi.height, (unsigned)uf.len, esp_err_to_name(e));
    return false;
  }
  s_frames++;
  out->data     = s_rgb;
  out->len      = (size_t)s_mode.w * s_mode.h * 2;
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

#endif // BOARD_TDISPLAY_P4
