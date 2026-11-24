// cam_lua.h — the camera's Lua bindings (cam_lua.cpp), generic for every
// camera app: photos, a viewfinder, picture analysis. FW_API 16.
//
// Cameras: the device's own ("sensor") and a USB camera ("usb", a UVC camera
// with MJPEG modes, there while USB host mode runs and one is attached).
//
//   _cam_info() -> table | nil          nil on a device whose firmware takes no camera of either
//                                       kind. cameras = the ones that can be opened now, the device's
//                                       own first: { { id = "sensor" | "usb", name = "OV2710" | "USB
//                                       camera", rotate =, modes = { { w =, h =, fps = }, ... } }, ... };
//                                       modes: the camera's default mode first; rotate: the
//                                       opts.rotate value (below) that shows its frames upright on
//                                       this device's screen, 0 | 90 | 180 | 270.
//                                       usb = true when this firmware takes USB cameras.
//                                       With a session open also session = { camera = id, owner =,
//                                       mode =, w =, h =, running =, frames =, rx_errors = } (running
//                                       false: stopped for standby, or not restarted after it; frames
//                                       taken and frames lost since the hardware last started)
//   _cam_open(owner [, opts]) -> true | nil, err
//                                       one owner at a time; err names the holder. opts.camera = an
//                                       id from cameras (default: the first one there), opts.mode =
//                                       an index into that camera's modes (default 1). Powers the
//                                       camera and starts the stream
//   _cam_close()                        ends the session: every viewfinder picture of it is freed (stop
//                                       the widgets drawing from them first), the camera is stopped.
//                                       Also ends the QR scanner (below), with or without a session:
//                                       waits for a scan that runs, frees the scanner's memory
//   _cam_owner() -> name | nil
//   _cam_grab([timeout_ms]) -> seq, w, h | nil, err
//                                       latches the newest frame for the calls below and drops the one
//                                       latched before; waits up to timeout_ms (default 1000) for it.
//                                       seq counts the frames taken since the hardware last started
//   _cam_stats([bands]) -> table | nil, err
//                                       of the latched frame: r, g, b (means, 0..255), luma_min,
//                                       luma_max, luma_mean, hist = 16 luma bins dark to bright in
//                                       parts per thousand; bands = n (1..32) adds bands = { { r, g, b },
//                                       ... }, the mean colour of n vertical bands of equal width
//   _cam_save(path [, opts]) -> bytes | nil, err
//                                       writes the latched frame. opts.format = "jpg" or "bmp" (the
//                                       16-bit pixels as they are); without it the path's extension
//                                       decides, ".bmp" = bmp, anything else jpg. opts.rotate = 0 | 90
//                                       | 180 | 270 turns the picture clockwise before it is written.
//                                       jpg: the device's own camera goes through the hardware
//                                       encoder at opts.quality 1..100 (default 90); a USB camera's
//                                       frame is written as the camera sent it (quality does not
//                                       apply), unless it is turned
//   _cam_view(max_w, max_h [, opts]) -> dsc, w, h | nil, err
//                                       a viewfinder picture: an image source (img:set_src(dsc)) of the
//                                       largest reduction of the frame, in sixteenths, that fits the
//                                       box. opts.rotate = 0 | 90 | 180 | 270 degrees clockwise,
//                                       opts.mirror = true flips it left to right
//   _cam_view_update(dsc) -> true | nil, err
//                                       scales the latched frame into it (the widget then needs an
//                                       invalidate)
//   _cam_set(name, value) -> true | nil, err
//   _cam_get(name) -> value | nil       the device's own camera only: "hflip", "vflip" (booleans),
//                                       "ae_level" (the sensor's exposure target, 2..235),
//                                       "test_pattern" (boolean: the sensor's colour bars in place of
//                                       the scene). They last for the session; _cam_get answers nil
//                                       for one not set in it
//   _cam_qr_scan([opts]) -> true | nil, err
//                                       starts a QR-code scan of the latched frame and returns at once:
//                                       the grey picture is made now (the frame may be grabbed again
//                                       right after), finding and decoding run in the background.
//                                       opts.scale = 1..4 reduces the picture by that factor first
//                                       (default: 2 for frames over a million pixels, else 1).
//                                       opts.image = an image handle of _img_open / _img_scale: that
//                                       picture is scanned instead, no session needed (it may be
//                                       closed once the call returns). Every second scan stretches
//                                       the top of the grey range first (bright = true in the
//                                       result). err: a scan is running, no frame, not an open
//                                       image, no decoder on this device
//   _cam_qr_poll() -> table | nil       nil while a scan runs or when none finished since the last
//                                       call; else codes = QR codes seen, and either text (the data of
//                                       the first that decoded, any bytes), version, ecc ("L" | "M" |
//                                       "Q" | "H"), type ("numeric" | "alphanumeric" | "byte" |
//                                       "kanji"), eci (when the code names one; 26 = UTF-8), or error
//                                       (why the first code seen did not decode); and w, h (the grey
//                                       picture), bright, grey_ms, scan_ms
//
// Standby stops the hardware and the wake starts it again, in the same mode
// with the controls set again; the session and its viewfinder pictures stay,
// a latched frame is dropped. Lua teardown ends the session and the QR
// scanner.

#pragma once

extern "C" {
#include <lua.h>
}

void cam_register_lua(lua_State* L);

// End the session and the QR scanner from the C side (Lua teardown, after
// lua_close has deleted the widgets that draw from its viewfinder pictures);
// no-op without either.
void cam_lua_close_all(const char* reason);

// Standby and wake (see above); no-op without a session.
void cam_lua_standby(bool asleep);
