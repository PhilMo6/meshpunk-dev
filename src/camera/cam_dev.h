// cam_dev.h — camera: the per-board hardware layer.
//
// Hardware layers: cam_tdisplay_p4.cpp (the board's own camera: an OV2710 on
// the P4's MIPI-CSI port, powered by an SGM38121 regulator), cam_usb_p4.cpp
// (a USB camera on the P4's host port), cam_pictures_p4.cpp (the P4's JPEG
// encoder and scaler, for frames of either camera), cam_none.cpp (T-Deck,
// Heltec, Wio L2: no sensor; on their Arduino 2 builds no USB camera either),
// cam_usb_s3.cpp (those boards' ESP-IDF 5 builds: a USB camera, decoded and
// scaled in software, and the pictures).

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

typedef enum {
  CAM_DEV_NONE = 0,     // no camera connector, or the boot probe found no sensor it knows
  CAM_DEV_OV2710,       // T-Display P4
} CamDevKind;

// What cam_hw_probe found; CAM_DEV_NONE before it ran.
CamDevKind cam_hw_kind(void);

// Once in setup(), after audio_dev_init(): on the T-Display P4 the camera's
// regulator and the sensor's control lines are on the codec's I2C bus, which
// audio_dev_init opens. Powers the sensor, reads its chip ID, powers it off
// again, and logs each step ([CAM] lines). False when a step failed or no
// sensor answered; true on boards without a camera connector.
bool cam_hw_probe(void);

// ── Capture ──────────────────────────────────────────────────────────────────
// One session at a time: cam_hw_start powers the sensor and starts the
// stream, cam_hw_stop ends it and powers the sensor off. A failed call logs
// one "[CAM] FAIL: ..." line naming the step and returns false. The session
// calls are for one task at a time.

typedef struct {
  uint16_t w, h;
  uint8_t  fps;
} CamMode;

// A frame: w x h pixels, rows top to bottom, one RGB565 pixel in two bytes,
// low byte first. A camera that delivers JPEG images (a USB camera) also
// hands out the image it sent, of which data is the decoded picture.
typedef struct {
  const uint8_t* data;
  size_t         len;       // w * h * 2
  uint16_t       w, h;
  uint32_t       seq;       // 1 for the first frame taken after the start, then +1 a frame taken
  const uint8_t* jpeg;      // the camera's own JPEG image of this frame, NULL from a camera
  size_t         jpeg_len;  //   that delivers pixels
} CamFrame;

typedef enum {
  CAM_CTL_TEST_PATTERN = 0, // 0 | 1: the sensor's colour bars in place of the scene
  CAM_CTL_HFLIP,            // 0 | 1
  CAM_CTL_VFLIP,            // 0 | 1
  CAM_CTL_AE_LEVEL,         // the sensor's exposure target, 2..235
} CamControl;

// The running session (all zero outside one).
typedef struct {
  uint16_t w, h;            // size of its frames
  uint32_t frames;          // frames taken with cam_hw_frame
  uint32_t rx_errors;       // error interrupts of the MIPI-CSI receiver; the five below count them by kind
  uint32_t rx_phy, rx_packet, rx_frame, rx_crc, rx_data_id;
  bool     rx_irq_masked;   // the receiver's error interrupt was switched off at CAM_RX_ERROR_LIMIT errors
} CamHwStatus;

#define CAM_RX_ERROR_LIMIT 1000

// The modes of the sensor the probe found, the default one first. Returns the
// count (0 without a camera); writes up to max entries.
int  cam_hw_modes(CamMode* out, int max);

// How the sensor is mounted: the turn, in degrees clockwise (0, 90, 180 or
// 270), that shows a frame upright on the board's screen in the screen's own
// orientation. 0 without a camera.
int  cam_hw_upright_turn(void);

// mode = an index into cam_hw_modes.
bool cam_hw_start(int mode);
void cam_hw_stop(void);
bool cam_hw_running(void);

// Waits up to timeout_ms for a frame and hands it out; the caller holds it
// until cam_hw_frame_release, and holds one frame at a time. A frame that
// finished more than 100 ms before the call is skipped for the next one.
// False on a timeout (no frame from the sensor) or outside a session.
bool cam_hw_frame(uint32_t timeout_ms, CamFrame* out);
void cam_hw_frame_release(void);

bool cam_hw_set(CamControl c, int value);
void cam_hw_status(CamHwStatus* out);

// ── A USB camera (UVC) ───────────────────────────────────────────────────────
// The camera the USB host's "uvc" driver has started (usb_cam.h), while USB
// host mode runs. Its MJPEG modes are offered; each frame taken is decoded
// to RGB565 and comes with the JPEG image the camera sent. The calls mirror
// the ones above, with the same rules. CamHwStatus.rx_errors counts the
// frames the stream lost and the ones that did not decode.

// This build takes USB cameras.
bool cam_usb_supported(void);
// One is attached and its driver is started.
bool cam_usb_present(void);
// The attached camera's MJPEG modes in the order of its descriptors (its
// default mode first), without the ones whose width is no multiple of 16
// (the P4's decoder writes rows of 16-pixel blocks; the S3 boards offer the
// same list). 0 without a camera.
int  cam_usb_modes(CamMode* out, int max);
bool cam_usb_start(int mode);
void cam_usb_stop(void);
bool cam_usb_frame(uint32_t timeout_ms, CamFrame* out);
void cam_usb_frame_release(void);
void cam_usb_status(CamHwStatus* out);

// ── Pictures from a frame (either camera's) ──────────────────────────────────
// The encoder and the scaler are started at their first use and stay until
// cam_hw_pictures_end, which every camera's stop calls first.

// JPEG of the frame at quality 1..100. *out receives a buffer of *len bytes
// that the caller frees with cam_hw_free. False = the encoder failed
// ([CAM] FAIL line).
bool cam_hw_encode_jpeg(const CamFrame* f, int quality, uint8_t** out, size_t* len);
void cam_hw_free(void* p);

// Shuts the encoder and the scaler down. False = one of them did not shut
// down ([CAM] FAIL line); it is then still there.
bool cam_hw_pictures_end(void);

// A pixel buffer for cam_hw_scale to write a w x h RGB565 picture into, zeroed;
// *bytes receives its size. Freed with cam_hw_free. NULL = no memory.
uint8_t* cam_hw_view_alloc(int w, int h, size_t* bytes);

// The frame reduced to sixteenths/16 of its size (1..16), turned turn_cw
// degrees clockwise (0, 90, 180, 270) and, with mirror, flipped left to
// right, written as RGB565 to dst, a cam_hw_view_alloc buffer of the
// resulting dst_w x dst_h (frame size x sixteenths / 16, rounded down, the
// two swapped for 90 and 270).
bool cam_hw_scale(const CamFrame* f, uint8_t* dst, size_t dst_bytes, int dst_w, int dst_h,
                  int sixteenths, int turn_cw, bool mirror);
