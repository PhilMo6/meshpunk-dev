// cam_pictures_p4.cpp — cam_dev.h "pictures from a frame" for the T-Display
// P4: the P4's JPEG encoder (esp_driver_jpeg) makes the picture files, its
// pixel-processing accelerator (esp_driver_ppa) the reduced and turned
// pictures. Both read an RGB565 frame where it is, whichever camera it came
// from.

#if defined(BOARD_TDISPLAY_P4)

#include <Arduino.h>
#include "driver/jpeg_encode.h"
#include "driver/ppa.h"
#include "esp_heap_caps.h"
#include "esp_private/esp_cache_private.h"   // esp_cache_get_alignment

#include "cam_dev.h"
#include "../meshpunk_sync.h"   // SLog

static jpeg_encoder_handle_t s_jpeg = NULL;   // the hardware JPEG encoder
static ppa_client_handle_t   s_ppa  = NULL;   // the pixel-processing accelerator's scaler

void cam_hw_free(void* p) { heap_caps_free(p); }

bool cam_hw_pictures_end(void) {
  if (s_ppa) {
    const esp_err_t e = ppa_unregister_client(s_ppa);
    if (e != ESP_OK) {
      SLog.printf("[CAM] FAIL: scaler shutdown (%s)\n", esp_err_to_name(e));
      return false;
    }
    s_ppa = NULL;
  }
  if (s_jpeg) {
    const esp_err_t e = jpeg_del_encoder_engine(s_jpeg);
    if (e != ESP_OK) {
      SLog.printf("[CAM] FAIL: JPEG encoder shutdown (%s)\n", esp_err_to_name(e));
      return false;
    }
    s_jpeg = NULL;
  }
  return true;
}

// The encoder writes the file's bytes into a PSRAM buffer of one byte per
// pixel.
bool cam_hw_encode_jpeg(const CamFrame* f, int quality, uint8_t** out, size_t* len) {
  *out = NULL;
  *len = 0;
  if (!s_jpeg) {
    jpeg_encode_engine_cfg_t ec = {};
    ec.timeout_ms = 2000;
    const esp_err_t e = jpeg_new_encoder_engine(&ec, &s_jpeg);
    if (e != ESP_OK) {
      s_jpeg = NULL;
      SLog.printf("[CAM] FAIL: JPEG encoder start (%s)\n", esp_err_to_name(e));
      return false;
    }
  }
  jpeg_encode_memory_alloc_cfg_t mc = {};
  mc.buffer_direction = JPEG_ENC_ALLOC_OUTPUT_BUFFER;
  size_t cap = 0;
  uint8_t* buf = (uint8_t*)jpeg_alloc_encoder_mem((size_t)f->w * f->h, &mc, &cap);
  if (!buf) {
    SLog.printf("[CAM] FAIL: no memory for a %u-byte JPEG buffer\n", (unsigned)((size_t)f->w * f->h));
    return false;
  }
  jpeg_encode_cfg_t cfg = {};
  cfg.width         = f->w;
  cfg.height        = f->h;
  cfg.src_type      = JPEG_ENCODE_IN_FORMAT_RGB565;
  cfg.sub_sample    = JPEG_DOWN_SAMPLING_YUV420;
  cfg.image_quality = (uint32_t)quality;
  uint32_t n = 0;
  const esp_err_t e = jpeg_encoder_process(s_jpeg, &cfg, f->data, (uint32_t)f->len, buf, (uint32_t)cap, &n);
  if (e != ESP_OK || n == 0) {
    SLog.printf("[CAM] FAIL: JPEG encode of %ux%u at quality %d (%s)\n", f->w, f->h, quality, esp_err_to_name(e));
    heap_caps_free(buf);
    return false;
  }
  *out = buf;
  *len = n;
  return true;
}

// The scaler takes an output buffer that starts on a cache line and is a
// whole number of lines long.
uint8_t* cam_hw_view_alloc(int w, int h, size_t* bytes) {
  size_t align = 0;
  if (esp_cache_get_alignment(MALLOC_CAP_SPIRAM, &align) != ESP_OK || align == 0) return NULL;
  const size_t want = (size_t)w * h * 2;
  const size_t size = (want + align - 1) / align * align;
  uint8_t* p = (uint8_t*)heap_caps_aligned_calloc(align, 1, size, MALLOC_CAP_SPIRAM);
  if (p) *bytes = size;
  return p;
}

bool cam_hw_scale(const CamFrame* f, uint8_t* dst, size_t dst_bytes, int dst_w, int dst_h,
                  int sixteenths, int turn_cw, bool mirror) {
  if (!s_ppa) {
    ppa_client_config_t pc = {};
    pc.oper_type             = PPA_OPERATION_SRM;
    pc.max_pending_trans_num = 1;
    const esp_err_t e = ppa_register_client(&pc, &s_ppa);
    if (e != ESP_OK) {
      s_ppa = NULL;
      SLog.printf("[CAM] FAIL: scaler start (%s)\n", esp_err_to_name(e));
      return false;
    }
  }
  ppa_srm_oper_config_t op = {};
  op.in.buffer       = f->data;
  op.in.pic_w        = f->w;
  op.in.pic_h        = f->h;
  op.in.block_w      = f->w;
  op.in.block_h      = f->h;
  op.in.srm_cm       = PPA_SRM_COLOR_MODE_RGB565;
  op.out.buffer      = dst;
  op.out.buffer_size = (uint32_t)dst_bytes;
  op.out.pic_w       = (uint32_t)dst_w;
  op.out.pic_h       = (uint32_t)dst_h;
  op.out.srm_cm      = PPA_SRM_COLOR_MODE_RGB565;
  // The accelerator turns counter-clockwise.
  op.rotation_angle  = turn_cw == 90  ? PPA_SRM_ROTATION_ANGLE_270
                     : turn_cw == 180 ? PPA_SRM_ROTATION_ANGLE_180
                     : turn_cw == 270 ? PPA_SRM_ROTATION_ANGLE_90
                                      : PPA_SRM_ROTATION_ANGLE_0;
  op.scale_x         = (float)sixteenths / 16.0f;
  op.scale_y         = (float)sixteenths / 16.0f;
  op.mirror_x        = mirror;
  op.mode            = PPA_TRANS_MODE_BLOCKING;
  const esp_err_t e = ppa_do_scale_rotate_mirror(s_ppa, &op);
  if (e != ESP_OK) {
    SLog.printf("[CAM] FAIL: scale %ux%u to %dx%d (%s)\n", f->w, f->h, dst_w, dst_h, esp_err_to_name(e));
    return false;
  }
  return true;
}

#endif // BOARD_TDISPLAY_P4
