#pragma once

// USB camera frames: the consumer's side of the USB host core's camera socket
// (src/usb/usb_core.cpp, ESP-IDF 5 builds: the T-Display P4 and the S3
// boards). A camera driver module registers with the socket
// (usb/usb_driver_abi.h) while USB host mode runs and its camera is
// attached; without one every call here answers "no camera".
//
// One stream at a time. Every function here is called from the consumer's
// own task, one task at a time: not from usb_task.

#include <stdint.h>
#include <stddef.h>

#include "usb/usb_driver_abi.h"   // UsbCamMode, USB_CAM_FMT_*

#define USBCAM_FMT_MJPEG USB_CAM_FMT_MJPEG   // each frame is one JPEG image

typedef struct {
  const uint8_t* data;    // the buffer usbcam_read was given
  size_t   len;
  uint8_t  format;        // USBCAM_FMT_*
  uint16_t w, h;
  uint32_t seq;           // frames received since usbcam_open, this one included
} UsbCamFrame;

// True while a camera is attached and its driver is started.
bool usbcam_present(void);

// The folder the camera's driver was loaded from ("L:/usb_drivers/<name>" or
// "S:/meshpunk/usb_drivers/<name>"), where the files that belong to that
// driver are. False without a camera.
bool usbcam_driver_dir(char* out, size_t n);

// The attached camera's modes, in the order of its descriptors. Returns the
// number written (at most max), 0 without a camera.
int usbcam_modes(UsbCamMode* out, int max);

// Negotiates `mode` (format, w, h; the mode's default frame rate) and starts
// the stream. False, with the reason in the USB log, when there is no
// camera, a stream is already open, the format is not MJPEG, or the camera
// refuses the mode.
//
// Frame buffers: three in PSRAM, each w * h / 2 bytes (4 bits a pixel); a
// frame larger than that is dropped and counted (usbcam_dropped).
bool usbcam_open(const UsbCamMode* mode);

// The size of the open stream's frame buffers: no frame is larger. 0 without
// a stream.
size_t usbcam_frame_max(void);

// Copies the newest complete frame into buf (cap bytes), waiting up to
// timeout_ms for one that arrived since the previous read. The copy is the
// caller's; nothing of the socket's is held afterwards. False on timeout,
// without an open stream, once the camera is gone, or when the frame does
// not fit in cap.
bool usbcam_read(uint32_t timeout_ms, uint8_t* buf, size_t cap, UsbCamFrame* out);

// Frames the open stream lost since usbcam_open: larger than the frame
// buffer, cut short, or hit by a transfer error.
uint32_t usbcam_dropped(void);

// Stops the stream and frees its buffers.
void usbcam_close(void);
