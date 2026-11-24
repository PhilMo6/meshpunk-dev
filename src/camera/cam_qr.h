// cam_qr.h — the camera's QR-code scanner.
//
// A scan has two halves: cam_qr_scan makes a grey picture of a frame in the
// caller's task (the frame can be released right after it returns), and a
// worker task finds and decodes the QR codes in that picture with quirc
// (lib/quirc). The caller polls for the result. One scan at a time. The
// frame is a camera frame or any picture in the same layout (cam_lua.cpp
// passes images of the image bridge). The scanner's memory and its task
// exist from the first scan to cam_qr_end, which the camera session's close,
// _cam_close and the Lua teardown call.

#pragma once

#include "cam_dev.h"

typedef struct {
  int            codes;      // QR codes found in the picture, decoded or not
  const uint8_t* text;       // the data of the first code that decoded, NULL when none did;
  size_t         len;        //   valid until the next cam_qr_scan or cam_qr_end
  int            version;    // of that code: 1..40
  char           ecc;        // 'L', 'M', 'Q' or 'H'
  int            data_type;  // its highest data type: 1 numeric, 2 alphanumeric, 4 byte, 8 kanji
  uint32_t       eci;        // ECI assignment number, 0 = none (26 = UTF-8)
  const char*    error;      // when no code decoded: why the first one found did not, else NULL
  uint16_t       w, h;       // the grey picture
  bool           bright;     // a "bright" scan: the top of the grey range stretched first;
                             //   every second scan is one
  uint32_t       grey_ms;    // making the grey picture (the caller's time)
  uint32_t       scan_ms;    // thresholds, finding and decoding (the worker's time)
} CamQrResult;

// This build has the decoder.
bool cam_qr_supported(void);

// Starts a scan of f (its data, w and h are used). scale 1..4: the grey
// picture is the frame reduced by that factor in each direction; 0: 2 for
// frames over a million pixels, else 1. False with the reason in err: a scan
// is running, no memory, or no decoder in this build.
bool cam_qr_scan(const CamFrame* f, int scale, char* err, size_t err_n);

// True with *out filled, once for each finished scan; false while a scan
// runs and when none was started since the last result.
bool cam_qr_poll(CamQrResult* out);

// Waits for a running scan to finish, then ends the worker and frees the
// scanner's memory. No-op when the scanner was never used.
void cam_qr_end(void);
