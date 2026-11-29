// cam_none.cpp — cam_dev.h hardware layer for the boards without a camera
// connector (T-Deck, Heltec V4, Wio L2): no sensor. They take USB cameras
// (cam_usb_s3.cpp: the USB camera calls and the pictures).

#include <sdkconfig.h>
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

#endif // !BOARD_TDISPLAY_P4
