// screen_out_updater.cpp — the screen copy's feed calls for the updater
// program (contract: src/display/screen_out.h). The P4 updater compiles the
// panel backend (src/display/display_tdisplay_p4.cpp), which feeds the copy
// on every panel write; the updater has no reader of the copy, so its feed
// calls do nothing and the copy's code (src/display/screen_out.cpp) stays out
// of the updater slot. src/updater/ is not part of the firmware build
// (p4/components/meshpunk/CMakeLists.txt).

#include "display/screen_out.h"

void screen_out_rect(int, int, int, int, const uint16_t*) {}
void screen_out_fill_black(void) {}
void screen_out_reset(void) {}
