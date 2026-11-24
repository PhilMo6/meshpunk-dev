// cam_none.cpp — cam_dev.h hardware layer for boards without a camera
// connector and without a USB camera driver (T-Deck, Heltec V4, Wio L2).

#include "cam_dev.h"

#if !defined(BOARD_TDISPLAY_P4)

CamDevKind cam_hw_kind(void)  { return CAM_DEV_NONE; }
bool       cam_hw_probe(void) { return true; }

int  cam_hw_modes(CamMode*, int)        { return 0; }
int  cam_hw_upright_turn(void)          { return 0; }
bool cam_hw_start(int)                  { return false; }
void cam_hw_stop(void)                  {}
bool cam_hw_running(void)               { return false; }
bool cam_hw_frame(uint32_t, CamFrame*)  { return false; }
void cam_hw_frame_release(void)         {}
bool cam_hw_set(CamControl, int)        { return false; }
void cam_hw_status(CamHwStatus* out)    { *out = CamHwStatus{}; }

bool cam_usb_supported(void)            { return false; }
bool cam_usb_present(void)              { return false; }
int  cam_usb_modes(CamMode*, int)       { return 0; }
bool cam_usb_start(int)                 { return false; }
void cam_usb_stop(void)                 {}
bool cam_usb_frame(uint32_t, CamFrame*) { return false; }
void cam_usb_frame_release(void)        {}
void cam_usb_status(CamHwStatus* out)   { *out = CamHwStatus{}; }

bool     cam_hw_encode_jpeg(const CamFrame*, int, uint8_t**, size_t*) { return false; }
void     cam_hw_free(void*)                                           {}
bool     cam_hw_pictures_end(void)                                    { return true; }
uint8_t* cam_hw_view_alloc(int, int, size_t*)                         { return nullptr; }
bool     cam_hw_scale(const CamFrame*, uint8_t*, size_t, int, int, int, int, bool) { return false; }

#endif
