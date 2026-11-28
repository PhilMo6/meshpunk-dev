// cam_capture.h — camera: the board-neutral part over the hardware layer
// (cam_dev.h). The cameras of a device are its own sensor ("sensor") and a
// USB camera ("usb"). One session, with one camera, and one latched frame;
// statistics, picture files and viewfinder pictures are made from the
// latched frame. Its user is the Lua bindings (cam_lua.cpp); the calls are
// for the Lua/LVGL thread.

#pragma once

#include "cam_dev.h"

#define CAM_MAX_CAMERAS 2
#define CAM_MAX_MODES   32

typedef struct {
  const char* id;       // "sensor" | "usb": the name a session is opened by
  const char* name;     // for people: "OV2710", "USB camera"
  int         rotate;   // the turn, in degrees clockwise, that shows its frames upright on the screen
} CamCamera;

// The cameras that can be opened now, the device's own first. Returns the
// count; writes up to max entries.
int cam_capture_cameras(CamCamera* out, int max);
// The modes of camera `id`, its default mode first. Returns the count (0 =
// no such camera now); writes up to max entries.
int cam_capture_modes(const char* id, CamMode* out, int max);

// mode = an index into cam_capture_modes(id). False = no such camera or
// mode, the start failed ([CAM] FAIL line in the log), or a session is open.
bool cam_capture_open(const char* id, int mode);
// Frees the viewfinder pictures, releases the latched frame, stops the
// hardware. No-op without a session.
void cam_capture_close(void);
bool cam_capture_is_open(void);
// The session's camera id, NULL without a session.
const char* cam_capture_camera(void);
// The session's camera is still attached (a USB camera can be unplugged).
// False without a session.
bool cam_capture_camera_present(void);
// The session's hardware is streaming: false between cam_capture_standby(true)
// and (false), and after a restart that failed.
bool cam_capture_running(void);
// Size of the session's frames. False without a session.
bool cam_capture_size(int* w, int* h);
// The session's hardware counters (cam_dev.h); all zero while it is not
// streaming.
void cam_capture_status(CamHwStatus* out);

// Standby: the hardware goes down for the sleep and comes back after it in
// the same mode with the controls set again. The viewfinder pictures stay
// (widgets draw from them); a latched frame is dropped. No-op without a
// session.
void cam_capture_standby(bool asleep);

// The session's camera has controls (the device's own sensor has; a USB
// camera has none here).
bool cam_capture_has_controls(void);
// The session's controls: applied now, and again after standby. False from
// cam_capture_set = a camera without controls, or the hardware refused.
bool cam_capture_set(CamControl c, int value);
// False = not set in this session (the camera's own default applies).
bool cam_capture_get(CamControl c, int* value);

// Releases the latched frame and latches the newest one. False = no frame
// within timeout_ms, or the hardware is not streaming; nothing is latched
// then.
bool cam_capture_grab(uint32_t timeout_ms);
// The latched frame, NULL without one.
const CamFrame* cam_capture_frame(void);

// Of the latched frame, from every 4th pixel of every 4th row.
typedef struct {
  uint8_t  mean[3];                   // red, green, blue, 0..255
  uint8_t  luma_min, luma_max, luma_mean;
  uint16_t hist[16];                  // luma, dark to bright, parts per thousand
} CamStats;

#define CAM_STATS_MAX_BANDS 32

// bands[i] = the mean red, green, blue of the i-th of nbands vertical bands
// of equal width (nbands 0 = none). False without a latched frame.
bool cam_capture_stats(CamStats* out, uint8_t (*bands)[3], int nbands);

typedef enum { CAM_FILE_JPEG = 0, CAM_FILE_BMP } CamFileKind;

// Writes the latched frame to path ("S:/...", "L:/...", "U:/..."); missing
// folders are created. BMP is the frame's 16-bit pixels. JPEG: a frame that
// came as a JPEG image (a USB camera's) is written as the camera sent it,
// with the standard Huffman tables added when it has none, and quality does
// not apply; any other frame goes through the board's encoder
// (cam_hw_encode_jpeg) at quality 1..100. turn_cw (0, 90, 180, 270) turns the
// picture clockwise first, and a turned picture always goes through the
// encoder. *bytes = the file's size.
// False with the reason in err.
bool cam_capture_save(const char* path, CamFileKind kind, int quality, int turn_cw,
                      size_t* bytes, char* err, size_t err_n);

// A viewfinder picture: an LVGL image descriptor (RGB565, an lv_image_dsc_t
// behind the pointer) that the session owns and frees when it closes; every
// widget must have stopped drawing from it by then. Its size is the largest
// reduction of the session's frames by a whole number of sixteenths that
// fits in max_w x max_h after the turn (turn_cw: 0, 90, 180 or 270 degrees
// clockwise). NULL = no session, a bad turn, a box smaller than 1/16 of the
// frame, or no memory.
const void* cam_capture_view_new(int max_w, int max_h, int turn_cw, bool mirror, int* w, int* h);
// Scales the latched frame into it. False = not a view of this session, no
// latched frame, or the scaler failed ([CAM] FAIL line).
bool cam_capture_view_update(const void* dsc);

// ── JPEG helpers, shared with the hardware layers ────────────────────────────
// The JPEG standard's Huffman tables (ISO/IEC 10918-1, Annex K.3.3) as the
// four DHT segments of a file (cam_jpeg_dht.inc), for MJPEG frames, which
// leave them out.
extern const uint8_t cam_jpeg_std_dht[];
extern const size_t  cam_jpeg_std_dht_len;
// Walks a JPEG image's segments from its start to its first scan. Returns
// the offset of that scan's SOS marker, 0 when the bytes are not a JPEG
// image that far; *has_dht = a Huffman table segment stands before it.
size_t cam_jpeg_first_scan(const uint8_t* d, size_t n, bool* has_dht);
