// plugin.c — qr.plugin.elf, the QR decoder plugin (src/plugin/plugin_abi.h):
// quirc (quirc/, with its MESHPUNK.md) behind the plugin host's picture
// service. The QR Scanner app loads it, hands it grey pictures with
// _plugin_picture and reads what it found with _plugin_read.
//
// One scan a picture: every second picture is first "brightened", then the
// picture is made black and white from local thresholds, quirc finds the
// codes in it, and the first code that decodes is the result (a code that
// fails its error correction is tried mirrored too).
//
// Results of one picture, in this order:
//   D<bytes>   a piece of the decoded data, at most 1,000 bytes, in order
//   X<text>    no code decoded: why the first one found did not
//   R<codes>,<w>,<h>,<bright>,<ms>,<regions>
//              the scan is over: codes found, the picture's size, 1 for a
//              brightened scan, the scan's time, the dark regions quirc
//              labelled. With a decoded code five more fields follow:
//              ,<version 1..40>,<ecc L|M|Q|H>,<data type 1|2|4|8>,<eci>,<bytes>
//   F<text>    the scan could not run (in place of the R line)
// The data type is quirc's: 1 numeric, 2 alphanumeric, 4 byte, 8 kanji.
// The R or F line is the last of a picture and is queued after the picture
// went back to the host (picture_done): the app that reads it can hand over
// the next one.
//
// Memory: everything is PSRAM from the host's psram_alloc: the work record,
// quirc's own record (16 bytes a region: QUIRC_MAX_REGIONS in build.ps1),
// its label picture (two bytes a pixel), its flood-fill area and the
// thresholds' block table. The picture itself is the host's.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../../src/plugin/plugin_abi.h"
#include "quirc/quirc.h"
#include "quirc/quirc_internal.h"   // struct quirc: the regions a scan labelled

#define PIECE_BYTES 1000            // decoded data in one D result

typedef struct {
    struct quirc_code code;
    struct quirc_data data;
    uint8_t           bright[256];  // the "bright" tone curve: 255 * (v / 255)^4
    char              piece[PIECE_BYTES + 1];
} QrWork;

static const PluginHostApi* s_api    = NULL;
static QrWork*              s_w      = NULL;
static struct quirc*        s_q      = NULL;
static uint8_t*             s_blocks = NULL;    // binarize(): one value an 8 x 8 block
static uint32_t             s_blocks_len = 0;
static volatile uint32_t    s_scans  = 0;

// ── quirc's allocations and its hook (quirc/quirc_internal.h) ────────────────

void* quirc_host_malloc(size_t n) {
    return s_api->psram_alloc((uint32_t)n);
}

void* quirc_host_calloc(size_t n, size_t s) {
    if (s && n > 0xFFFFFFFFu / s) return NULL;
    void* p = s_api->psram_alloc((uint32_t)(n * s));
    if (p) memset(p, 0, n * s);
    return p;
}

void quirc_host_free(void* p) {
    if (p) s_api->psram_free(p);
}

// quirc calls this before it fits each candidate grid: a picture with many
// finder patterns gives up to 64 of them, each a slow fit. The wait lets the
// core's idle task run (the task watchdog checks it); an unload ends the
// search.
int quirc_grid_hook(void) {
    if (s_api->should_stop()) return 1;
    s_api->delay_ms(1);
    return 0;
}

// ── Black and white ──────────────────────────────────────────────────────────
// Local thresholds (the hybrid binarizer of the ZXing project): each 8 x 8
// block gets the mean of its pixels, or for a block without contrast a value
// from its neighbours; each pixel is compared with the mean of the 5 x 5
// blocks around its own. quirc's own threshold is one value for the whole
// picture (Otsu's), which a lit screen in a dark room sets between the room
// and the screen, so a code on the screen comes out all white. Writes 0 and
// 255 over the grey values; quirc's threshold then falls between the two.
// w and h at least 40.
static void binarize(uint8_t* img, int w, int h, uint8_t* bp) {
    const int sw = (w + 7) >> 3, sh = (h + 7) >> 3;
    const int maxx = w - 8, maxy = h - 8;
    for (int by = 0; by < sh; by++) {
        const int yo = (by << 3) > maxy ? maxy : (by << 3);
        for (int bx = 0; bx < sw; bx++) {
            const int xo = (bx << 3) > maxx ? maxx : (bx << 3);
            uint32_t sum = 0;
            int mn = 255, mx = 0;
            for (int yy = 0; yy < 8; yy++) {
                const uint8_t* p = img + (size_t)(yo + yy) * w + xo;
                for (int xx = 0; xx < 8; xx++) {
                    const int v = p[xx];
                    sum += (uint32_t)v;
                    if (v < mn) mn = v;
                    if (v > mx) mx = v;
                }
            }
            int avg = (int)(sum >> 6);
            if (mx - mn <= 24) {                // no contrast: light, unless the neighbours say dark
                avg = mn / 2;
                if (by > 0 && bx > 0) {
                    const int nb = (bp[(by - 1) * sw + bx] + 2 * bp[by * sw + bx - 1] + bp[(by - 1) * sw + bx - 1]) / 4;
                    if (mn < nb) avg = nb;
                }
            }
            bp[by * sw + bx] = (uint8_t)avg;
        }
    }
    for (int by = 0; by < sh; by++) {
        const int top = by < 2 ? 2 : (by > sh - 3 ? sh - 3 : by);
        const int y1 = (by << 3) + 8 < h ? (by << 3) + 8 : h;
        for (int bx = 0; bx < sw; bx++) {
            const int left = bx < 2 ? 2 : (bx > sw - 3 ? sw - 3 : bx);
            int sum = 0;
            for (int dy = -2; dy <= 2; dy++) {
                const uint8_t* r = bp + (top + dy) * sw + left;
                sum += r[-2] + r[-1] + r[0] + r[1] + r[2];
            }
            const int t = sum / 25;
            const int x1 = (bx << 3) + 8 < w ? (bx << 3) + 8 : w;
            for (int y = by << 3; y < y1; y++) {
                uint8_t* p = img + (size_t)y * w;
                for (int x = bx << 3; x < x1; x++) p[x] = (p[x] <= t) ? 0 : 255;
            }
        }
    }
}

// ── Results ──────────────────────────────────────────────────────────────────

// Queues one result. The app empties the queue at every tick of its
// viewfinder; a full queue is waited out for 2 s, then the result is lost.
static void put(const char* data, uint32_t len) {
    for (int i = 0; i < 400 && !s_api->should_stop(); i++) {
        if (s_api->publish(data, len)) return;
        s_api->delay_ms(5);
    }
}

static void put_text(char kind, const char* text) {
    char line[160];
    const int n = snprintf(line, sizeof(line), "%c%s", kind, text);
    put(line, (uint32_t)(n < (int)sizeof(line) ? n : (int)sizeof(line) - 1));
}

// ── One scan ─────────────────────────────────────────────────────────────────

#define LAST_BYTES 160

// Queues the picture's D and X results and writes its last line (R or F)
// into `last` (LAST_BYTES) for the worker to queue.
static void scan(uint8_t* px, uint32_t w, uint32_t h, char* last) {
    const uint32_t t0 = s_api->ticks_ms();
    if (w < 40 || h < 40 || w > 0xFFFF || h > 0xFFFF) {
        snprintf(last, LAST_BYTES, "Fthe picture's size is out of range");
        return;
    }
    if (!s_w) {
        s_w = (QrWork*)s_api->psram_alloc(sizeof(QrWork));
        if (s_w) {
            memset(s_w, 0, sizeof(QrWork));
            // 255 * (v / 255)^4, rounded: v^4 fits 32 bits (255^4 = 4,228,250,625).
            for (uint32_t v = 0; v < 256; v++)
                s_w->bright[v] = (uint8_t)((v * v * v * v + 8290687u) / 16581375u);
        }
    }
    if (s_w && !s_q) s_q = quirc_new();
    const uint32_t nblocks = ((w + 7) >> 3) * ((h + 7) >> 3);
    if (s_w && s_q && s_blocks_len < nblocks) {
        if (s_blocks) s_api->psram_free(s_blocks);
        s_blocks     = (uint8_t*)s_api->psram_alloc(nblocks);
        s_blocks_len = s_blocks ? nblocks : 0;
    }
    if (!s_w || !s_q || !s_blocks) {
        snprintf(last, LAST_BYTES, "Fno memory for the QR decoder");
        return;
    }

    // A "bright" scan first stretches the top of the grey range: a camera's
    // tone curve leaves the dark modules of an overexposed code (a lit
    // screen in a dark room) only a few levels below its white.
    const bool bright = (s_scans & 1u) != 0;
    if (bright) {
        const size_t n = (size_t)w * h;
        for (size_t i = 0; i < n; i++) px[i] = s_w->bright[px[i]];
    }
    binarize(px, (int)w, (int)h, s_blocks);
    if (quirc_attach(s_q, px, (int)w, (int)h) != 0) {
        snprintf(last, LAST_BYTES, "Fno memory for a %ux%u picture", (unsigned)w, (unsigned)h);
        return;
    }
    quirc_begin(s_q, NULL, NULL);
    quirc_end(s_q);

    const int   codes = s_api->should_stop() ? 0 : quirc_count(s_q);
    bool        decoded = false;
    const char* error = NULL;
    for (int i = 0; i < codes && !decoded; i++) {
        quirc_extract(s_q, i, &s_w->code);
        quirc_decode_error_t e = quirc_decode(&s_w->code, &s_w->data);
        if (e == QUIRC_ERROR_DATA_ECC) {            // a mirrored code (ISO 18004:2015)
            quirc_flip(&s_w->code);
            e = quirc_decode(&s_w->code, &s_w->data);
        }
        if (e == QUIRC_SUCCESS) decoded = true;
        else if (!error) error = quirc_strerror(e);
    }
    s_scans = s_scans + 1;
    const uint32_t ms      = s_api->ticks_ms() - t0;
    const int      regions = s_q->num_regions - QUIRC_PIXEL_REGION;

    if (decoded) {
        static const char k_ecc[4] = { 'M', 'L', 'H', 'Q' };   // QUIRC_ECC_LEVEL_M .. _Q
        const int lvl = s_w->data.ecc_level;
        const uint8_t* p = s_w->data.payload;
        int left = s_w->data.payload_len;
        while (left > 0) {
            const int n = left < PIECE_BYTES ? left : PIECE_BYTES;
            s_w->piece[0] = 'D';
            memcpy(s_w->piece + 1, p, (size_t)n);
            put(s_w->piece, (uint32_t)n + 1);
            p    += n;
            left -= n;
        }
        snprintf(last, LAST_BYTES, "R%d,%u,%u,%d,%u,%d,%d,%c,%d,%u,%d", codes, (unsigned)w, (unsigned)h,
                 bright ? 1 : 0, (unsigned)ms, regions, s_w->data.version,
                 (lvl >= 0 && lvl < 4) ? k_ecc[lvl] : '?', s_w->data.data_type, (unsigned)s_w->data.eci,
                 s_w->data.payload_len);
    } else {
        if (error) put_text('X', error);
        snprintf(last, LAST_BYTES, "R%d,%u,%u,%d,%u,%d", codes, (unsigned)w, (unsigned)h, bright ? 1 : 0,
                 (unsigned)ms, regions);
    }
}

// ── The plugin ───────────────────────────────────────────────────────────────

static bool qr_init(const PluginHostApi* api, void* const* blocks) {
    (void)blocks;
    s_api        = api;
    s_w          = NULL;
    s_q          = NULL;
    s_blocks     = NULL;
    s_blocks_len = 0;
    s_scans      = 0;
    return true;
}

static void qr_worker(const PluginHostApi* api) {
    char cmd[32];
    char last[LAST_BYTES];
    while (!api->should_stop()) {
        api->wait(250);
        while (api->command(cmd, sizeof(cmd)) != 0) {}      // the plugin takes no commands
        uint8_t* px = NULL;
        uint32_t w = 0, h = 0;
        if (!api->picture_take(&px, &w, &h)) continue;
        last[0] = 0;
        scan(px, w, h, last);
        api->picture_done();
        put(last, (uint32_t)strlen(last));
    }
    if (s_q) quirc_destroy(s_q);
    if (s_blocks) api->psram_free(s_blocks);
    if (s_w) api->psram_free(s_w);
    s_q = NULL;
    s_blocks = NULL;
    s_w = NULL;
}

static void qr_status(char* out, uint32_t n) {
    snprintf(out, n, "%u scans", (unsigned)s_scans);
}

static void qr_deinit(const PluginHostApi* api) { (void)api; }

__attribute__((visibility("default")))
const PluginDesc plugin_ops = {
    PLUGIN_ABI_VERSION,
    "qr",
    { { { 0, PLUGIN_MEM_NONE }, { 0, PLUGIN_MEM_NONE }, { 0, PLUGIN_MEM_NONE }, { 0, PLUGIN_MEM_NONE } },
      6144 },
    qr_init,
    qr_worker,
    qr_status,
    qr_deinit,
};
