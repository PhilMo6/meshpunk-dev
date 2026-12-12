// png565.h — PNG encoder for big-endian RGB565 pixels, the screen's own byte
// order (LVGL's buffers with LV_COLOR_16_SWAP, the game modules' frames, the
// screen copy of src/display/screen_out.h). One encoder for the screenshot
// writer (src/screenshot.cpp) and the plugins' png_encode call
// (src/plugin/plugin_abi.h, version 4).
//
// Modes:
//   PNG565_SHARP    every pixel, 8-bit truecolour, rows Sub-filtered; each
//                   4 KB deflate block fixed Huffman or stored, whichever is
//                   smaller. These are a screenshot's bytes.
//   PNG565_HALF     every other pixel of every other row (w/2 x h/2),
//                   truecolour, every block fixed Huffman.
//   PNG565_PAL      256 colours: RGB332 indices (r5>>2, g6>>3, b5>>3) in a
//                   palette PNG whose palette expands them by bit
//                   replication; rows unfiltered; every block fixed Huffman.
//   PNG565_HALFPAL  both.
//
// The encoder streams: the caller's row() hands over one source row at a
// time and out() takes the PNG as it is made, a few KB at a time. Its state
// lives in the caller's scratch (png565_scratch_bytes); it allocates nothing
// and keeps no state between calls, so encodes in two tasks at once are
// independent.

#pragma once

#include <stddef.h>
#include <stdint.h>

enum Png565Mode {
    PNG565_SHARP   = 0,
    PNG565_HALF    = 1,
    PNG565_PAL     = 2,
    PNG565_HALFPAL = 3,
};

// The first pixel of source row y (0..h-1); the row's w pixels follow it.
// NULL ends the encode as failed.
typedef const uint16_t* (*Png565Row)(void* ctx, int y);

// Takes the next n bytes of the PNG; false ends the encode as failed.
typedef bool (*Png565Out)(void* ctx, const uint8_t* p, uint32_t n);

// Bytes of scratch an encode of a picture w pixels wide needs: any
// 4-byte-aligned memory the caller owns for the encode (PSRAM is fine).
size_t png565_scratch_bytes(int w);

// Encodes the w x h source in `mode`. False when w or h is below the mode's
// minimum (1, or 2 for the half modes), a row was NULL, or out() refused
// bytes.
bool png565_encode(void* scratch, int w, int h, Png565Mode mode,
                   Png565Row row, void* row_ctx, Png565Out out, void* out_ctx);
