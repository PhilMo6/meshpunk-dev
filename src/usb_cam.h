#pragma once

// USB camera frames: the source the USB host's "uvc" class driver provides
// (src/usb/usb_drv_uvc.cpp, T-Display P4 builds) while USB host mode runs
// and a UVC camera is attached.
//
// One stream at a time. Every function here is called from the consumer's
// own task: not from usb_task, not from the UVC driver's task.

#include <stdint.h>
#include <stddef.h>

typedef enum {
  USBCAM_FMT_MJPEG = 1,   // each frame is one JPEG image
  USBCAM_FMT_YUY2  = 2,   // each frame is w * h * 2 bytes, packed Y0 U Y1 V
} UsbCamFormat;

typedef struct {
  uint8_t  format;        // UsbCamFormat
  uint16_t w, h;
  uint16_t fps;           // the mode's default frame rate, rounded
} UsbCamMode;

typedef struct {
  const uint8_t* data;    // the buffer usbcam_read was given
  size_t   len;
  uint8_t  format;        // UsbCamFormat
  uint16_t w, h;
  uint32_t seq;           // frames received since usbcam_open, this one included
} UsbCamFrame;

// True while a camera is attached and its driver is started.
bool usbcam_present(void);

// The attached camera's MJPEG and YUY2 modes, in the order of its
// descriptors. Returns the number written (at most max), 0 without a camera.
int usbcam_modes(UsbCamMode* out, int max);

// Negotiates `mode` (format, w, h; the mode's default frame rate) and starts
// the stream. False, with the reason in the USB log, when there is no
// camera, a stream is already open, or the camera refuses the mode.
//
// Frame buffers: a YUY2 stream gets buffers of the size the camera reports
// for the mode; an MJPEG stream gets buffers of w * h / 2 bytes (4 bits a
// pixel), and a frame larger than that is dropped and counted
// (usbcam_dropped).
bool usbcam_open(const UsbCamMode* mode);

// The size of the open stream's frame buffers: no frame is larger. 0 without
// a stream.
size_t usbcam_frame_max(void);

// Copies the newest complete frame into buf (cap bytes), waiting up to
// timeout_ms for one that arrived since the previous read. The copy is the
// caller's; nothing of the driver's is held afterwards. False on timeout,
// without an open stream, once the camera is gone, or when the frame does
// not fit in cap.
bool usbcam_read(uint32_t timeout_ms, uint8_t* buf, size_t cap, UsbCamFrame* out);

// Frames the open stream lost since usbcam_open: larger than the frame
// buffer, cut short, or hit by a transfer error.
uint32_t usbcam_dropped(void);

// Stops the stream and frees its buffers.
void usbcam_close(void);
