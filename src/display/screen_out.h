#pragma once

// screen_out.h — a copy of what the panel shows, for readers off the device:
// the USB display driver's socket (src/usb/usb_core.cpp) and the plugin
// loader's screen calls (src/plugin/). Up to SCREEN_OUT_READERS readers at
// once, each with its own marks of the rows that changed since it last took
// them. The copy exists while a reader is open: allocated in PSRAM with the
// first, freed with the last.
//
// FEED. The display backends (src/display/display_*.cpp) hand every pixel
// they put on the panel to the copy: screen_out_rect at the entry of
// display_dev_flush_rect and display_dev_blit, screen_out_fill_black in
// display_dev_fill_black, and screen_out_reset where they clear the panel
// for a new geometry (display_dev_set_orientation, display_dev_module_video).
// Coordinates are the backend's own: the effective orientation's logical
// space, display_dev_width() x display_dev_height(). Pixels are RGB565 with
// the high byte first, as LVGL (LV_COLOR_16_SWAP) and the game modules hand
// them over. Every write is compared with the copy while a reader is open,
// the game's frames and its one-off pushes alike (the letterbox pads, the
// on-screen keyboard, the key feedback): a backend cannot tell them apart.
// Only what differs is copied and marked: a row equal to the copy is neither,
// a changed row from its first to its last differing pixel. A game hands
// over its whole frame each time, so on a still scene its readers have
// nothing to take. With no reader open, each feed call returns after one
// test.
//
// READ. One task per reader id. A reader opens, reads the info, then takes
// changed spans and reads their pixels with screen_out_row(). Marks are set
// after the pixels are written and cleared before the span is handed out,
// so a row written while a reader reads it is marked again and the reader
// sends it again: no change is lost, a torn row is replaced.
//
// FIRST PICTURE. The panels of the S3 boards cannot be read back, so the
// first reader's open asks for a repaint: the next LVGL pass invalidates the
// whole screen (src/main.cpp), and the next game frame pushes its letterbox
// pads again (src/elf_host.cpp). A later reader gets the copy as it is, with
// every row marked for it. A reader that opens during a game gets the game's
// picture only as the module draws it again: a full-frame module fills it
// with its next frame; a module that pushes only changed rectangles, or a
// paused game, leaves the parts it does not redraw black until it does.

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SCREEN_OUT_READERS 2

typedef struct {
  uint16_t w, h;     // the copy's size now: display_dev_width() x display_dev_height()
  uint32_t gen;      // changes with the size or a new whole picture (orientation,
                     // game start and exit); every row is then marked
} ScreenOutInfo;

typedef struct {
  uint16_t y;        // the row
  uint16_t x0, x1;   // its changed columns, both inclusive
  uint32_t gen;      // the generation the row belongs to: a different one than the
                     // reader last saw means the size may have changed (read the
                     // info again); every row of the new generation is marked
} ScreenOutSpan;

// ── Feed: the display backends ─────────────────────────────────────────────
void screen_out_rect(int x, int y, int w, int h, const uint16_t* px);
void screen_out_fill_black(void);
// The panel was cleared for a new geometry: the copy is cleared, its size
// read again, and the generation changes.
void screen_out_reset(void);

// ── Repaint request: consumed by whoever paints ────────────────────────────
// True once after a first reader opened: the LVGL loop then invalidates the
// whole screen, a game's frame path pushes its border pads again.
bool screen_out_repaint_take(void);

// ── Readers ────────────────────────────────────────────────────────────────
// Open a reader. wake(ctx) is called, in the feeding task, when a change
// arrives for a reader that had nothing pending; it must be short and must
// not block (usb_task's calls usb_host_client_unblock). Pass NULL to use
// screen_out_wait() instead. Returns the reader id, or -1 when every slot is
// taken or the copy cannot be allocated.
int  screen_out_open(void (*wake)(void* ctx), void* ctx);
void screen_out_close(int id);

bool screen_out_info(int id, ScreenOutInfo* out);

// The next changed span for this reader, marked as taken. False = nothing
// pending.
bool screen_out_take(int id, ScreenOutSpan* out);

// Row y of the copy, info.w pixels; NULL when y is not below the current
// height. The pointer stays valid until the reader closes; the row's
// contents may change while it is read (the row is then marked again).
const uint16_t* screen_out_row(int id, uint16_t y);

// For a reader opened without a wake callback: block until something is
// pending or timeout_ms passes. True = something is pending.
bool screen_out_wait(int id, uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif
