// screenshot.cpp — RGB565 staging buffer + the screenshot's PNG file (contract:
// screenshot.h).
//
// The PNG is the streaming encoder of src/png565.h in its SHARP mode (why a
// hand-written writer, and how it works: png565.cpp). Its state takes
// png565_scratch_bytes(width) of PSRAM for the length of one write.
//
// The file half (screenshot_png_write_565) compiles standalone on a host with
// SCREENSHOT_HOST_TEST defined, together with src/png565.cpp;
// tools/screenshot_png_test verifies its output against zlib.

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "png565.h"

#ifndef SCREENSHOT_HOST_TEST
#include <Arduino.h>
#include <esp_heap_caps.h>
#include <sys/stat.h>
#include <time.h>

#include "screenshot.h"
#include "display/display_dev.h"
#include "meshpunk_sync.h"   // SLog
#include "meshpunk_main.h"   // sd_mounted, firmware_rtc_epoch, firmware_tz_offset_minutes
#include "usb_manager.h"     // usbdrive_active

#define SS_MALLOC(n) heap_caps_malloc((n), MALLOC_CAP_SPIRAM)
#define SS_FREE(p)   heap_caps_free(p)
#else
#define SS_MALLOC(n) malloc(n)
#define SS_FREE(p)   free(p)
#endif

// ── PNG file ────────────────────────────────────────────────────

static bool file_out(void* ctx, const uint8_t* p, uint32_t n) {
    return fwrite(p, 1, n, (FILE*)ctx) == n;
}

typedef struct {
    const uint16_t* px;
    int             w;
} ContigSrc;

static const uint16_t* contig_row(void* ctx, int y) {
    const ContigSrc* c = (const ContigSrc*)ctx;
    return c->px + (size_t)y * c->w;
}

// Write `src` (big-endian RGB565, tightly packed, w*h) to an already-open file
// as an 8-bit truecolour PNG: png565's SHARP mode. Returns false on any write
// failure.
bool screenshot_png_write_565(FILE* f, const uint16_t* src, int w_px, int h_px) {
    if (!f || !src || w_px <= 0 || h_px <= 0) return false;
    void* scratch = SS_MALLOC(png565_scratch_bytes(w_px));
    if (!scratch) return false;
    ContigSrc c = { src, w_px };
    bool ok = png565_encode(scratch, w_px, h_px, PNG565_SHARP, contig_row, &c, file_out, f);
    SS_FREE(scratch);
    return ok;
}

#ifndef SCREENSHOT_HOST_TEST

// ── Staging buffer ──────────────────────────────────────────────────────────

static uint16_t* s_buf = nullptr;
static int       s_w = 0, s_h = 0;
static uint32_t  s_seq = 0;      // same-second / no-clock filename disambiguator

bool screenshot_begin(void) {
    if (s_buf) return false;                 // one capture at a time
    s_w = display_dev_width();
    s_h = display_dev_height();
    size_t bytes = (size_t)s_w * s_h * 2;
    s_buf = (uint16_t*)heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM);
    if (!s_buf) {
        SLog.printf("[shot] no PSRAM for %u byte frame\n", (unsigned)bytes);
        return false;
    }
    memset(s_buf, 0, bytes);                 // 0x0000 is black in either byte order
    return true;
}

bool screenshot_busy(void) { return s_buf != nullptr; }

void screenshot_end(void) {
    if (!s_buf) return;
    heap_caps_free(s_buf);
    s_buf = nullptr;
}

void screenshot_feed_be565(const uint16_t* px, int x, int y, int w, int h) {
    if (!s_buf || !px || w <= 0 || h <= 0) return;
    int sx = x < 0 ? -x : 0;                 // source column to start from
    int sy = y < 0 ? -y : 0;
    int dx = x < 0 ? 0 : x;
    int dy = y < 0 ? 0 : y;
    int cw = w - sx; if (dx + cw > s_w) cw = s_w - dx;
    int ch = h - sy; if (dy + ch > s_h) ch = s_h - dy;
    if (cw <= 0 || ch <= 0) return;
    for (int r = 0; r < ch; r++)
        memcpy(s_buf + (size_t)(dy + r) * s_w + dx,
               px + (size_t)(sy + r) * w + sx,
               (size_t)cw * 2);
}

bool screenshot_write_png(const char* vfs_path) {
    if (!s_buf || !vfs_path) return false;
    uint32_t t0 = millis();
    FILE* f = fopen(vfs_path, "wb");
    if (!f) {
        SLog.printf("[shot] cannot open %s\n", vfs_path);
        return false;
    }
    bool ok = screenshot_png_write_565(f, s_buf, s_w, s_h);
    long size = ftell(f);
    fclose(f);
    if (!ok) {
        remove(vfs_path);
        SLog.printf("[shot] write failed: %s\n", vfs_path);
        return false;
    }
    SLog.printf("[shot] %dx%d -> %s (%ld bytes, %lu ms)\n",
                s_w, s_h, vfs_path, size, (unsigned long)(millis() - t0));
    return true;
}

// ── Naming ──────────────────────────────────────────────────────────────────

bool screenshot_make_path(char* out, size_t n) {
    if (!out || n < 16) return false;

    // Writing to a card the PC owns is not safe. NO PATH REACHES THIS TODAY
    // (hw-checked): starting USB drive mode calls apps.close_all_backgrounds,
    // which takes the Screenshot app's button with it, and a module run stops
    // sharing because the app that pings the session dies with the Lua state.
    // Kept as the invariant guard — the cost of being wrong here is a corrupt
    // filesystem, not a missed screenshot.
    if (usbdrive_active()) {
        snprintf(out, n, "USB drive mode owns the SD card");
        return false;
    }
    const char* dir = sd_mounted ? "/sd/screenshots" : "/littlefs/screenshots";
    mkdir(dir, 0777);   // pre-existing is the normal case; the open below reports real failures

    uint32_t epoch = firmware_rtc_epoch();
    char stem[32];
    if (epoch > 0) {
        time_t local = (time_t)epoch + (time_t)firmware_tz_offset_minutes() * 60;
        struct tm tmv;
        gmtime_r(&local, &tmv);   // already shifted to local: no second conversion
        snprintf(stem, sizeof(stem), "shot_%04d%02d%02d_%02d%02d%02d",
                 tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                 tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    } else {
        snprintf(stem, sizeof(stem), "shot_%04u", (unsigned)(++s_seq & 0xFFFF));
    }

    snprintf(out, n, "%s/%s.png", dir, stem);
    for (int i = 2; i <= 99; i++) {
        struct stat st;
        if (stat(out, &st) != 0) return true;
        snprintf(out, n, "%s/%s_%02d.png", dir, stem, i);
    }
    return true;   // 99 shots in one second: the last name wins and is overwritten
}

bool screenshot_finish_to_disk(char* path_out, size_t path_n) {
    char path[96];
    // On either failure `path` carries the REASON, not a filename: callers put
    // this straight in front of the user, and "failed: /sd/screenshots/..."
    // reads like a success. The path itself is in the log line above.
    bool ok = screenshot_make_path(path, sizeof(path));
    if (ok && !screenshot_write_png(path)) {
        snprintf(path, sizeof(path), "%s", sd_mounted ? "SD write failed"
                                                      : "flash write failed");
        ok = false;
    }
    if (path_out && path_n) snprintf(path_out, path_n, "%s", path);
    screenshot_end();
    return ok;
}

#endif // !SCREENSHOT_HOST_TEST
