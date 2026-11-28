// codec.c — mjpeg.camcodec.elf, the S3 boards' decoder for a USB camera's
// MJPEG frames (src/camera/camcodec_abi.h): Espressif's esp_new_jpeg decoder
// (its prebuilt ESP32-S3 library, NOTICE in this folder) behind the codec
// contract. The library is built for a firmware: the heap, log and maths
// calls it imports are answered here, the heap from the one PSRAM block the
// firmware hands to open().
//
// The library takes its tables at jpeg_dec_open and, with every image's
// header, frees four small blocks and takes them again, so the block has a
// first-fit allocator with a free, not a bump pointer. An 800x600 4:2:2
// stream holds 10.2 KB of it (measured on a Wio Tracker L2).

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../../src/camera/camcodec_abi.h"
#include "esp_jpeg_dec.h"

#define WORK_BYTES (64 * 1024)
#define ALIGN      16           // every block's data starts on this boundary

// ── The work block's allocator ───────────────────────────────────────────────
// Blocks lie end to end, each a 16-byte header and its data. Free neighbours
// are joined when an allocation walks over them.

typedef struct {
    uint32_t size;              // header and data, a multiple of ALIGN
    uint32_t used;
    uint32_t pad[2];
} Blk;

static uint8_t* s_work = NULL;
static void (*s_log)(const char* fmt, ...) = NULL;

static void heap_start(void* work) {
    s_work = (uint8_t*)work;
    Blk* b = (Blk*)s_work;
    b->size = WORK_BYTES;
    b->used = 0;
}

static void* heap_take(size_t bytes) {
    if (!s_work || bytes > WORK_BYTES) return NULL;
    const uint32_t need = (uint32_t)((bytes + ALIGN - 1) & ~(size_t)(ALIGN - 1)) + sizeof(Blk);
    uint32_t off = 0;
    while (off < WORK_BYTES) {
        Blk* b = (Blk*)(s_work + off);
        if (!b->used) {
            while (off + b->size < WORK_BYTES) {
                const Blk* n = (const Blk*)(s_work + off + b->size);
                if (n->used) break;
                b->size += n->size;
            }
            if (b->size >= need) {
                if (b->size - need >= 2 * sizeof(Blk)) {
                    Blk* rest = (Blk*)((uint8_t*)b + need);
                    rest->size = b->size - need;
                    rest->used = 0;
                    b->size = need;
                }
                b->used = 1;
                memset(b + 1, 0, b->size - sizeof(Blk));
                return b + 1;
            }
        }
        off += b->size;
    }
    if (s_log) s_log("no room for %u bytes in the decoder's %u", (unsigned)bytes, (unsigned)WORK_BYTES);
    return NULL;
}

static void heap_give(void* p) {
    if (!p || !s_work) return;
    const uint8_t* q = (const uint8_t*)p;
    if (q < s_work + sizeof(Blk) || q >= s_work + WORK_BYTES || ((uintptr_t)q & (ALIGN - 1))) {
        if (s_log) s_log("free of %p, not a block of the decoder's", p);
        return;
    }
    ((Blk*)p - 1)->used = 0;
}

// ── What the library imports ─────────────────────────────────────────────────

void* heap_caps_aligned_calloc(size_t alignment, size_t n, size_t size, uint32_t caps) {
    (void)caps;
    if (alignment > ALIGN) {
        if (s_log) s_log("an allocation on a %u-byte boundary: not served", (unsigned)alignment);
        return NULL;
    }
    return heap_take(n * size);
}

void* heap_caps_calloc_prefer(size_t n, size_t size, size_t num, ...) {
    (void)num;
    return heap_take(n * size);
}

void heap_caps_free(void* p) { heap_give(p); }

// The library's log lines carry their own prefix and end in a newline.
void esp_log_write(int level, const char* tag, const char* fmt, ...) {
    (void)level;
    (void)tag;
    if (!s_log) return;
    char line[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    size_t n = strlen(line);
    while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
    s_log("%s", line);
}

uint32_t esp_log_timestamp(void) { return 0; }

double ceil(double x) {
    const int i = (int)x;
    return (x > (double)i) ? (double)(i + 1) : (double)i;
}

// ── The codec ────────────────────────────────────────────────────────────────

static jpeg_dec_handle_t s_dec = NULL;

static const char* err_name(jpeg_error_t e) {
    switch (e) {
        case JPEG_ERR_OK:            return "ok";
        case JPEG_ERR_FAIL:          return "failed";
        case JPEG_ERR_NO_MEM:        return "no memory";
        case JPEG_ERR_NO_MORE_DATA:  return "image cut short";
        case JPEG_ERR_INVALID_PARAM: return "bad parameter";
        case JPEG_ERR_BAD_DATA:      return "bad data";
        case JPEG_ERR_UNSUPPORT_FMT: return "unsupported format";
        case JPEG_ERR_UNSUPPORT_STD: return "unsupported JPEG standard";
        default:                     return "unknown error";
    }
}

static const char* codec_open(void* work, void (*log)(const char* fmt, ...)) {
    if (!work) return "no work block";
    s_log = log;
    heap_start(work);
    jpeg_dec_config_t dc = DEFAULT_JPEG_DEC_CONFIG();       // no scale, no crop, no turn
    dc.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;
    const jpeg_error_t e = jpeg_dec_open(&dc, &s_dec);
    if (e != JPEG_ERR_OK) {
        s_dec = NULL;
        return err_name(e);
    }
    return NULL;
}

static const char* codec_decode(const uint8_t* jpeg, uint32_t len, uint16_t w, uint16_t h, uint8_t* out) {
    if (!s_dec) return "decoder not started";
    jpeg_dec_io_t io;
    memset(&io, 0, sizeof(io));
    io.inbuf     = (uint8_t*)jpeg;
    io.inbuf_len = (int)len;
    jpeg_dec_header_info_t hi;
    memset(&hi, 0, sizeof(hi));
    jpeg_error_t e = jpeg_dec_parse_header(s_dec, &io, &hi);
    if (e != JPEG_ERR_OK) return err_name(e);
    if (hi.width != w || hi.height != h) return "another size in its header";
    io.outbuf = out;
    e = jpeg_dec_process(s_dec, &io);
    return e == JPEG_ERR_OK ? NULL : err_name(e);
}

static void codec_close(void) {
    if (s_dec) jpeg_dec_close(s_dec);
    s_dec  = NULL;
    s_work = NULL;
    s_log  = NULL;
}

__attribute__((visibility("default")))
const CamCodecDesc camcodec_ops = {
    CAMCODEC_ABI_VERSION,
    "mjpeg",
    WORK_BYTES,
    codec_open,
    codec_decode,
    codec_close,
};
