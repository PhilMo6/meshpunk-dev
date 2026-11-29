// Dynamic USB driver: USB Audio Class 1.0 microphones, match 01/02/*.
//
// Serves the firmware's microphone socket (src/usb/usb_driver_abi.h): the
// microphone's stream of 16-bit PCM, handed over as 16 kHz mono
// (USB_MIC_RATE_HZ), one stream at a time. Written from the USB Device
// Class Definition for Audio Devices 1.0 and its Audio Data Formats 1.0
// (USB-IF): the AudioControl and AudioStreaming descriptors, the Type I
// format descriptor, the Feature Unit's mute and volume requests and the
// endpoint's sampling-frequency request.
//
// The stream: an AudioStreaming alternate setting with an isochronous IN
// endpoint, PCM in 2-byte subframes, 1 or 2 channels, at 16 kHz (handed over
// as it comes), 48 kHz or 32 kHz (low-pass filtered and decimated by 3 or 2
// with the taps in fir_tables.h, which gen_fir.py writes and checks). Two
// channels are averaged into one.
//
// Every function here runs in usb_task: the registry hooks, the transfer
// callbacks, and the socket's open(), close() and set_gain(), which the
// core calls there.
//
// Flash-write guard: the stream has isochronous transfers in flight all the
// time, so the driver provides busy/park/resume and submits none while a
// guarded write is pending, as the webcam driver does. The audio of the
// transfers that complete meanwhile is kept. Once none is in flight the
// stream has stopped; when the transfers go out again, the time it was
// stopped goes to the socket as a gap (mic_gap), which the capture engine
// fills with silence.

#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include "usb_shim.h"
#include "../../src/usb/usb_driver_abi.h"
#include "fir_tables.h"

#define ulog(...) do { if (s_hapi) s_hapi->log(__VA_ARGS__); } while (0)

// USB Audio 1.0: interface subclasses, class-specific descriptor types and
// subtypes (appendix A), the format tag, the requests and the control
// selectors.
#define UAC_SC_AUDIOCONTROL     0x01
#define UAC_SC_AUDIOSTREAMING   0x02
#define UAC_IP_VERSION_2        0x20     // bInterfaceProtocol of a USB Audio 2.0 function
#define UAC_CS_INTERFACE        0x24
#define UAC_CS_ENDPOINT         0x25
#define UAC_AC_HEADER           0x01
#define UAC_AC_INPUT_TERMINAL   0x02
#define UAC_AC_OUTPUT_TERMINAL  0x03
#define UAC_AC_MIXER_UNIT       0x04
#define UAC_AC_SELECTOR_UNIT    0x05
#define UAC_AC_FEATURE_UNIT     0x06
#define UAC_AC_PROCESSING_UNIT  0x07
#define UAC_AC_EXTENSION_UNIT   0x08
#define UAC_AS_GENERAL          0x01
#define UAC_AS_FORMAT_TYPE      0x02
#define UAC_EP_GENERAL          0x01
#define UAC_FORMAT_TYPE_I       0x01
#define UAC_FORMAT_PCM          0x0001
#define UAC_SET_CUR             0x01
#define UAC_GET_CUR             0x81
#define UAC_GET_MIN             0x82
#define UAC_GET_MAX             0x83
#define UAC_GET_RES             0x84
#define UAC_FU_MUTE             0x01
#define UAC_FU_VOLUME           0x02
#define UAC_EP_SAMPLING_FREQ    0x01
#define USB_REQ_SET_INTERFACE   0x0B

// The stream's transfers (xfer_packets()): each takes ISO_PACKETS packets, or
// fewer when its packets would span more than ISO_SPAN_MAX (micro)frames,
// the most one isochronous transfer may span on the firmware's host (the
// iso_open note in usb_driver_abi.h); enough of them go out to keep
// FLIGHT_PKTS packets in flight, MAX_XFERS at most. A full-speed microphone
// that sends a packet every frame: 3 transfers of 16. The Brio 101 on the
// P4's high-speed port, a packet every 8 microframes (bInterval 4): 7 of 7.
#define ISO_PACKETS  16     // packets of one transfer at most
#define ISO_SPAN_MAX 61     // (micro)frames one transfer may span
#define FLIGHT_PKTS  48     // packets kept in flight
#define MAX_XFERS    8      // transfers in flight at most
#define MAX_ENT      16     // AudioControl terminals and units kept
#define MAX_CH       8      // Feature Unit channels kept besides the master
#define MAX_ALTS     8      // AudioStreaming alternate settings kept
#define MAX_COLL     4      // AudioStreaming interfaces of the AudioControl header kept
#define OUT_MAX      256    // 16 kHz samples handed over in one mic_push at most

// ── What probe() read from the descriptors ───────────────────────────────────

struct Ent {                    // an AudioControl terminal or unit
    uint8_t  id, sub;           // bTerminalID or bUnitID; the descriptor subtype
    uint8_t  src;               // its source (the first of a unit with several), 0 = none
    uint16_t ttype;             // a terminal's wTerminalType
    uint8_t  nch;               // a Feature Unit's logical channels
    uint16_t ctl[MAX_CH + 1];   // its bmaControls: [0] the master, [1..nch] the channels
};

struct Alt {                    // an AudioStreaming alternate setting
    uint8_t  ifnum, alt;
    uint8_t  link;              // bTerminalLink
    bool     pcm;               // wFormatTag is PCM
    uint8_t  ch, sub, bits;     // the Type I format: channels, subframe bytes, bits
    uint8_t  nrates;            // bSamFreqType: rates listed, 0 = a continuous range
    uint32_t rate;              // the rate this driver takes from it; 0 = none of 16, 48, 32 kHz
    bool     have_ep;           // it has an isochronous IN endpoint:
    uint8_t  ep;
    uint16_t bytes;             //   a packet's bytes (wMaxPacketSize times the transactions a microframe)
    uint8_t  binterval;         //   its bInterval: a packet every 1 << (bInterval - 1) (micro)frames
    bool     freq_ctl;          //   and the sampling-frequency control
};

static const UsbHostApi* s_hapi = 0;

static Ent      s_ent[MAX_ENT];
static int      s_nent = 0;
static Alt      s_alt[MAX_ALTS];
static int      s_nalts = 0;
static int      s_pick = -1;            // the alternate setting the stream uses
static uint8_t  s_ac_if = 0;            // the AudioControl interface
static uint8_t  s_coll[MAX_COLL];       // its header's AudioStreaming interfaces
static int      s_ncoll = 0;
static uint16_t s_vid = 0, s_pid = 0;

// The stream's Feature Unit: the first one on its path from the output
// terminal back to the microphone's input terminal.
static uint8_t  s_fu = 0;               // its unit ID, 0 = none
static uint16_t s_mute_ch = 0;          // its channels with a mute control (bit 0 = the master)
static uint16_t s_vol_ch = 0;           // its channels with a volume control
static bool     s_vol_read = false;     // the volume range was asked for,
static bool     s_vol_ok = false;       //   answered and usable
static int16_t  s_vol_min = 0, s_vol_max = 0, s_vol_res = 1;   // 1/256 dB

static bool     s_give_up = false;      // start failed for the attached microphone
static bool     s_registered = false;

// ── The open stream ──────────────────────────────────────────────────────────

static volatile bool s_streaming = false;
static bool     s_parked = false;       // between park() and resume()
static bool     s_claimed = false;      // the streaming interface is claimed
static UsbPipe* s_pipe[MAX_XFERS];
static int      s_nx = 0;               // its transfers
static uint8_t  s_npk = 0;              // the packets of each
static bool     s_stopped = false;      // every transfer ended without a resubmit,
static uint32_t s_stop_ms = 0;          //   at this ticks_ms()

// The conversion to 16 kHz mono (decimate()).
static const int16_t* s_fir = 0;        // the taps for the stream's rate; 0 = 16 kHz, none
static int      s_taps = 0;
static int      s_m = 1;                // the decimation factor
static int      s_phase = 0;
static int      s_pos = 0;
static int16_t  s_hist[2 * FIR_TAPS_MAX];   // the input history, each sample written twice
static int16_t  s_out[OUT_MAX];
static int      s_nout = 0;

// What the stream did, for the lines at its close.
static uint32_t s_frames = 0;           // frames received
static uint32_t s_samples = 0;          // 16 kHz samples handed over
static uint32_t s_pkts = 0;             // packets received
static uint32_t s_pkt_none = 0;         // (micro)frames without a packet
static uint32_t s_pkt_bad = 0;          // damaged packets
static uint32_t s_gaps = 0;             // stops around guarded flash writes,
static uint32_t s_gap_ms = 0;           //   and their milliseconds
static int32_t  s_ch_peak[2];           // each channel's |sample| peak
static uint16_t s_bad_at[ISO_PACKETS];  // damaged packets by their place in a transfer

static uint16_t le16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t le24(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16);
}

// ── Descriptors ──────────────────────────────────────────────────────────────

static Ent* ent_by_id(uint8_t id) {
    for (int i = 0; i < s_nent; i++)
        if (s_ent[i].id == id) return &s_ent[i];
    return 0;
}

static bool in_coll(uint8_t ifnum) {
    for (int i = 0; i < s_ncoll; i++)
        if (s_coll[i] == ifnum) return true;
    return false;
}

// An AudioControl class-specific descriptor (UAC 1.0 section 4.3.2): the
// header's AudioStreaming interfaces, or a terminal or a unit.
static void ac_desc(const uint8_t* b, uint8_t len) {
    const uint8_t sub = b[2];
    if (sub == UAC_AC_HEADER) {
        if (len >= 8)
            for (int k = 0; k < b[7] && 8 + k < len && s_ncoll < MAX_COLL; k++) s_coll[s_ncoll++] = b[8 + k];
        return;
    }
    if (s_nent >= MAX_ENT || len < 4) return;
    Ent* e = &s_ent[s_nent];
    memset(e, 0, sizeof(*e));
    e->id  = b[3];
    e->sub = sub;
    switch (sub) {
    case UAC_AC_INPUT_TERMINAL:
        if (len < 12) return;
        e->ttype = le16(b + 4);
        break;
    case UAC_AC_OUTPUT_TERMINAL:
        if (len < 9) return;
        e->ttype = le16(b + 4);
        e->src   = b[7];
        break;
    case UAC_AC_MIXER_UNIT:
    case UAC_AC_SELECTOR_UNIT:
        if (len < 6 || b[4] == 0) return;
        e->src = b[5];
        break;
    case UAC_AC_FEATURE_UNIT: {
        // bLength = 7 + (channels + 1) x bControlSize; bmaControls from byte 6.
        const uint8_t cs = len >= 7 ? b[5] : 0;
        if (cs == 0) return;
        e->src = b[4];
        const int nctl = (len - 7) / cs;
        for (int c = 0; c < nctl && c <= MAX_CH; c++)
            e->ctl[c] = cs >= 2 ? le16(b + 6 + c * cs) : b[6 + c * cs];
        e->nch = (uint8_t)(nctl < 1 ? 0 : (nctl - 1 > MAX_CH ? MAX_CH : nctl - 1));
        break;
    }
    case UAC_AC_PROCESSING_UNIT:
    case UAC_AC_EXTENSION_UNIT:
        if (len < 8 || b[6] == 0) return;
        e->src = b[7];
        break;
    default:
        return;
    }
    s_nent++;
}

// The rate this driver takes from a Type I format descriptor: 16 kHz (no
// conversion), else 48 kHz, else 32 kHz, from its list or its continuous
// range; 0 = none of them.
static uint32_t pick_rate(const uint8_t* b, uint8_t len) {
    static const uint32_t want[3] = { 16000, 48000, 32000 };
    const uint8_t n = b[7];
    for (int w = 0; w < 3; w++) {
        if (n == 0) {
            if (len >= 14 && want[w] >= le24(b + 8) && want[w] <= le24(b + 11)) return want[w];
        } else {
            for (int k = 0; k < n && 8 + 3 * k + 3 <= len; k++)
                if (le24(b + 8 + 3 * k) == want[w]) return want[w];
        }
    }
    return 0;
}

static int rate_rank(uint32_t r) { return r == 16000 ? 3 : (r == 48000 ? 2 : (r == 32000 ? 1 : 0)); }

// a is a better stream than b: its rate first, then fewer channels, then
// smaller packets.
static bool better(const Alt* a, const Alt* b) {
    if (rate_rank(a->rate) != rate_rank(b->rate)) return rate_rank(a->rate) > rate_rank(b->rate);
    if (a->ch != b->ch) return a->ch < b->ch;
    return a->bytes < b->bytes;
}

// ── Requests ─────────────────────────────────────────────────────────────────

// The pauses after a request. Measured on the SF-900 (C-Media 0D8C:016C) on
// the T-Display P4: with none, or 10 ms after every request, 1 in 10
// and 5 in 20 stream opens lost a request (SET_CUR of the rate or of mute
// ended in a transaction error); with these two, 60 in 60 opens and every
// request were clean, and its isochronous packets came without damage.
#define CTL_GAP_MS   20     // after every request
#define IFACE_GAP_MS 50     // after a SET_INTERFACE

// A request on the default pipe, then CTL_GAP_MS (IFACE_GAP_MS after a
// SET_INTERFACE) of pumping the host's events (transfer callbacks keep
// running) before the next one.
static bool ctl(uint8_t bm, uint8_t req, uint16_t value, uint16_t index, uint8_t* data, uint16_t len) {
    const bool ok = s_hapi->control(bm, req, value, index, data, len);
    const uint32_t gap = (bm == 0x01 && req == USB_REQ_SET_INTERFACE) ? IFACE_GAP_MS : CTL_GAP_MS;
    const uint32_t t0 = s_hapi->ticks_ms();
    while (s_hapi->ticks_ms() - t0 < gap) s_hapi->pump(2);
    return ok;
}

// ── Feature Unit requests (UAC 1.0 section 5.2.2.4) ──────────────────────────

// The channels a request goes to: the master alone when it has the control,
// else every channel that has it.
static uint16_t req_channels(uint16_t mask) { return (mask & 1) ? 1 : mask; }

static uint16_t fu_index(void) { return (uint16_t)((s_fu << 8) | s_ac_if); }

static bool vol_get(uint8_t req, int ch, int16_t* v) {
    uint8_t buf[2] = { 0, 0 };
    if (!ctl(0xA1, req, (uint16_t)((UAC_FU_VOLUME << 8) | ch), fu_index(), buf, 2)) return false;
    *v = (int16_t)le16(buf);
    return true;
}

// The volume control's range, asked for once per attach.
static bool vol_range(void) {
    if (s_vol_read) return s_vol_ok;
    s_vol_read = true;
    const uint16_t chs = req_channels(s_vol_ch);
    if (!s_fu || !chs) return false;
    int ch = 0;
    while (!(chs & (1u << ch))) ch++;
    int16_t mn = 0, mx = 0, res = 1;
    if (!vol_get(UAC_GET_MIN, ch, &mn) || !vol_get(UAC_GET_MAX, ch, &mx)) {
        ulog("uacmic: the volume range was not answered: no gain control");
        return false;
    }
    if (!vol_get(UAC_GET_RES, ch, &res) || res <= 0) res = 1;
    if (mn == -32768) mn = (int16_t)(mn + res);          // 0x8000 is "-infinity dB", not a level
    if (mx <= mn) {
        ulog("uacmic: volume range %d..%d: no gain control", mn, mx);
        return false;
    }
    s_vol_min = mn;
    s_vol_max = mx;
    s_vol_res = res;
    s_vol_ok  = true;
    ulog("uacmic: volume %d..%d, steps of %d (1/256 dB)", mn, mx, res);
    return true;
}

// The socket's set_gain(): step 0..7 spread over the volume range.
static int mic_set_gain(uint8_t step) {
    if (step > 7) step = 7;
    if (!vol_range()) return -1;
    const int32_t span = (int32_t)s_vol_max - s_vol_min;
    int32_t v = s_vol_min + span * step / 7;
    v = s_vol_min + (v - s_vol_min) / s_vol_res * s_vol_res;
    uint8_t buf[2] = { (uint8_t)(v & 0xFF), (uint8_t)((v >> 8) & 0xFF) };
    const uint16_t chs = req_channels(s_vol_ch);
    bool ok = true;
    for (int ch = 0; ch <= MAX_CH; ch++) {
        if (!(chs & (1u << ch))) continue;
        if (!ctl(0x21, UAC_SET_CUR, (uint16_t)((UAC_FU_VOLUME << 8) | ch), fu_index(), buf, 2))
            ok = false;
    }
    if (!ok) {
        ulog("uacmic: volume %ld refused", (long)v);
        return -1;
    }
    ulog("uacmic: gain step %u = volume %ld (1/256 dB)", step, (long)v);
    return step;
}

// Every mute control of the Feature Unit off.
static void unmute(void) {
    const uint16_t chs = req_channels(s_mute_ch);
    if (!s_fu || !chs) return;
    for (int ch = 0; ch <= MAX_CH; ch++) {
        if (!(chs & (1u << ch))) continue;
        uint8_t off = 0;
        if (!ctl(0x21, UAC_SET_CUR, (uint16_t)((UAC_FU_MUTE << 8) | ch), fu_index(), &off, 1))
            ulog("uacmic: unmute of channel %d refused", ch);
    }
}

// The endpoint's sampling rate (UAC 1.0 section 5.2.3.2.3.1). An alternate
// setting that lists one rate runs at it: the request goes out when it has
// the control, and its GET_CUR is not asked (the Brio 101's 16 kHz setting
// answered it with 0 in 1 of 80 opens). One with several needs the request,
// and a microphone that answers GET_CUR must answer the rate asked.
static bool set_rate(const Alt* a) {
    if (!a->freq_ctl) {
        if (a->nrates == 1) return true;
        ulog("uacmic: FAIL: several rates and no rate control on endpoint %02X", a->ep);
        return false;
    }
    uint8_t r[3] = { (uint8_t)a->rate, (uint8_t)(a->rate >> 8), (uint8_t)(a->rate >> 16) };
    if (!ctl(0x22, UAC_SET_CUR, UAC_EP_SAMPLING_FREQ << 8, a->ep, r, 3)) {
        if (a->nrates == 1) return true;
        ulog("uacmic: FAIL: sampling rate %lu refused", (unsigned long)a->rate);
        return false;
    }
    if (a->nrates == 1) return true;
    uint8_t g[3] = { 0, 0, 0 };
    if (ctl(0xA2, UAC_GET_CUR, UAC_EP_SAMPLING_FREQ << 8, a->ep, g, 3) && le24(g) != a->rate) {
        ulog("uacmic: FAIL: sampling rate %lu asked, the microphone runs %lu",
             (unsigned long)a->rate, (unsigned long)le24(g));
        return false;
    }
    return true;
}

// ── Conversion to 16 kHz mono ────────────────────────────────────────────────

static void out_flush(void) {
    if (!s_nout) return;
    s_hapi->mic_push(s_out, (uint32_t)s_nout);
    s_samples += (uint32_t)s_nout;
    s_nout = 0;
}

static void out_add(int16_t v) {
    s_out[s_nout++] = v;
    if (s_nout == OUT_MAX) out_flush();
}

// One mono sample at the stream's rate in. At 48 and 32 kHz every third or
// second one makes a 16 kHz sample: the low-pass filter over the last s_taps
// inputs, Q15 taps, rounded. gen_fir.py runs this loop in the same integer
// arithmetic and checks the int32 sum cannot overflow.
static void decimate(int16_t x) {
    if (!s_fir) {
        out_add(x);
        return;
    }
    s_pos = s_pos ? s_pos - 1 : s_taps - 1;
    s_hist[s_pos] = x;
    s_hist[s_pos + s_taps] = x;
    if (++s_phase < s_m) return;
    s_phase = 0;
    const int16_t* h  = s_fir;
    const int16_t* xs = s_hist + s_pos;             // xs[j] = the input j samples back
    int32_t acc = 1 << 14;
    for (int j = 0; j < s_taps; j++) acc += (int32_t)h[j] * xs[j];
    acc >>= 15;
    out_add((int16_t)(acc > 32767 ? 32767 : (acc < -32768 ? -32768 : acc)));
}

// One packet's frames: 16-bit samples, little-endian, channels interleaved.
static void packet(const uint8_t* p, uint32_t n) {
    const Alt*     a  = &s_alt[s_pick];
    const uint32_t fb = (uint32_t)a->ch * 2;
    const uint32_t frames = n / fb;
    for (uint32_t f = 0; f < frames; f++, p += fb) {
        const int16_t l  = (int16_t)le16(p);
        const int32_t al = l < 0 ? -(int32_t)l : l;
        if (al > s_ch_peak[0]) s_ch_peak[0] = al;
        int16_t m = l;
        if (a->ch == 2) {
            const int16_t r  = (int16_t)le16(p + 2);
            const int32_t ar = r < 0 ? -(int32_t)r : r;
            if (ar > s_ch_peak[1]) s_ch_peak[1] = ar;
            m = (int16_t)(((int32_t)l + r) >> 1);
        }
        decimate(m);
    }
    s_frames += frames;
}

// ── Isochronous transfers ────────────────────────────────────────────────────

// The packets of one transfer on alternate setting a's endpoint: ISO_PACKETS,
// or as many as span ISO_SPAN_MAX (micro)frames at its interval. 0 = an
// interval the host cannot schedule: bInterval 0 (the host library refuses
// it for an isochronous pipe) or above 6 (packets 64 or more (micro)frames
// apart).
static uint8_t xfer_packets(const Alt* a) {
    if (a->binterval == 0 || a->binterval > 6) return 0;
    const int n = ISO_SPAN_MAX >> (a->binterval - 1);
    return (uint8_t)(n > ISO_PACKETS ? ISO_PACKETS : n);
}

static int in_flight(void) {
    int n = 0;
    for (int i = 0; i < s_nx; i++)
        if (s_pipe[i] && s_hapi->pipe_in_flight(s_pipe[i])) n++;
    return n;
}

// The stream has stopped for good: a transfer ended in an error (which halts
// the endpoint's pipe in the host library: no resubmit is taken after it), or
// a transfer was not taken back. The audio received before it stays with the
// session, which the socket ends with that reason (mic_lost); the session's
// close tears the transfers and the interface down. res: the transfer's
// result, -1 for a refused resubmit.
static void stream_failed(const char* why, int res) {
    if (!s_streaming) return;
    s_streaming = false;
    ulog("uacmic: the stream stopped: %s (result %d)", why, res);
    s_hapi->mic_lost();
}

static void iso_cb(UsbPipe* p, UsbXferResult res, void*) {
    if (res == USB_XFER_NO_DEVICE || res == USB_XFER_CANCELED) {
        s_streaming = false;            // the microphone is gone: stop() or close() does the rest
        return;
    }
    if (!s_streaming) return;
    const uint8_t* base  = s_hapi->pipe_buf(p);
    const uint32_t bytes = s_alt[s_pick].bytes;
    for (uint8_t i = 0; i < s_npk; i++) {
        UsbXferResult pr = USB_XFER_ERROR;
        const uint32_t n = s_hapi->iso_packet(p, i, &pr);
        if (pr == USB_XFER_NO_DEVICE || pr == USB_XFER_CANCELED) {
            s_streaming = false;
            return;
        }
        if (pr == USB_XFER_TIMEOUT) { s_pkt_none++; continue; }
        if (pr != USB_XFER_OK) {
            if (s_pkt_bad < 4)
                ulog("uacmic: damaged packet %u of a transfer: result %d, %lu bytes", i, (int)pr, (unsigned long)n);
            s_pkt_bad++;
            if (s_bad_at[i] < 0xFFFF) s_bad_at[i]++;
            continue;
        }
        s_pkts++;
        packet(base + (uint32_t)i * bytes, n);
    }
    out_flush();
    if (res != USB_XFER_OK) {
        stream_failed("a transfer ended in an error", (int)res);
        return;
    }
    if (s_parked || s_hapi->flash_guard_pending()) {
        // No transfer goes out under a guarded write. Once none is in flight
        // the stream has stopped, and the gap runs until iso_restart.
        if (!s_stopped && in_flight() == 0) {
            s_stopped = true;
            s_stop_ms = s_hapi->ticks_ms();
        }
        return;
    }
    if (!s_hapi->iso_submit(p, iso_cb, 0)) stream_failed("a transfer was not taken back", -1);
}

// Every idle transfer goes out again. A stream that had stopped hands the
// time it was stopped to the socket first.
static void iso_restart(void) {
    if (s_stopped) {
        const uint32_t ms = s_hapi->ticks_ms() - s_stop_ms;
        s_stopped = false;
        s_gaps++;
        s_gap_ms += ms;
        if (ms) s_hapi->mic_gap(ms * (USB_MIC_RATE_HZ / 1000));
    }
    for (int i = 0; i < s_nx && s_streaming; i++) {
        if (!s_pipe[i] || s_hapi->pipe_in_flight(s_pipe[i])) continue;
        if (!s_hapi->iso_submit(s_pipe[i], iso_cb, 0)) stream_failed("a transfer was not taken back", -1);
    }
}

// ── Stream open / close (the microphone socket's operations) ─────────────────

static void stream_reset(void) {
    s_m     = (int)(s_alt[s_pick].rate / USB_MIC_RATE_HZ);
    s_fir   = s_m == 3 ? FIR48 : (s_m == 2 ? FIR32 : 0);
    s_taps  = s_m == 3 ? FIR48_TAPS : (s_m == 2 ? FIR32_TAPS : 0);
    s_phase = 0;
    s_pos   = 0;
    memset(s_hist, 0, sizeof(s_hist));
    s_nout = 0;
    s_frames = s_samples = s_pkts = s_pkt_none = s_pkt_bad = s_gaps = s_gap_ms = 0;
    s_ch_peak[0] = s_ch_peak[1] = 0;
    s_parked = false;
    s_stopped = false;
    memset(s_bad_at, 0, sizeof(s_bad_at));
}

// Ends the stream's transfers and gives the interface back. present: the
// microphone is still attached and takes requests.
static void stream_teardown(bool present) {
    const bool was = s_claimed;
    s_streaming = false;
    s_parked    = false;
    for (int i = 0; i < MAX_XFERS; i++) {
        if (s_pipe[i]) s_hapi->pipe_close(s_pipe[i]);
        s_pipe[i] = 0;
    }
    const Alt* a = &s_alt[s_pick];
    if (s_claimed && present) ctl(0x01, USB_REQ_SET_INTERFACE, 0, a->ifnum, 0, 0);
    if (s_claimed) s_hapi->release_interface(a->ifnum);
    s_claimed = false;
    if (!was) return;
    const uint32_t per  = s_pkts ? s_frames / s_pkts : 0;
    const uint32_t frac = s_pkts ? (s_frames % s_pkts) * 10 / s_pkts : 0;
    ulog("uacmic: stopped: %lu samples out from %lu frames in %lu packets (%lu.%lu a packet)",
         (unsigned long)s_samples, (unsigned long)s_frames, (unsigned long)s_pkts,
         (unsigned long)per, (unsigned long)frac);
    ulog("uacmic: %lu packets missing, %lu damaged; %lu gaps, %lu ms; peaks %ld %ld",
         (unsigned long)s_pkt_none, (unsigned long)s_pkt_bad, (unsigned long)s_gaps,
         (unsigned long)s_gap_ms, (long)s_ch_peak[0], (long)s_ch_peak[1]);
    if (s_pkt_bad) {
        // Where in a transfer the damaged packets were: "place:count". (A
        // constant-only snprintf becomes strcpy, which drivers cannot import.)
        static const char head[] = "uacmic: damaged at";
        char line[88];
        memcpy(line, head, sizeof(head));
        int  len = (int)sizeof(head) - 1;
        for (int i = 0; i < ISO_PACKETS && len < (int)sizeof(line) - 10; i++)
            if (s_bad_at[i]) len += snprintf(line + len, sizeof(line) - len, " %d:%u", i, s_bad_at[i]);
        ulog("%s", line);
    }
}

static void stream_close(void) {
    if (s_claimed) stream_teardown(true);
}

static bool stream_open(void) {
    if (s_streaming || s_claimed || s_pick < 0) return false;
    const Alt* a = &s_alt[s_pick];
    if (!s_hapi->claim_interface(a->ifnum, a->alt)) return false;      // the core logged why
    s_claimed = true;
    stream_reset();                     // the close lines give this open's counts, a failed one's too
    bool ok = ctl(0x01, USB_REQ_SET_INTERFACE, a->alt, a->ifnum, 0, 0);
    if (!ok) ulog("uacmic: FAIL: alternate setting %u of IF%u refused", a->alt, a->ifnum);
    if (ok) ok = set_rate(a);
    if (ok) unmute();
    s_npk = xfer_packets(a);            // not 0: the probe picks no alternate setting with 0
    s_nx  = (FLIGHT_PKTS + s_npk - 1) / s_npk;
    if (s_nx > MAX_XFERS) s_nx = MAX_XFERS;
    for (int i = 0; i < s_nx && ok; i++) {
        s_pipe[i] = s_hapi->iso_open(a->ep, a->bytes, s_npk);
        if (!s_pipe[i]) {
            ulog("uacmic: FAIL: transfer %d of %lu B not allocated", i,
                 (unsigned long)a->bytes * s_npk);
            ok = false;
        }
    }
    if (ok) {
        s_streaming = true;
        // A stream opened while a guarded flash write is pending starts
        // without transfers: uacmic_tick sends them out after it.
        if (!s_hapi->flash_guard_pending()) {
            for (int i = 0; i < s_nx && ok; i++) ok = s_hapi->iso_submit(s_pipe[i], iso_cb, 0);
            if (!ok) ulog("uacmic: FAIL: a transfer was not taken");
        }
    }
    if (!ok) {
        stream_teardown(true);
        return false;
    }
    ulog("uacmic: streaming %lu Hz, %u ch -> 16 kHz mono, %u-byte packets, %d transfers of %u",
         (unsigned long)a->rate, a->ch, a->bytes, s_nx, s_npk);
    return true;
}

static const UsbMicOps s_mic_ops = { &stream_open, &stream_close, &mic_set_gain };

// ── Registry hooks ───────────────────────────────────────────────────────────

static bool uacmic_probe(const UsbHostApi* api) {
    s_hapi = api;
    s_nent = 0;
    s_nalts = 0;
    s_pick = -1;
    s_ac_if = 0;
    s_ncoll = 0;
    s_fu = 0;
    s_mute_ch = 0;
    s_vol_ch = 0;
    s_vol_read = false;
    s_vol_ok = false;
    s_vol_min = s_vol_max = 0;
    s_vol_res = 1;
    s_give_up = false;
    s_registered = false;
    s_streaming = false;
    s_parked = false;
    s_claimed = false;
    for (int i = 0; i < MAX_XFERS; i++) s_pipe[i] = 0;
    s_nx = 0;
    s_npk = 0;

    const usb_device_desc_t* dd  = (const usb_device_desc_t*)api->device_desc();
    const usb_config_desc_t* cfg = (const usb_config_desc_t*)api->config_desc();
    if (!dd || !cfg) return false;
    s_vid = dd->idVendor;
    s_pid = dd->idProduct;

    bool have_ac = false;               // a USB Audio 1.0 AudioControl interface was found (the first is taken)
    bool v2 = false;                    // a USB Audio 2.0 one was
    bool in_ac = false;                 // the walk is in the AudioControl interface taken
    Alt* cur = 0;                       // the AudioStreaming alternate setting the walk is in, when kept
    const usb_standard_desc_t* d = (const usb_standard_desc_t*)cfg;
    int offset = 0;
    while ((d = usb_parse_next_descriptor(d, cfg->wTotalLength, &offset)) != 0) {
        const uint8_t* b = (const uint8_t*)d;
        if (d->bDescriptorType == USB_B_DESCRIPTOR_TYPE_INTERFACE && d->bLength >= 9) {
            const usb_intf_desc_t* i = (const usb_intf_desc_t*)d;
            in_ac = false;
            cur   = 0;
            if (i->bInterfaceClass != USB_CLASS_AUDIO) continue;
            if (i->bInterfaceSubClass == UAC_SC_AUDIOCONTROL) {
                if (i->bInterfaceProtocol == UAC_IP_VERSION_2) {
                    v2 = true;
                } else if (!have_ac) {
                    have_ac = true;
                    in_ac   = true;
                    s_ac_if = i->bInterfaceNumber;
                }
            } else if (i->bInterfaceSubClass == UAC_SC_AUDIOSTREAMING && have_ac && i->bAlternateSetting != 0 &&
                       in_coll(i->bInterfaceNumber) && s_nalts < MAX_ALTS) {
                cur = &s_alt[s_nalts++];
                memset(cur, 0, sizeof(*cur));
                cur->ifnum = i->bInterfaceNumber;
                cur->alt   = i->bAlternateSetting;
            }
            continue;
        }
        if (in_ac && d->bDescriptorType == UAC_CS_INTERFACE && d->bLength >= 3) {
            ac_desc(b, d->bLength);
        } else if (cur && d->bDescriptorType == UAC_CS_INTERFACE && d->bLength >= 3) {
            if (b[2] == UAC_AS_GENERAL && d->bLength >= 7) {
                cur->link = b[3];
                cur->pcm  = le16(b + 5) == UAC_FORMAT_PCM;
            } else if (b[2] == UAC_AS_FORMAT_TYPE && d->bLength >= 8 && b[3] == UAC_FORMAT_TYPE_I) {
                cur->ch     = b[4];
                cur->sub    = b[5];
                cur->bits   = b[6];
                cur->nrates = b[7];
                cur->rate   = pick_rate(b, d->bLength);
            }
        } else if (cur && d->bDescriptorType == USB_B_DESCRIPTOR_TYPE_ENDPOINT && d->bLength >= 7) {
            const usb_ep_desc_t* e = (const usb_ep_desc_t*)d;
            if (USB_EP_DESC_GET_XFERTYPE(e) == USB_TRANSFER_TYPE_ISOC && USB_EP_DESC_GET_EP_DIR(e) && !cur->have_ep) {
                cur->have_ep   = true;
                cur->ep        = e->bEndpointAddress;
                cur->bytes     = (uint16_t)(USB_EP_DESC_GET_MPS(e) * (USB_EP_DESC_GET_MULT(e) + 1));
                cur->binterval = e->bInterval;
            }
        } else if (cur && cur->have_ep && d->bDescriptorType == UAC_CS_ENDPOINT && d->bLength >= 4 &&
                   b[2] == UAC_EP_GENERAL) {
            cur->freq_ctl = (b[3] & 0x01) != 0;
        }
    }
    if (!have_ac) {
        if (v2) api->log("uacmic: VID %04X PID %04X is a USB Audio 2.0 device: not served", s_vid, s_pid);
        return false;
    }

    // The alternate setting the stream uses: the best usable one.
    const uint32_t in_max = api->in_packet_max();
    int inputs = 0;
    for (int k = 0; k < s_nalts; k++) {
        const Alt* a = &s_alt[k];
        if (!a->have_ep) continue;      // a playback stream
        inputs++;
        const bool fmt  = a->pcm && a->sub == 2 && a->bits >= 8 && a->bits <= 16 && (a->ch == 1 || a->ch == 2);
        const bool fits = a->bytes <= in_max;
        const bool span = xfer_packets(a) > 0;
        api->log("uacmic: IF%u alt%u: %u ch, %u bits, %u-byte packets, bInterval %u: %s", a->ifnum, a->alt, a->ch,
                 a->bits, a->bytes, a->binterval, !fmt ? "not 16-bit PCM in 1 or 2 channels" :
                           (!a->rate ? "not at 16, 32 or 48 kHz" : (!fits ? "packets too large for the host" :
                           (!span ? "an interval the host cannot schedule" : "usable"))));
        if (!fmt || !a->rate || !fits || !span) continue;
        if (s_pick < 0 || better(a, &s_alt[s_pick])) s_pick = k;
    }
    if (inputs == 0) return false;      // no microphone stream: a playback-only device
    if (s_pick < 0) {
        api->log("uacmic: FAIL: no usable microphone stream on VID %04X PID %04X", s_vid, s_pid);
        return false;
    }

    // Its Feature Unit: from the output terminal it links to, back along the
    // sources to the input terminal.
    const Ent* e = ent_by_id(s_alt[s_pick].link);
    for (int hop = 0; e && hop < MAX_ENT && e->sub != UAC_AC_FEATURE_UNIT; hop++)
        e = (e->sub == UAC_AC_INPUT_TERMINAL || !e->src) ? 0 : ent_by_id(e->src);
    if (e && e->sub == UAC_AC_FEATURE_UNIT) {
        s_fu = e->id;
        for (int c = 0; c <= e->nch; c++) {
            if (e->ctl[c] & 0x01) s_mute_ch = (uint16_t)(s_mute_ch | (1u << c));
            if (e->ctl[c] & 0x02) s_vol_ch  = (uint16_t)(s_vol_ch  | (1u << c));
        }
    }

    const Alt* a = &s_alt[s_pick];
    api->log(">>> Microphone detected (USB Audio) - driver starting.");
    api->log("uacmic: IF%u alt%u ep %02X, %u ch at %lu Hz; unit %u mute %03X volume %03X",
             a->ifnum, a->alt, a->ep, a->ch, (unsigned long)a->rate, s_fu, s_mute_ch, s_vol_ch);
    return true;
}

static bool uacmic_want(void) { return !s_give_up; }

static bool uacmic_start(const UsbHostApi* api) {
    if (s_registered) return true;
    if (s_pick < 0) {
        s_give_up = true;
        return false;
    }
    if (!api->mic_register(&s_mic_ops)) {
        api->log("uacmic: FAIL: the microphone socket is taken, or this firmware has none");
        s_give_up = true;
        return false;
    }
    s_registered = true;
    api->log("uacmic: VID %04X PID %04X ready", s_vid, s_pid);
    return true;
}

static void uacmic_stop(const UsbHostApi* api, bool dev_present) {
    if (s_claimed) stream_teardown(dev_present);
    if (s_registered) api->mic_unregister();
    s_registered = false;
}

static int uacmic_busy(void) {
    if (!s_streaming || !s_hapi) return 0;
    return in_flight();
}

// The transfers in flight end by themselves within their packets' frames;
// their callbacks keep the audio and do not resubmit while parked.
static void uacmic_park(void) {
    if (s_streaming) s_parked = true;
}

static void uacmic_resume(void) {
    s_parked = false;
    if (s_streaming) iso_restart();
}

// A callback that found a flash write pending did not resubmit. When that
// write ended before usb_task had parked the driver, no resume() follows:
// the idle transfers go out again from here.
static void uacmic_tick(const UsbHostApi* api) {
    if (s_streaming && !s_parked && !api->flash_guard_pending() && in_flight() < s_nx) iso_restart();
}

static void uacmic_status(char* out, uint32_t n) {
    if (!n) return;
    if (s_pick < 0) {
        out[0] = 0;
        return;
    }
    snprintf(out, n, "mic %luk %uch", (unsigned long)(s_alt[s_pick].rate / 1000), s_alt[s_pick].ch);
}

extern "C" const UsbDriverDesc usbdrv_ops = {
    USB_DRIVER_ABI_VERSION,
    "uacmic",
    &uacmic_probe,
    &uacmic_want,
    &uacmic_start,
    &uacmic_stop,
    &uacmic_busy,
    &uacmic_park,
    &uacmic_resume,
    &uacmic_tick,
    &uacmic_status,
};
