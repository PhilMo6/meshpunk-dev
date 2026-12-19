// Dynamic USB driver: DisplayLink DL-1x0 / DL-1x5 USB display adapters
// (vendor 17E9, the vendor interface FF/00/00), match FF/00/00.
//
// The adapter makes the video signal from its own frame memory (16-bit
// pixels at byte address (y * width + x) * 2) and keeps the picture with no
// traffic; the host writes changed pixels into that memory with commands on
// the bulk OUT endpoint. This driver mirrors the device's screen there,
// through the firmware's screen socket (src/usb/usb_driver_abi.h, the screen
// copy of src/display/screen_out.h): the largest whole-number scale that
// fits the video mode, centred, black around it.
//
// Protocol facts from the Linux udl driver (drivers/gpu/drm/udl, GPL-2.0:
// facts only, no code) and Pico_USB_Disp (github.com/htlabnet/Pico_USB_Disp,
// MIT: its DisplayLink backend and protocol notes):
//  - channel select: vendor request 0x12 with the 16-byte standard key,
//    which turns the chip's encryption off;
//  - EDID: vendor request 0x02, wValue = offset << 8, wIndex 0xA1, two bytes
//    back, the EDID byte second; offsets 0-255 only;
//  - the vendor descriptor 0x5F: key 0x0200 = the most pixels a mode may
//    have;
//  - bulk commands start with 0xAF: 0x20 register write, 0x6B run-length
//    16-bit write, 0x6A in-memory 16-bit copy, 0xA0 flush; a count byte of
//    0 means 256;
//  - a mode: the register writes between 0xFF <- 0x00 and 0xFF <- 0xFF, the
//    timing counts coded by a 16-bit LFSR (taps 15, 4, 2, 1 from 0xFFFF).
//
// Commands from apps (_usb_drv_write("udl", text)), for bring-up and the
// USB Host app: "mirror", "picture", "mode 640|720|1080", "copy dst|src|off",
// "speed <bytes a transfer> <seconds>", "blank", "edid". The latest result
// line is published (_usb_drv_read("udl")) and logged. A command stops the
// job running and waits for the transfers in flight. Settings in the
// driver's conf file, one "key=value" a line: mode=640|720|1080 (else the
// largest the monitor lists that the screen fits in), copy=dst|src|off (the
// copy command's address order; dst = destination first), xfer=<bytes a
// transfer> (default: 2048 at full speed, 8192 at high speed),
// start=mirror|picture|idle (default mirror).
//
// Memory: the two transfer buffers are internal RAM (the host library's DMA
// buffers). At full speed (the ESP32-S3 boards) 64-byte packets carry at most
// 1,216,000 B/s, which 2 x 2048 bytes keep busy, and internal RAM is what a
// game's task stack is taken from: the L2's largest internal block was
// 31,732 B with host mode off.
//
// Every function here runs in usb_task. The traffic is bulk only.

#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include "usb_shim.h"
#include "../../src/usb/usb_driver_abi.h"

#define ulog(...) do { if (s_hapi) s_hapi->log(__VA_ARGS__); } while (0)

#define VID_DISPLAYLINK     0x17E9
#define USB_TRANSFER_BULK   2

#define XFER_FS             2048u     // bytes a transfer by default at full speed
#define XFER_HS             8192u     //   and at high speed
#define XFER_MIN            1024u
#define XFER_MAX            16384u
#define SEG_PX              256       // pixels a write or copy command carries at most
#define SEG_WORST           520       // bytes a 256-pixel run-length write takes at most (519), rounded up
#define FLUSH_BYTES         2
#define EDID_MAX            256
#define EDID_PER_TICK       16        // EDID bytes read a pass (one control request each)
#define NOMON_POLL_MS       2000
#define VENDOR_DESC_MAX     256

// ── Video modes (60 Hz: VESA DMT 640x480, CEA-861 720p and 1080p) ───────────
typedef struct {
    uint16_t w, h;
    uint32_t pclk_khz;
    uint16_t hfp, hsw, hbp;
    uint16_t vfp, vsw, vbp;
} VMode;

enum { M640 = 0, M720 = 1, M1080 = 2, NMODES = 3 };

static const VMode k_modes[NMODES] = {
    {  640,  480,  25175,  16,  96,  48, 10, 2, 33 },
    { 1280,  720,  74250, 110,  40, 220,  5, 5, 20 },
    { 1920, 1080, 148500,  88,  44, 148,  4, 5, 36 },
};

static const uint8_t k_std_key[16] = {
    0x57, 0xCD, 0xDC, 0xA7, 0x1C, 0x88, 0x5E, 0x15,
    0x60, 0xFE, 0xC6, 0x97, 0x16, 0x3D, 0x47, 0xF2
};

extern "C" const UsbDriverDesc usbdrv_ops;

// ── State ────────────────────────────────────────────────────────────────────
static const UsbHostApi* s_hapi;

static uint16_t s_vid, s_pid;
static uint8_t  s_if;                  // the vendor interface FF/00/00
static uint8_t  s_ep_out;              // its bulk OUT endpoint (0 = none)
static uint16_t s_mps_out;
static bool     s_have_if;
static bool     s_claimed;

static uint32_t s_max_px;              // the vendor descriptor's pixel limit (0 = not read)
static uint8_t  s_vdesc[VENDOR_DESC_MAX];

static UsbPipe* s_pipe[2];
static uint32_t s_xfer;                // bytes a transfer now
static uint32_t s_xfer_want;           // the conf's, 0 = the default for the bus speed

// EDID and what it lists.
static uint8_t  s_edid[EDID_MAX];
static uint16_t s_edid_len;            // bytes to read: 128, or 256 with an extension
static uint16_t s_edid_off;            // bytes read so far
static bool     s_lists[NMODES];
static char     s_mon_name[14];
static bool     s_nomon_said;          // "no monitor" reported for the current absence
static bool     s_started;             // the start job ran (once a monitor was read)

// Settings (conf).
static int8_t   s_mode_conf = -1;      // -1 = by the rule
static uint8_t  s_copy_order = 1;      // 0 off, 1 destination first, 2 source first
static uint8_t  s_start_job;           // what follows the first mode set

// Commands: the latest one waits here until the transfers in flight end.
static char     s_cmd[128];
static uint32_t s_cmd_seq;
static bool     s_cmd_pending;

// The mode set now (-1 = none).
static int8_t   s_mode = -1;

// The driver's states.
enum { ST_EDID, ST_NOMON, ST_IDLE, ST_RUN, ST_ERR };
static uint8_t  s_state;
static uint32_t s_nomon_at;            // the next monitor poll (ST_NOMON)

// The job the transfers carry (ST_RUN). A clear runs first after a mode set
// or a change of the screen's size; s_next follows it.
enum { JOB_NONE, JOB_CLEAR, JOB_PICTURE, JOB_MIRROR, JOB_SPEED };
static uint8_t  s_job;
static uint8_t  s_next;
static bool     s_need_flush;          // commands went out since the last flush command

// Row jobs (clear, picture, speed): the output row and column next.
static uint16_t s_ry;
static uint16_t s_rx;
static bool     s_copy_test_done;

// Speed run.
static uint32_t s_speed_len_ms;
static uint32_t s_speed_start_ms;
static uint32_t s_speed_end_ms;
static uint32_t s_bytes;               // bytes the transfers carried
static uint32_t s_xfers;

// Mirror: the screen socket, the geometry and the span being sent.
static bool     s_screen_open;
static uint32_t s_gen;
static uint16_t s_sw, s_sh;            // the screen copy's size
static uint8_t  s_scale;               // 0 = the screen does not fit the mode
static uint16_t s_ox, s_oy;            // the picture's top left in the mode
static bool     s_span_on;
static uint16_t s_sy, s_sx0, s_sx1;    // span: row, columns
static uint8_t  s_srow;                // output row within the scale
static uint32_t s_so;                  // output pixel within the span's output row
static uint32_t s_slen;                // the span's output row length

// Scratch: one command's pixels, in memory order (RGB565 high byte first).
static uint16_t s_px[SEG_PX];

static char     s_result[64];

// ── Small helpers ────────────────────────────────────────────────────────────

static void copy_str(char* dst, uint32_t cap, const char* src) {
    uint32_t i = 0;
    for (; i + 1 < cap && src[i]; i++) dst[i] = src[i];
    dst[i] = 0;
}

static void result(const char* text) {
    copy_str(s_result, sizeof(s_result), text);
    ulog("udl: %s", s_result);
    if (s_hapi) s_hapi->publish(&usbdrv_ops, s_result, (uint32_t)strlen(s_result));
}

// A native RGB565 value as the screen copy holds it: high byte first in
// memory.
static inline uint16_t mem565(uint16_t c) { return (uint16_t)((c >> 8) | (c << 8)); }

static uint16_t lfsr16(uint16_t count) {
    uint32_t v = 0xFFFF;
    while (count--) {
        const uint32_t fb = ((v >> 15) ^ (v >> 4) ^ (v >> 2) ^ (v >> 1)) & 1u;
        v = ((v << 1) | fb) & 0xFFFF;
    }
    return (uint16_t)v;
}

static inline uint32_t px_addr(uint16_t x, uint16_t y) {
    return ((uint32_t)y * k_modes[s_mode].w + x) * 2u;
}

static const char* ep_kind(uint8_t t) {
    switch (t) {
        case 0:  return "control";
        case 1:  return "isochronous";
        case 2:  return "bulk";
        default: return "interrupt";
    }
}

// ── Command writers (into a transfer buffer) ─────────────────────────────────

static uint32_t put_reg(uint8_t* b, uint8_t reg, uint8_t val) {
    b[0] = 0xAF; b[1] = 0x20; b[2] = reg; b[3] = val;
    return 4;
}

// A 16-bit register pair, high byte to the lower register.
static uint32_t put_reg16(uint8_t* b, uint8_t reg, uint16_t val) {
    uint32_t n = put_reg(b, reg, (uint8_t)(val >> 8));
    return n + put_reg(b + n, (uint8_t)(reg + 1), (uint8_t)val);
}

static uint32_t put_flush(uint8_t* b) {
    b[0] = 0xAF; b[1] = 0xA0;
    return FLUSH_BYTES;
}

// Run-length 16-bit write of n (1..256) pixels px at byte address addr:
// AF 6B addr(3) count, then raw spans (count, pixels), each ended by a
// repeat byte when its last pixel repeats (the byte = the repeats after it).
static uint32_t put_rle(uint8_t* b, uint32_t addr, const uint16_t* px, int n) {
    uint8_t* o = b;
    *o++ = 0xAF; *o++ = 0x6B;
    *o++ = (uint8_t)(addr >> 16); *o++ = (uint8_t)(addr >> 8); *o++ = (uint8_t)addr;
    *o++ = (uint8_t)n;                          // 256 -> 0
    int raw = 0;                                // first pixel of the open raw span
    int i = 0;
    while (i < n) {
        int run = 1;
        while (i + run < n && px[i + run] == px[i]) run++;
        if (run >= 2) {
            const int cnt = i - raw + 1;        // the raw span ends with the run's first pixel
            *o++ = (uint8_t)cnt;
            memcpy(o, &px[raw], (size_t)cnt * 2);
            o += cnt * 2;
            *o++ = (uint8_t)(run - 1);
            i += run;
            raw = i;
        } else {
            i++;
        }
    }
    if (raw < n) {
        const int cnt = n - raw;
        *o++ = (uint8_t)cnt;                    // 256 -> 0
        memcpy(o, &px[raw], (size_t)cnt * 2);
        o += cnt * 2;
    }
    return (uint32_t)(o - b);
}

// In-memory copy of n (1..256) pixels from src to dst.
static uint32_t put_copy(uint8_t* b, uint32_t dst, uint32_t src, int n) {
    const uint32_t first  = s_copy_order == 2 ? src : dst;
    const uint32_t second = s_copy_order == 2 ? dst : src;
    b[0] = 0xAF; b[1] = 0x6A;
    b[2] = (uint8_t)(first >> 16); b[3] = (uint8_t)(first >> 8); b[4] = (uint8_t)first;
    b[5] = (uint8_t)n;                          // 256 -> 0
    b[6] = (uint8_t)(second >> 16); b[7] = (uint8_t)(second >> 8); b[8] = (uint8_t)second;
    return 9;
}

// ── Transfers ────────────────────────────────────────────────────────────────

static void pipes_close(void) {
    for (int i = 0; i < 2; i++) {
        if (s_pipe[i]) s_hapi->pipe_close(s_pipe[i]);
        s_pipe[i] = 0;
    }
}

static bool pipes_open(uint32_t bytes) {
    pipes_close();
    for (int i = 0; i < 2; i++) {
        s_pipe[i] = s_hapi->pipe_open(s_ep_out, s_mps_out, bytes);
        if (!s_pipe[i]) {
            ulog("udl: no transfer buffer of %u bytes", (unsigned)bytes);
            pipes_close();
            return false;
        }
    }
    s_xfer = bytes;
    return true;
}

static bool pipes_idle(void) {
    for (int i = 0; i < 2; i++)
        if (s_pipe[i] && s_hapi->pipe_in_flight(s_pipe[i])) return false;
    return true;
}

// A synchronous transfer of the first pipe's buffer (mode set, blank).
static bool send_now(uint32_t len) {
    if (!s_pipe[0]) return false;
    const UsbXferResult r = s_hapi->pipe_xfer(s_pipe[0], len, 1000);
    if (r != USB_XFER_OK) ulog("udl: transfer failed (%d)", (int)r);
    return r == USB_XFER_OK;
}

// ── EDID ─────────────────────────────────────────────────────────────────────

static bool edid_byte(uint16_t off, uint8_t* out) {
    uint8_t rx[2] = { 0, 0 };
    if (!s_hapi->control(0xC0, 0x02, (uint16_t)(off << 8), 0xA1, rx, 2)) return false;
    *out = rx[1];
    return true;
}

static bool lists_mode(int m) {
    const VMode* v = &k_modes[m];
    return s_lists[m] && (s_max_px == 0 || (uint32_t)v->w * v->h <= s_max_px);
}

// An 18-byte detailed timing descriptor: one of the three modes, near 60 Hz.
static void edid_dtd(const uint8_t* d) {
    const uint32_t pclk = (uint32_t)(d[0] | (d[1] << 8)) * 10u;   // kHz
    if (!pclk) return;
    const uint32_t ha = d[2] | ((uint32_t)(d[4] & 0xF0) << 4);
    const uint32_t hb = d[3] | ((uint32_t)(d[4] & 0x0F) << 8);
    const uint32_t va = d[5] | ((uint32_t)(d[7] & 0xF0) << 4);
    const uint32_t vb = d[6] | ((uint32_t)(d[7] & 0x0F) << 8);
    const uint32_t tot = (ha + hb) * (va + vb);
    if (!tot) return;
    const uint32_t hz = pclk * 1000u / tot;
    if (hz < 59 || hz > 61) return;
    for (int m = 0; m < NMODES; m++)
        if (k_modes[m].w == ha && k_modes[m].h == va) s_lists[m] = true;
}

static void edid_parse(void) {
    const uint8_t* e = s_edid;
    memset(s_lists, 0, sizeof(s_lists));
    s_mon_name[0] = 0;
    if (e[35] & 0x20) s_lists[M640] = true;                       // established 640x480@60
    for (int i = 0; i < 8; i++) {                                  // standard timings
        const uint8_t a = e[38 + i * 2], b = e[39 + i * 2];
        if (a == 0x01 && b == 0x01) continue;
        const uint32_t hres = ((uint32_t)a + 31u) * 8u;
        const uint8_t  asp  = b >> 6;
        const uint32_t hz   = (uint32_t)(b & 0x3F) + 60u;
        uint32_t vres = 0;
        if (asp == 1) vres = hres * 3 / 4;
        else if (asp == 3) vres = hres * 9 / 16;
        if (hz != 60) continue;
        for (int m = 0; m < NMODES; m++)
            if (k_modes[m].w == hres && k_modes[m].h == vres) s_lists[m] = true;
    }
    for (int i = 0; i < 4; i++) {                                  // the four 18-byte blocks
        const uint8_t* d = e + 54 + i * 18;
        if (d[0] || d[1]) { edid_dtd(d); continue; }
        if (d[3] == 0xFC) {                                        // monitor name
            int k = 0;
            for (; k < 13 && d[5 + k] != 0x0A; k++) s_mon_name[k] = (char)d[5 + k];
            s_mon_name[k] = 0;
        }
    }
    if (s_edid_len < 256 || e[128] != 0x02) return;                // CEA-861 extension
    const uint8_t* c = e + 128;
    const uint8_t dtd_at = c[2];
    for (uint8_t p = 4; p < dtd_at && p < 127;) {                  // data blocks
        const uint8_t tag = c[p] >> 5, len = c[p] & 0x1F;
        if (tag == 2) {                                            // video data block
            for (uint8_t k = 1; k <= len && p + k < 127; k++) {
                const uint8_t vic = c[p + k] & 0x7F;
                if (vic == 1)  s_lists[M640]  = true;
                if (vic == 4)  s_lists[M720]  = true;
                if (vic == 16) s_lists[M1080] = true;
            }
        }
        p = (uint8_t)(p + 1 + len);
    }
    if (dtd_at >= 4) {
        for (uint16_t p = dtd_at; p + 18 <= 127; p += 18) {
            if (!c[p] && !c[p + 1]) break;
            edid_dtd(c + p);
        }
    }
}

// edid.bin in the driver's own folder, on the drive it is installed on.
static void edid_save(void) {
    if (!s_hapi->file_create(&usbdrv_ops, "edid.bin")) {
        ulog("udl: EDID not saved (the driver's folder took no file)");
        return;
    }
    s_hapi->file_write(&usbdrv_ops, s_edid, s_edid_len);
    s_hapi->file_close(&usbdrv_ops);
    ulog("udl: EDID saved to edid.bin in the driver's folder (%u bytes)", (unsigned)s_edid_len);
}

static void edid_restart(void) {
    s_edid_off = 0;
    s_edid_len = 128;
    s_state = ST_EDID;
}

static void no_monitor(void) {
    if (!s_nomon_said) result("no monitor (EDID empty or unreadable)");
    s_nomon_said = true;
    s_state = ST_NOMON;
    s_nomon_at = s_hapi->ticks_ms() + NOMON_POLL_MS;
}

// One pass: a few EDID bytes. Once the first 8 are in, all zero = no
// monitor; once all are in, they are parsed and saved.
static void edid_tick(void) {
    for (int k = 0; k < EDID_PER_TICK && s_edid_off < s_edid_len; k++) {
        if (!edid_byte(s_edid_off, &s_edid[s_edid_off])) {
            ulog("udl: EDID read failed at byte %u", (unsigned)s_edid_off);
            no_monitor();
            return;
        }
        s_edid_off++;
        if (s_edid_off == 8) {
            bool zero = true;
            for (int i = 0; i < 8; i++) if (s_edid[i]) zero = false;
            if (zero) { no_monitor(); return; }
        }
        if (s_edid_off == 128 && s_edid[126] > 0) s_edid_len = 256;
    }
    if (s_edid_off < s_edid_len) return;

    s_nomon_said = false;
    static const uint8_t hdr[8] = { 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00 };
    if (memcmp(s_edid, hdr, 8) != 0)
        ulog("udl: EDID starts %02X %02X %02X %02X %02X %02X %02X %02X, not the EDID header",
             s_edid[0], s_edid[1], s_edid[2], s_edid[3], s_edid[4], s_edid[5], s_edid[6], s_edid[7]);
    edid_parse();
    const uint16_t mfg = (uint16_t)((s_edid[8] << 8) | s_edid[9]);
    ulog("udl: monitor %c%c%c %04X \"%s\", EDID %u bytes",
         '@' + ((mfg >> 10) & 0x1F), '@' + ((mfg >> 5) & 0x1F), '@' + (mfg & 0x1F),
         (unsigned)(s_edid[10] | (s_edid[11] << 8)), s_mon_name, (unsigned)s_edid_len);
    ulog("udl: lists 640x480 %s, 1280x720 %s, 1920x1080 %s",
         s_lists[M640] ? "yes" : "no", s_lists[M720] ? "yes" : "no", s_lists[M1080] ? "yes" : "no");
    edid_save();
    s_state = ST_IDLE;
}

// ── Row jobs: clear, test picture, speed run ─────────────────────────────────

static uint16_t picture_px(uint16_t x, uint16_t y) {
    const uint16_t w = k_modes[s_mode].w, h = k_modes[s_mode].h;
    const uint16_t white = 0xFFFF, black = 0x0000;
    if (x == 0 || y == 0 || x == w - 1 || y == h - 1) return white;     // the frame
    if (x == (uint16_t)((uint32_t)y * (w - 1) / (h - 1))) return white; // the diagonal
    const int band = (int)((uint32_t)y * 16 / h);
    if (band < 4) {                                                       // eight bars
        static const uint16_t bars[8] = {
            0xFFFF, 0xFFE0, 0x07FF, 0x07E0, 0xF81F, 0xF800, 0x001F, 0x0000
        };
        return bars[(uint32_t)x * 8 / w];
    }
    if (band < 5) return 0x8410;                                         // one long run
    if (band < 6) return (uint16_t)(((uint32_t)x * 32 / w) << 11);       // red ramp
    if (band < 7) return (uint16_t)(((uint32_t)x * 64 / w) << 5);        // green ramp
    if (band < 8) return (uint16_t)((uint32_t)x * 32 / w);               // blue ramp
    if (band < 10) return (x & 1) ? white : black;                       // worst case
    if (band < 14) {                                                      // copy test, left block
        const uint16_t bx = w / 8;
        if (x >= bx && x < bx + 64) return (((x - bx) / 8 + y / 8) & 1) ? 0xFFE0 : 0x001F;
    }
    return black;
}

static uint16_t speed_px(uint16_t x, uint16_t y) {
    return ((x + y) & 1) ? 0xFFFF : 0x0000;
}

// The row job's next command(s); false when the job has nothing left.
static bool row_job_step(uint8_t* b, uint32_t* used) {
    const VMode* v = &k_modes[s_mode];
    if (s_ry >= v->h) {
        if (s_job == JOB_SPEED && s_hapi->ticks_ms() < s_speed_end_ms) {
            s_ry = 0;
            s_rx = 0;
        } else if (s_job == JOB_PICTURE && s_copy_order && !s_copy_test_done) {
            // The copy test's right block, copied row by row from the left
            // one; s_rx counts the rows done.
            const uint16_t y0 = (uint16_t)(v->h * 10 / 16), y1 = (uint16_t)(v->h * 14 / 16);
            for (uint16_t y = (uint16_t)(y0 + s_rx); y < y1; y++) {
                if (*used + 9 + FLUSH_BYTES > s_xfer) return true;   // the rest next transfer
                *used += put_copy(b + *used, px_addr((uint16_t)(v->w / 2), y),
                                  px_addr((uint16_t)(v->w / 8), y), 64);
                s_rx++;
                s_need_flush = true;
            }
            s_copy_test_done = true;
            return false;
        } else {
            return false;
        }
    }
    const uint16_t n = (uint16_t)((v->w - s_rx) < SEG_PX ? (v->w - s_rx) : SEG_PX);
    for (uint16_t i = 0; i < n; i++) {
        const uint16_t x = (uint16_t)(s_rx + i);
        uint16_t c = 0;
        if (s_job == JOB_PICTURE)    c = picture_px(x, s_ry);
        else if (s_job == JOB_SPEED) c = speed_px(x, s_ry);
        s_px[i] = mem565(c);
    }
    *used += put_rle(b + *used, px_addr(s_rx, s_ry), s_px, n);
    s_need_flush = true;
    s_rx = (uint16_t)(s_rx + n);
    if (s_rx >= v->w) { s_rx = 0; s_ry++; }
    return true;
}

// ── Mirror ───────────────────────────────────────────────────────────────────

// The screen copy's size again: scale and place it in the mode.
static void mirror_geometry(void) {
    uint16_t w = 0, h = 0;
    uint32_t gen = 0;
    s_span_on = false;
    if (!s_hapi->screen_info(&w, &h, &gen)) return;
    s_gen = gen;
    s_sw = w; s_sh = h;
    const VMode* v = &k_modes[s_mode];
    const uint16_t sx = w ? (uint16_t)(v->w / w) : 0;
    const uint16_t sy = h ? (uint16_t)(v->h / h) : 0;
    s_scale = (uint8_t)(sx < sy ? sx : sy);
    if (s_scale == 0) {
        ulog("udl: the screen (%ux%u) does not fit %ux%u", w, h, v->w, v->h);
        s_ox = s_oy = 0;
    } else {
        s_ox = (uint16_t)((v->w - w * s_scale) / 2);
        s_oy = (uint16_t)((v->h - h * s_scale) / 2);
        ulog("udl: screen %ux%u at %ux, at %u,%u of %ux%u", w, h, s_scale, s_ox, s_oy, v->w, v->h);
    }
}

// Start sending span (y, x0..x1) of the current geometry.
static void span_begin(uint16_t y, uint16_t x0, uint16_t x1) {
    if (!s_scale || y >= s_sh || x0 > x1 || x1 >= s_sw) return;
    s_sy = y; s_sx0 = x0; s_sx1 = x1;
    s_srow = 0;
    s_so = 0;
    s_slen = (uint32_t)(x1 - x0 + 1) * s_scale;
    s_span_on = true;
}

// The mirror's next command; false when nothing is pending.
static bool mirror_step(uint8_t* b, uint32_t* used) {
    while (!s_span_on) {
        uint16_t y, x0, x1;
        uint32_t gen;
        if (!s_hapi->screen_take(&y, &x0, &x1, &gen)) return false;
        if (gen != s_gen) {
            // A new size or a new whole picture: the output is cleared, then
            // every row (all marked by the copy) goes out at the new place,
            // starting with the one just taken.
            mirror_geometry();
            span_begin(y, x0, x1);
            s_job = JOB_CLEAR; s_next = JOB_MIRROR;
            s_ry = 0; s_rx = 0;
            return true;
        }
        span_begin(y, x0, x1);
    }
    const uint16_t oy0 = (uint16_t)(s_oy + s_sy * s_scale);
    const uint16_t ox  = (uint16_t)(s_ox + s_sx0 * s_scale + s_so);
    const uint32_t left = s_slen - s_so;
    const int n = (int)(left < SEG_PX ? left : SEG_PX);
    if (s_srow == 0 || !s_copy_order) {
        const uint16_t* row = s_hapi->screen_row(s_sy);
        if (!row) { s_span_on = false; return true; }
        uint32_t sc = s_sx0 + s_so / s_scale;
        int rep = s_scale - (int)(s_so % s_scale);
        for (int i = 0; i < n; i++) {
            s_px[i] = row[sc];
            if (--rep == 0) { sc++; rep = s_scale; }
        }
        *used += put_rle(b + *used, px_addr(ox, (uint16_t)(oy0 + s_srow)), s_px, n);
    } else {
        *used += put_copy(b + *used, px_addr(ox, (uint16_t)(oy0 + s_srow)), px_addr(ox, oy0), n);
    }
    s_need_flush = true;
    s_so += (uint32_t)n;
    if (s_so >= s_slen) {
        s_so = 0;
        if (++s_srow >= s_scale) s_span_on = false;
    }
    return true;
}

// ── The producer: one transfer's worth of commands ───────────────────────────

static void job_done(void) {
    if (s_job == JOB_CLEAR) {
        s_job = s_next;
        s_next = JOB_NONE;
        s_ry = 0; s_rx = 0;
        s_copy_test_done = false;
        if (s_job == JOB_SPEED) {
            s_speed_start_ms = s_hapi->ticks_ms();
            s_speed_end_ms = s_speed_start_ms + s_speed_len_ms;
            s_bytes = 0;
            s_xfers = 0;
        }
        return;
    }
    if (s_job == JOB_PICTURE) result("test picture sent");
    if (s_job == JOB_SPEED) {
        const uint32_t ms = s_hapi->ticks_ms() - s_speed_start_ms;
        const uint32_t bps = ms ? (s_bytes / ms) * 1000u + ((s_bytes % ms) * 1000u) / ms : 0;
        char t[64];
        snprintf(t, sizeof(t), "speed %u B/xfer: %lu B in %lu ms = %lu B/s",
                 (unsigned)s_xfer, (unsigned long)s_bytes, (unsigned long)ms, (unsigned long)bps);
        result(t);
    }
    s_job = JOB_NONE;
}

static uint32_t produce(uint8_t* b) {
    uint32_t used = 0;
    while (s_job != JOB_NONE && used + SEG_WORST + FLUSH_BYTES <= s_xfer) {
        const bool mirror = s_job == JOB_MIRROR;
        const bool more = mirror ? mirror_step(b, &used) : row_job_step(b, &used);
        if (!more) {
            if (mirror) break;                   // waits for the next change
            job_done();
        }
    }
    // The chip may hold the last command until more data comes: a flush at
    // the end of a transfer that ends a burst.
    if (s_need_flush && used + FLUSH_BYTES <= s_xfer && !s_span_on) {
        used += put_flush(b + used);
        s_need_flush = false;
    }
    return used;
}

static void xfer_cb(UsbPipe* p, UsbXferResult res, uint32_t actual, void* ctx);

static void kick(void) {
    if (s_state != ST_RUN || s_cmd_pending) return;
    for (int i = 0; i < 2; i++) {
        if (!s_pipe[i] || s_hapi->pipe_in_flight(s_pipe[i])) continue;
        const uint32_t n = produce(s_hapi->pipe_buf(s_pipe[i]));
        if (!n) break;
        if (!s_hapi->pipe_submit(s_pipe[i], n, &xfer_cb, 0)) {
            result("transfer submit failed");
            s_state = ST_ERR;
            return;
        }
    }
}

static void xfer_cb(UsbPipe* p, UsbXferResult res, uint32_t actual, void* ctx) {
    (void)p; (void)ctx;
    if (res != USB_XFER_OK) {
        if (res != USB_XFER_CANCELED && res != USB_XFER_NO_DEVICE) {
            char t[40];
            snprintf(t, sizeof(t), "transfer error %d", (int)res);
            result(t);
        }
        s_state = ST_ERR;
        return;
    }
    s_bytes += actual;
    s_xfers++;
    kick();
}

// ── Modes ────────────────────────────────────────────────────────────────────

// The mode by the rule: the setting, else the largest the monitor lists that
// the chip allows and the screen fits in.
static int pick_mode(void) {
    if (s_mode_conf >= 0) return s_mode_conf;
    uint16_t w = 0, h = 0;
    uint32_t gen = 0;
    const bool screen = s_screen_open && s_hapi->screen_info(&w, &h, &gen);
    for (int m = NMODES - 1; m >= 0; m--) {
        if (!lists_mode(m)) continue;
        if (screen && (w > k_modes[m].w || h > k_modes[m].h)) continue;
        return m;
    }
    return -1;
}

static bool mode_set(int m) {
    if (m < 0 || m >= NMODES || !s_pipe[0]) return false;
    const VMode* v = &k_modes[m];
    const uint16_t htotal = (uint16_t)(v->w + v->hfp + v->hsw + v->hbp);
    const uint16_t vtotal = (uint16_t)(v->h + v->vfp + v->vsw + v->vbp);
    const uint32_t base8  = (uint32_t)v->w * v->h * 2u;
    const uint16_t pclk   = (uint16_t)(v->pclk_khz / 5u);
    uint8_t* b = s_hapi->pipe_buf(s_pipe[0]);
    uint32_t n = 0;
    n += put_reg(b + n, 0xFF, 0x00);                                // lock
    n += put_reg(b + n, 0x00, 0x00);                                // 16 bits a pixel
    n += put_reg(b + n, 0x20, 0x00);                                // the 16-bit picture at 0
    n += put_reg(b + n, 0x21, 0x00);
    n += put_reg(b + n, 0x22, 0x00);
    n += put_reg(b + n, 0x26, (uint8_t)(base8 >> 16));              // the 8-bit plane after it
    n += put_reg(b + n, 0x27, (uint8_t)(base8 >> 8));
    n += put_reg(b + n, 0x28, (uint8_t)base8);
    n += put_reg16(b + n, 0x01, lfsr16((uint16_t)(v->hsw + v->hbp)));
    n += put_reg16(b + n, 0x03, lfsr16((uint16_t)(v->hsw + v->hbp + v->w)));
    n += put_reg16(b + n, 0x05, lfsr16((uint16_t)(v->vsw + v->vbp)));
    n += put_reg16(b + n, 0x07, lfsr16((uint16_t)(v->vsw + v->vbp + v->h)));
    n += put_reg16(b + n, 0x09, lfsr16((uint16_t)(htotal - 1)));
    n += put_reg16(b + n, 0x0B, lfsr16(1));
    n += put_reg16(b + n, 0x0D, lfsr16((uint16_t)(v->hsw + 1)));
    n += put_reg16(b + n, 0x0F, v->w);
    n += put_reg16(b + n, 0x11, lfsr16(vtotal));
    n += put_reg16(b + n, 0x13, lfsr16(0));
    n += put_reg16(b + n, 0x15, lfsr16(v->vsw));
    n += put_reg16(b + n, 0x17, v->h);
    n += put_reg(b + n, 0x1B, (uint8_t)pclk);                       // pixel clock / 5 kHz, low byte first
    n += put_reg(b + n, 0x1C, (uint8_t)(pclk >> 8));
    n += put_reg(b + n, 0x1F, 0x00);                                // output on
    n += put_reg(b + n, 0xFF, 0xFF);                                // apply
    n += put_flush(b + n);
    if (!send_now(n)) {
        result("mode set failed");
        s_state = ST_ERR;
        return false;
    }
    s_mode = (int8_t)m;
    char t[40];
    snprintf(t, sizeof(t), "mode %ux%u@60", v->w, v->h);
    result(t);
    return true;
}

static void blank(void) {
    if (!s_pipe[0]) return;
    uint8_t* b = s_hapi->pipe_buf(s_pipe[0]);
    uint32_t n = 0;
    n += put_reg(b + n, 0xFF, 0x00);
    n += put_reg(b + n, 0x1F, 0x07);                                // powered down
    n += put_reg(b + n, 0xFF, 0xFF);
    n += put_flush(b + n);
    send_now(n);
    s_mode = -1;                                                    // a mode set brings it back
}

static bool screen_on(void) {
    if (s_screen_open) return true;
    s_screen_open = s_hapi->screen_open();
    if (!s_screen_open) result("no screen copy (the USB log says why)");
    return s_screen_open;
}

static void screen_off(void) {
    if (s_screen_open) s_hapi->screen_close();
    s_screen_open = false;
    s_span_on = false;
}

// Transfers idle. Mode m (the current one when m < 0 and one is set, else
// by the rule), a clear, then job `next`. The mirror opens its reader anew:
// an open marks every row for it, and the clear has blanked the output.
static void run(int m, uint8_t next) {
    screen_off();
    if (next == JOB_MIRROR && !screen_on()) {
        s_state = ST_IDLE;
        return;
    }
    if (m < 0) m = s_mode >= 0 ? s_mode : pick_mode();
    if (m < 0) {
        result("no mode: the monitor lists none of 640x480, 1280x720, 1920x1080 that fits");
        s_state = ST_IDLE;
        return;
    }
    if (m != s_mode && !mode_set(m)) return;
    if (next == JOB_MIRROR) mirror_geometry();
    s_job = JOB_CLEAR;
    s_next = next;
    s_ry = 0; s_rx = 0;
    s_state = ST_RUN;
    kick();
}

// ── Settings and commands ────────────────────────────────────────────────────

static int mode_by_name(const char* s) {
    if (strncmp(s, "640", 3) == 0)  return M640;
    if (strncmp(s, "720", 3) == 0)  return M720;
    if (strncmp(s, "1080", 4) == 0) return M1080;
    return -1;
}

static uint8_t copy_by_name(const char* s) {
    if (strncmp(s, "off", 3) == 0) return 0;
    if (strncmp(s, "src", 3) == 0) return 2;
    return 1;
}

static uint32_t parse_u32(const char* s) {
    uint32_t v = 0;
    while (*s == ' ') s++;
    while (*s >= '0' && *s <= '9') v = v * 10u + (uint32_t)(*s++ - '0');
    return v;
}

static void read_conf(void) {
    uint32_t len = 0;
    const uint8_t* c = s_hapi->config(&usbdrv_ops, &len);
    if (!c || !len) return;
    char line[48];
    uint32_t i = 0;
    while (i < len) {
        uint32_t k = 0;
        while (i < len && c[i] != '\n' && c[i] != '\r' && k < sizeof(line) - 1) line[k++] = (char)c[i++];
        while (i < len && c[i] != '\n' && c[i] != '\r') i++;          // the rest of a long line
        while (i < len && (c[i] == '\n' || c[i] == '\r')) i++;
        line[k] = 0;
        if (strncmp(line, "mode=", 5) == 0) s_mode_conf = (int8_t)mode_by_name(line + 5);
        if (strncmp(line, "copy=", 5) == 0) s_copy_order = copy_by_name(line + 5);
        if (strncmp(line, "xfer=", 5) == 0) {
            const uint32_t x = parse_u32(line + 5);
            if (x >= XFER_MIN && x <= XFER_MAX) s_xfer_want = x;
        }
        if (strncmp(line, "start=", 6) == 0) {
            if (strncmp(line + 6, "picture", 7) == 0) s_start_job = JOB_PICTURE;
            else if (strncmp(line + 6, "idle", 4) == 0) s_start_job = JOB_NONE;
            else s_start_job = JOB_MIRROR;
        }
    }
}

// A command, with the transfers idle.
static void command(const char* c) {
    ulog("udl: command \"%s\"", c);
    if (strcmp(c, "mirror") == 0)  { run(-1, JOB_MIRROR); return; }
    if (strcmp(c, "picture") == 0) { run(-1, JOB_PICTURE); return; }
    if (strncmp(c, "mode ", 5) == 0) {
        const int m = mode_by_name(c + 5);
        if (m < 0) { result("mode: 640, 720 or 1080"); return; }
        const uint8_t next = s_screen_open ? JOB_MIRROR : JOB_PICTURE;
        s_mode = -1;                                  // set it again
        run(m, next);
        return;
    }
    if (strncmp(c, "copy ", 5) == 0) {
        s_copy_order = copy_by_name(c + 5);
        run(-1, s_screen_open ? JOB_MIRROR : JOB_PICTURE);
        return;
    }
    if (strncmp(c, "speed ", 6) == 0) {
        const char* p = c + 6;
        const uint32_t bytes = parse_u32(p);
        while (*p == ' ') p++;
        while (*p && *p != ' ') p++;
        const uint32_t secs = parse_u32(p);
        if (bytes < XFER_MIN || bytes > XFER_MAX || secs == 0 || secs > 60) {
            result("speed <1024..16384 bytes> <1..60 s>");
            return;
        }
        if (bytes != s_xfer && !pipes_open(bytes)) {
            result("speed: no transfer buffers of that size");
            pipes_open(s_xfer_want);
            return;
        }
        s_speed_len_ms = secs * 1000u;
        run(-1, JOB_SPEED);
        return;
    }
    if (strcmp(c, "blank") == 0) {
        screen_off();
        blank();
        s_state = ST_IDLE;
        result("blanked");
        return;
    }
    if (strcmp(c, "edid") == 0) {
        screen_off();
        edid_restart();
        return;
    }
    result("commands: mirror, picture, mode N, copy dst|src|off, speed B S, blank, edid");
}

// ── The driver ───────────────────────────────────────────────────────────────

static bool udl_probe(const UsbHostApi* api) {
    s_hapi = api;
    s_have_if = false;
    s_ep_out = 0;
    s_mps_out = 0;
    s_claimed = false;
    s_pipe[0] = s_pipe[1] = 0;
    s_xfer = 0;
    s_xfer_want = 0;
    s_max_px = 0;
    s_edid_len = 128; s_edid_off = 0;
    memset(s_lists, 0, sizeof(s_lists));
    s_mon_name[0] = 0;
    s_nomon_said = false;
    s_started = false;
    s_mode_conf = -1;
    s_copy_order = 1;
    s_start_job = JOB_MIRROR;
    s_cmd_pending = false;
    s_mode = -1;
    s_state = ST_EDID;
    s_job = JOB_NONE; s_next = JOB_NONE;
    s_need_flush = false;
    s_screen_open = false;
    s_span_on = false;
    s_result[0] = 0;

    const usb_device_desc_t* dd  = (const usb_device_desc_t*)api->device_desc();
    const usb_config_desc_t* cfg = (const usb_config_desc_t*)api->config_desc();
    if (!dd || !cfg || dd->idVendor != VID_DISPLAYLINK) return false;
    s_vid = dd->idVendor;
    s_pid = dd->idProduct;

    bool in_vendor = false;
    const usb_standard_desc_t* d = (const usb_standard_desc_t*)cfg;
    int offset = 0;
    while ((d = usb_parse_next_descriptor(d, cfg->wTotalLength, &offset)) != 0) {
        if (d->bDescriptorType == USB_B_DESCRIPTOR_TYPE_INTERFACE && d->bLength >= 9) {
            const usb_intf_desc_t* i = (const usb_intf_desc_t*)d;
            in_vendor = !s_have_if && i->bAlternateSetting == 0 && i->bInterfaceClass == 0xFF &&
                        i->bInterfaceSubClass == 0x00 && i->bInterfaceProtocol == 0x00;
            if (in_vendor) {
                s_have_if = true;
                s_if = i->bInterfaceNumber;
                api->log("udl: VID %04X PID %04X bcd %04X, IF%u FF/00/00, %u endpoints",
                         s_vid, s_pid, dd->bcdDevice, i->bInterfaceNumber, i->bNumEndpoints);
            }
            continue;
        }
        if (in_vendor && d->bDescriptorType == USB_B_DESCRIPTOR_TYPE_ENDPOINT && d->bLength >= 7) {
            const usb_ep_desc_t* e = (const usb_ep_desc_t*)d;
            const uint8_t t = USB_EP_DESC_GET_XFERTYPE(e);
            api->log("udl: ep %02X %s, %u-byte packets, interval %u", e->bEndpointAddress,
                     ep_kind(t), (unsigned)USB_EP_DESC_GET_MPS(e), e->bInterval);
            if (!s_ep_out && t == USB_TRANSFER_BULK && !USB_EP_DESC_GET_EP_DIR(e)) {
                s_ep_out  = e->bEndpointAddress;
                s_mps_out = (uint16_t)USB_EP_DESC_GET_MPS(e);
            }
        }
    }
    if (!s_have_if || !s_ep_out) {
        api->log("udl: VID %04X PID %04X: no vendor interface with a bulk OUT endpoint", s_vid, s_pid);
        return false;
    }
    api->log(">>> Display adapter detected (DisplayLink %04X) - driver starting.", s_pid);
    return true;
}

// The vendor descriptor (type 0x5F): records of key (16 bits, low byte
// first), length, value from byte 5; key 0x0200 = the most pixels a mode may
// have (32 bits, low byte first).
static void vendor_desc(void) {
    memset(s_vdesc, 0, sizeof(s_vdesc));
    if (!s_hapi->control(0x80, 0x06, 0x5F00, 0, s_vdesc, VENDOR_DESC_MAX)) {
        ulog("udl: no vendor descriptor (0x5F)");
        return;
    }
    const uint8_t total = s_vdesc[0];
    ulog("udl: vendor descriptor %u bytes: %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X",
         total, s_vdesc[0], s_vdesc[1], s_vdesc[2], s_vdesc[3], s_vdesc[4], s_vdesc[5],
         s_vdesc[6], s_vdesc[7], s_vdesc[8], s_vdesc[9], s_vdesc[10], s_vdesc[11]);
    if (total < 5 || s_vdesc[1] != 0x5F) return;
    for (uint32_t p = 5; p + 3 <= total;) {
        const uint16_t key = (uint16_t)(s_vdesc[p] | (s_vdesc[p + 1] << 8));
        const uint8_t  len = s_vdesc[p + 2];
        if (p + 3 + len > total) break;
        if (key == 0x0200 && len == 4)
            s_max_px = (uint32_t)s_vdesc[p + 3] | ((uint32_t)s_vdesc[p + 4] << 8) |
                       ((uint32_t)s_vdesc[p + 5] << 16) | ((uint32_t)s_vdesc[p + 6] << 24);
        p += 3u + len;
    }
    // Pico_USB_Disp's nominal areas: DL-195 2359296, DL-165 2073600,
    // DL-160 1920000, DL-120 1470000, DL-125 1310720, DL-115 614400.
    ulog("udl: largest mode %lu pixels", (unsigned long)s_max_px);
}

static bool udl_start(const UsbHostApi* api) {
    read_conf();
    if (!api->claim_interface(s_if, 0)) {
        api->log("udl: claim IF%u failed", s_if);
        return false;
    }
    s_claimed = true;
    if (!s_xfer_want) s_xfer_want = s_mps_out <= 64 ? XFER_FS : XFER_HS;   // 64-byte packets: full speed
    if (!pipes_open(s_xfer_want)) {
        api->release_interface(s_if);
        s_claimed = false;
        return false;
    }
    vendor_desc();
    if (!api->control(0x40, 0x12, 0, 0, (uint8_t*)k_std_key, sizeof(k_std_key)))
        api->log("udl: channel select failed");
    // A command written before this start is not this run's.
    api->command(&usbdrv_ops, 0, 0, &s_cmd_seq);
    edid_restart();
    api->log("udl: ready, %u-byte transfers, copy order %u", (unsigned)s_xfer, s_copy_order);
    return true;
}

static void udl_stop(const UsbHostApi* api, bool dev_present) {
    screen_off();
    s_job = JOB_NONE;
    if (dev_present && s_pipe[0] && pipes_idle()) blank();
    pipes_close();
    if (s_claimed) api->release_interface(s_if);
    s_claimed = false;
    s_state = ST_IDLE;
}

static void udl_tick(const UsbHostApi* api) {
    // A new command: the job stops, the command waits for the transfers.
    uint32_t seq = 0;
    const uint32_t n = api->command(&usbdrv_ops, (uint8_t*)s_cmd, sizeof(s_cmd) - 1, &seq);
    if (seq != s_cmd_seq) {
        s_cmd_seq = seq;
        if (n) {
            uint32_t k = n;
            while (k && (s_cmd[k - 1] == '\n' || s_cmd[k - 1] == '\r' || s_cmd[k - 1] == ' ')) k--;
            s_cmd[k] = 0;
            s_cmd_pending = k > 0;
            s_job = JOB_NONE;
            s_span_on = false;
        }
    }
    if (s_cmd_pending && pipes_idle() && s_state != ST_EDID) {
        s_cmd_pending = false;
        command(s_cmd);
    }
    // A speed run's transfer size stays only for the run.
    if (!s_cmd_pending && s_job == JOB_NONE && s_xfer != s_xfer_want && pipes_idle())
        pipes_open(s_xfer_want);

    switch (s_state) {
        case ST_EDID:
            edid_tick();
            if (s_state == ST_IDLE && !s_started) {
                s_started = true;
                if (s_start_job != JOB_NONE) run(-1, s_start_job);
            }
            break;
        case ST_NOMON:
            if ((int32_t)(api->ticks_ms() - s_nomon_at) >= 0) edid_restart();
            break;
        case ST_RUN:
            kick();
            break;
        default:
            break;
    }
}

static void udl_status(char* out, uint32_t n) {
    if (!n) return;
    if (s_mode >= 0) snprintf(out, n, "%ux%u", k_modes[s_mode].w, k_modes[s_mode].h);
    else if (s_state == ST_NOMON) snprintf(out, n, "%s", "no monitor");
    else out[0] = 0;
}

extern "C" const UsbDriverDesc usbdrv_ops = {
    USB_DRIVER_ABI_POINTER,              // calls the screen socket
    "udl",
    &udl_probe,
    0,                                    // want: whenever probed
    &udl_start,
    &udl_stop,
    0, 0, 0,                              // busy, park, resume
    &udl_tick,
    &udl_status,
};
