// camcodec_abi.h — the contract between the S3 boards' camera code
// (cam_usb_s3.cpp) and a camera codec module, "mjpeg.camcodec.elf": a
// position-independent ELF in a USB camera driver's folder that decodes the
// pictures of that driver's camera. The S3 has no JPEG hardware and its
// firmware carries no JPEG decoder for camera frames: the codec is a file of
// the camera driver's package.
//
// The module exports one symbol, `camcodec_ops` (a const CamCodecDesc), and
// imports only the symbols of cam_usb_s3.cpp's export table (libc memory,
// string and formatting calls). The firmware loads it into PSRAM when a USB
// camera session starts and unloads it when the session ends. Every call
// comes from the task that runs the camera session, one at a time.

#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define CAMCODEC_ABI_VERSION 1

typedef struct {
    uint32_t    abi;          // == CAMCODEC_ABI_VERSION
    const char* name;         // short id for logs, e.g. "mjpeg"
    uint32_t    work_bytes;   // the PSRAM the codec's own allocations take: one block, open()'s

    // Starts a decoder of JPEG images to RGB565 (two bytes a pixel, low byte
    // first), neither scaled nor turned. work = work_bytes of PSRAM on a
    // 16-byte boundary, the codec's until close(). log prints one line to
    // the firmware's console. NULL = started; else the reason it did not.
    const char* (*open)(void* work, void (*log)(const char* fmt, ...));
    // Decodes one image, which must be w x h pixels, into out: w * h * 2
    // bytes on a 16-byte boundary. NULL = done; else the reason it failed
    // (the image is damaged, cut short, of another size, or of a kind the
    // decoder does not take).
    const char* (*decode)(const uint8_t* jpeg, uint32_t len, uint16_t w, uint16_t h, uint8_t* out);
    void (*close)(void);
} CamCodecDesc;
