// Dynamic USB driver: UVC cameras (webcams), match 0E/*/*.
//
// Serves the firmware's camera socket (src/usb/usb_driver_abi.h): the MJPEG
// modes of the camera's first VideoStreaming interface, one stream at a
// time. Frames go to the socket as the camera sent them.
//
// The UVC side follows Espressif's usb_host_uvc 2.6.0 (Apache-2.0, NOTICE in
// this folder): which descriptors make a mode, the probe / commit requests
// and their order, the alternate setting chosen by packet size, and how
// payloads make frames on an isochronous and on a bulk endpoint
// (uvc_control.c, uvc_descriptor_parsing.c, uvc_isoc.c, uvc_bulk.c, with its
// options CONFIG_UVC_CHECK_PAYLOAD_HEADER_EOH and _ERR on).
//
// Every function here runs in usb_task: the registry hooks, the transfer
// callbacks, and the socket's open() and close(), which the core calls there.
//
// Flash-write guard: an isochronous stream has transfers in flight all the
// time, so the driver provides busy/park/resume, and submits none while a
// guarded write is pending: a callback that finds one pending does not
// resubmit and counts the frame it was receiving as lost, a stream opened
// under one starts without transfers, and the tick sends them out when the
// write has ended. A bulk stream's transfers carry no deadline and run on
// through a guarded write.

#include <string.h>
#include <stdio.h>
#include "usb_shim.h"
#include "../../src/usb/usb_driver_abi.h"

#define ulog(...) do { if (s_hapi) s_hapi->log(__VA_ARGS__); } while (0)

// UVC 1.5 specification: interface subclasses, class-specific descriptor
// type and subtypes, VideoStreaming control selectors, request codes, the
// payload header's bmHeaderInfo bits.
#define UVC_SC_VIDEOCONTROL    0x01
#define UVC_SC_VIDEOSTREAMING  0x02
#define UVC_CS_INTERFACE       0x24
#define UVC_VC_HEADER          0x01
#define UVC_VS_FORMAT_UNCOMP   0x04
#define UVC_VS_FRAME_UNCOMP    0x05
#define UVC_VS_FORMAT_MJPEG    0x06
#define UVC_VS_FRAME_MJPEG     0x07
#define UVC_VS_COLORFORMAT     0x0D
#define UVC_VS_PROBE_CONTROL   0x01
#define UVC_VS_COMMIT_CONTROL  0x02
#define UVC_SET_CUR            0x01
#define UVC_GET_CUR            0x81
#define UVC_GET_MIN            0x82
#define UVC_GET_MAX            0x83
#define UVC_HDR_FID            0x01
#define UVC_HDR_EOF            0x02
#define UVC_HDR_PTS            0x04
#define UVC_HDR_SCR            0x08
#define UVC_HDR_ERR            0x40
#define UVC_HDR_EOH            0x80

#define N_XFERS      3      // transfers in flight
#define ISO_PACKETS  4      // packets of one isochronous transfer
#define BULK_PACKETS 4      // a bulk transfer is this many packets of the endpoint's size
#define MAX_ALTS     16     // alternate settings of the streaming interface kept

// ── What probe() read from the descriptors ───────────────────────────────────

struct UvcMode {            // beside s_pub[i]: what the negotiation sends for it
    uint8_t  fmt_index;
    uint8_t  frame_index;
    uint32_t interval;      // dwDefaultFrameInterval, 100 ns units
};
struct UvcAlt {             // an alternate setting with an isochronous IN endpoint
    uint8_t  alt;
    uint8_t  ep;
    uint16_t bytes;         // a packet: wMaxPacketSize times the transactions a microframe
};

static const UsbHostApi* s_hapi = 0;

static UsbCamMode s_pub[USB_CAM_MODES_MAX];
static UvcMode    s_mode[USB_CAM_MODES_MAX];
static int        s_nmodes = 0;
static UvcAlt     s_alt[MAX_ALTS];
static int        s_nalts = 0;
static bool       s_have_vs = false;
static uint8_t    s_vs_if = 0;          // the VideoStreaming interface
static uint16_t   s_bcd = 0;            // bcdUVC of the VideoControl header
static bool       s_bulk = false;       // the streaming endpoint is a bulk one, on alternate setting 0
static uint8_t    s_bulk_ep = 0;
static uint16_t   s_bulk_mps = 0;
static uint16_t   s_vid = 0, s_pid = 0;

static bool       s_give_up = false;    // start failed for the attached camera
static bool       s_registered = false;

// ── The open stream ──────────────────────────────────────────────────────────

enum { BULK_SOF = 0, BULK_DATA, BULK_EOF };

static volatile bool s_streaming = false;
static bool       s_parked = false;     // between park() and resume()
static bool       s_claimed = false;    // the streaming interface is claimed
static UsbCamMode s_open_mode;
static uint8_t    s_alt_set = 0;        // the claimed alternate setting; 0 = the bulk endpoint's
static UsbPipe*   s_pipe[N_XFERS];
static uint32_t   s_xfer_bytes = 0;     // isochronous: one packet; bulk: one transfer
static uint8_t*   s_buf = 0;            // the frame being filled (the socket's buffer)
static uint32_t   s_cap = 0;
static uint32_t   s_len = 0;
static bool       s_skip = false;       // the frame being received is lost
static uint8_t    s_fid = 2;            // its frame ID bit; 2 = none yet
static uint8_t    s_bulk_next = BULK_SOF;
static bool       s_submit_said = false;

static uint32_t le32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// ── Frames ───────────────────────────────────────────────────────────────────

static void frame_begin(void) {
    s_len = 0;
    s_buf = s_hapi->cam_frame_begin(&s_cap);
    if (!s_buf) s_skip = true;
}

// The frame being filled is complete (ok) or lost.
static void frame_end(bool ok) {
    if (!s_buf) return;
    s_hapi->cam_frame_end(s_len, ok);
    s_buf = 0;
}

static void frame_add(const uint8_t* data, uint32_t len) {
    if (s_skip || !s_buf || len == 0) return;
    if (s_len + len > s_cap) {
        s_skip = true;                  // larger than the socket's buffer
        return;
    }
    memcpy(s_buf + s_len, data, len);
    s_len += len;
}

// The payload header at the start of a packet: bHeaderLength, bmHeaderInfo,
// then the optional presentation time (4 bytes) and clock reference (6).
static bool header_ok(const uint8_t* pl, uint32_t n) {
    if (n < 2) return false;
    const uint8_t hl = pl[0], info = pl[1];
    if (hl < 2 || hl > 12 || n < hl) return false;
    if (!(info & UVC_HDR_EOH)) return false;
    uint32_t min = 2;
    if (info & UVC_HDR_PTS) min += 4;
    if (info & UVC_HDR_SCR) min += 6;
    return hl >= min;
}

// The stream ended under the driver (the camera is gone, or its transfers
// were cancelled): no more resubmits. stop() or close() does the rest.
static void stream_lost(void) {
    s_streaming = false;
    frame_end(false);
}

// ── Isochronous payloads ─────────────────────────────────────────────────────
// Every packet starts with a payload header. A frame starts where the frame
// ID bit toggles and ends at the end-of-frame bit; a camera that sets no
// end-of-frame bit ends its frame at the next toggle. Packets carry no CRC
// retry: a damaged packet loses the frame it belongs to.

static void iso_payload(const uint8_t* pl, uint32_t n) {
    if (!header_ok(pl, n)) {
        if (n) s_skip = true;
        return;
    }
    const uint8_t  info = pl[1];
    const uint8_t* data = pl + pl[0];
    const uint32_t dlen = n - pl[0];
    if (dlen == 0) return;

    const uint8_t fid = info & UVC_HDR_FID;
    if (fid != s_fid) {
        frame_end(!s_skip);             // open at the toggle: it had no end-of-frame bit
        s_fid  = fid;
        s_skip = false;
        if (dlen < 2 || data[0] != 0xFF || data[1] != 0xD8)
            s_skip = true;              // not the start of a JPEG image
        frame_begin();
    }
    if (info & UVC_HDR_ERR) s_skip = true;
    frame_add(data, dlen);
    if (info & UVC_HDR_EOF) frame_end(!s_skip);
}

static void iso_cb(UsbPipe* p, UsbXferResult res, void*) {
    if (res == USB_XFER_NO_DEVICE || res == USB_XFER_CANCELED) {
        stream_lost();
        return;
    }
    if (s_streaming && !s_parked) {
        const uint8_t* base = s_hapi->pipe_buf(p);
        for (uint8_t i = 0; i < ISO_PACKETS; i++) {
            UsbXferResult pr = USB_XFER_ERROR;
            const uint32_t n = s_hapi->iso_packet(p, i, &pr);
            if (pr == USB_XFER_NO_DEVICE || pr == USB_XFER_CANCELED) {
                stream_lost();
                return;
            }
            if (pr == USB_XFER_TIMEOUT) continue;       // no packet in that (micro)frame
            if (pr != USB_XFER_OK) {
                s_skip = true;                          // a damaged packet
                continue;
            }
            iso_payload(base + (uint32_t)i * s_xfer_bytes, n);
        }
    }
    if (s_streaming && !s_parked) {
        if (s_hapi->flash_guard_pending()) {
            // No transfer goes out under a guarded write. The stream has a
            // gap from here to the restart (uvc_tick or resume): the frame
            // being received is lost, whichever frame the camera is in then.
            s_skip = true;
        } else if (!s_hapi->iso_submit(p, iso_cb, 0) && !s_submit_said) {
            s_submit_said = true;
            ulog("uvc: FAIL: a transfer was not taken back");
        }
    }
}

// ── Bulk payloads ────────────────────────────────────────────────────────────
// Only the first transfer of a payload starts with a header; a transfer
// shorter than its size ends the payload, and the transfer after it is a
// header again, which either ends the frame or continues it.

// A transfer that starts with a header: a frame's first. *data and *dlen
// become what follows the header.
static void bulk_sof(const uint8_t* pl, uint32_t actual, const uint8_t** data, uint32_t* dlen) {
    s_bulk_next = BULK_DATA;
    if (!header_ok(pl, actual)) {
        s_skip = true;
        return;
    }
    s_fid  = pl[1] & UVC_HDR_FID;
    s_skip = (pl[1] & UVC_HDR_ERR) != 0;
    *data += pl[0];
    *dlen -= pl[0];
    if (*dlen == 0 || s_skip) return;
    if (*dlen < 2 || (*data)[0] != 0xFF || (*data)[1] != 0xD8) {
        s_skip = true;                  // not the start of a JPEG image
        return;
    }
    if (s_buf) s_len = 0;               // the frame before it never ended: its buffer starts over
    else       frame_begin();
}

static void bulk_cb(UsbPipe* p, UsbXferResult res, uint32_t actual, void*) {
    if (res != USB_XFER_OK) {
        // The camera gone or the transfers cancelled is the stream's ordinary
        // end; any other result ends it too, and is said.
        if (s_streaming && res != USB_XFER_NO_DEVICE && res != USB_XFER_CANCELED)
            ulog("uvc: FAIL: bulk transfer result %d: the stream has ended", (int)res);
        stream_lost();
        return;
    }
    if (!s_streaming) return;

    const uint8_t* pl   = s_hapi->pipe_buf(p);
    const uint8_t* data = pl;
    uint32_t       dlen = actual;
    bool           more = true;         // the transfer's bytes still go into a frame

    if (s_bulk_next == BULK_EOF) {
        s_bulk_next = BULK_SOF;
        more = false;
        if (!header_ok(pl, actual)) {
            s_skip = true;
        } else {
            if (pl[1] & UVC_HDR_ERR) s_skip = true;
            const bool toggled = (s_fid != (pl[1] & UVC_HDR_FID));
            if (!toggled && !(pl[1] & UVC_HDR_EOF) && actual > 0) {
                s_bulk_next = BULK_DATA;            // the frame goes on
                frame_add(pl + pl[0], actual - pl[0]);
            } else {
                frame_end(!s_skip);
                more = toggled && pl[0] < actual;   // the next frame starts in this transfer
            }
        }
    }
    if (more) {
        if (s_bulk_next == BULK_SOF) bulk_sof(pl, actual, &data, &dlen);
        frame_add(data, dlen);
        if (actual < s_xfer_bytes) s_bulk_next = BULK_EOF;
    }

    if (s_streaming) {
        if (!s_hapi->pipe_submit(p, s_xfer_bytes, bulk_cb, 0) && !s_submit_said) {
            s_submit_said = true;
            ulog("uvc: FAIL: a transfer was not taken back");
        }
    }
}

// ── Negotiation ──────────────────────────────────────────────────────────────

// Size of the probe / commit structure by the camera's UVC version.
static uint16_t ctl_size(void) { return s_bcd < 0x0110 ? 26 : (s_bcd < 0x0150 ? 34 : 48); }

static bool vs_get(uint8_t req, uint8_t selector, uint8_t* c) {
    return s_hapi->control(0xA1, req, (uint16_t)(selector << 8), s_vs_if, c, ctl_size());
}

static bool vs_set(uint8_t selector, uint8_t* c) {
    return s_hapi->control(0x21, UVC_SET_CUR, (uint16_t)(selector << 8), s_vs_if, c, ctl_size());
}

// bFormatIndex, bFrameIndex and dwFrameInterval of the structure.
static void ctl_fill(uint8_t* c, const UvcMode* m) {
    c[2] = m->fmt_index;
    c[3] = m->frame_index;
    c[4] = (uint8_t)m->interval;
    c[5] = (uint8_t)(m->interval >> 8);
    c[6] = (uint8_t)(m->interval >> 16);
    c[7] = (uint8_t)(m->interval >> 24);
}

static bool ctl_is(const uint8_t* c, const UvcMode* m) {
    return c[2] == m->fmt_index && c[3] == m->frame_index && le32(c + 4) == m->interval;
}

static bool set_interface(uint8_t alt) {
    return s_hapi->control(0x01, 0x0B /*SET_INTERFACE*/, alt, s_vs_if, 0, 0);
}

// The requests usb_host_uvc sends from its stream open to its commit, in its
// order. A camera's first request is a probe GET_CUR (some cameras need it
// first); each probe SET_CUR sends the structure the GET_CUR before it
// returned with the mode's three fields put in; GET_MAX and GET_MIN are sent
// as the Windows driver sends them, their answers unused; the probe is done
// twice at most (some cameras answer the first with an error).
static bool negotiate(const UvcMode* m) {
    uint8_t c[48], t[48];
    memset(c, 0, sizeof(c));
    vs_get(UVC_GET_CUR, UVC_VS_PROBE_CONTROL, c);
    ctl_fill(c, m);
    vs_set(UVC_VS_PROBE_CONTROL, c);
    if (!vs_get(UVC_GET_CUR, UVC_VS_PROBE_CONTROL, c)) {
        ulog("uvc: FAIL: the camera did not answer the probe");
        return false;
    }
    for (int i = 0; i < 2; i++) {
        memset(t, 0, sizeof(t));
        vs_get(UVC_GET_CUR, UVC_VS_PROBE_CONTROL, t);
        ctl_fill(t, m);
        vs_set(UVC_VS_PROBE_CONTROL, t);
        vs_get(UVC_GET_CUR, UVC_VS_PROBE_CONTROL, t);
        vs_get(UVC_GET_MAX, UVC_VS_PROBE_CONTROL, t);
        vs_get(UVC_GET_MIN, UVC_VS_PROBE_CONTROL, t);
        ctl_fill(c, m);
        const bool set = vs_set(UVC_VS_PROBE_CONTROL, c);
        const bool got = vs_get(UVC_GET_CUR, UVC_VS_PROBE_CONTROL, c);
        if (!set || !got) {
            ulog("uvc: FAIL: the camera refused the mode's probe");
            return false;
        }
        if (ctl_is(c, m)) break;
    }
    ctl_fill(c, m);
    if (!vs_set(UVC_VS_COMMIT_CONTROL, c)) {
        ulog("uvc: FAIL: the camera refused the mode's commit");
        return false;
    }
    ulog("uvc: frames up to %lu B, payloads up to %lu B", (unsigned long)le32(c + 18), (unsigned long)le32(c + 22));
    return true;
}

// ── Stream open / close (the camera socket's operations) ─────────────────────

// Ends the stream's transfers and gives the interface back. present: the
// camera is still attached and takes requests.
static void stream_teardown(bool present) {
    s_streaming = false;
    s_parked    = false;
    frame_end(false);
    if (!s_alt_set && present && s_pipe[0]) {
        // Bulk: the pending transfers are cancelled and the endpoint's halt
        // cleared on both sides before the pipes go.
        s_hapi->pipe_cancel(s_pipe[0]);
        s_hapi->pipe_reset(s_pipe[0]);
    }
    for (int i = 0; i < N_XFERS; i++) {
        if (s_pipe[i]) s_hapi->pipe_close(s_pipe[i]);
        s_pipe[i] = 0;
    }
    if (s_alt_set && present) set_interface(0);     // an isochronous camera stops at alternate setting 0
    if (s_claimed) s_hapi->release_interface(s_vs_if);
    s_claimed = false;
    s_alt_set = 0;
}

static bool cam_open(const UsbCamMode* mode) {
    if (s_streaming || s_claimed) return false;
    const UvcMode* m = 0;
    for (int i = 0; i < s_nmodes && !m; i++)
        if (s_pub[i].format == mode->format && s_pub[i].w == mode->w && s_pub[i].h == mode->h) m = &s_mode[i];
    if (!m) {
        ulog("uvc: FAIL: the camera has no MJPEG %ux%u (format %u asked)", mode->w, mode->h, mode->format);
        return false;
    }

    // The endpoint: the bulk one, or the alternate setting whose packets are
    // the largest the host controller takes.
    const uint32_t in_max = s_hapi->in_packet_max();
    uint8_t  ep    = s_bulk_ep;
    uint16_t bytes = s_bulk_mps;
    s_alt_set = 0;
    if (!s_bulk) {
        int best = -1;
        for (int i = 0; i < s_nalts; i++)
            if (s_alt[i].bytes <= in_max && (best < 0 || s_alt[i].bytes >= s_alt[best].bytes)) best = i;
        if (best < 0) {
            ulog("uvc: FAIL: no alternate setting with packets of %lu B or less", (unsigned long)in_max);
            return false;
        }
        s_alt_set = s_alt[best].alt;
        ep        = s_alt[best].ep;
        bytes     = s_alt[best].bytes;
    } else if (bytes > in_max) {
        ulog("uvc: FAIL: bulk packets of %u B, the host takes %lu B", bytes, (unsigned long)in_max);
        return false;
    }

    if (!s_hapi->claim_interface(s_vs_if, s_alt_set)) return false;     // the core logged why
    s_claimed   = true;
    s_open_mode = *mode;
    // An isochronous camera is put into "not streaming" first; some need it
    // said. The answer is not checked.
    if (s_alt_set) set_interface(0);

    bool ok = negotiate(m);
    if (ok) {
        s_hapi->delay_ms(10);           // some cameras need a pause between the commit and the alternate setting
        if (s_alt_set && !set_interface(s_alt_set)) {
            ulog("uvc: FAIL: alternate setting %u refused", s_alt_set);
            ok = false;
        }
    }
    s_xfer_bytes = s_alt_set ? bytes : (uint32_t)bytes * BULK_PACKETS;
    for (int i = 0; i < N_XFERS && ok; i++) {
        s_pipe[i] = s_alt_set ? s_hapi->iso_open(ep, bytes, ISO_PACKETS)
                              : s_hapi->pipe_open(ep, bytes, s_xfer_bytes);
        if (!s_pipe[i]) {
            ulog("uvc: FAIL: transfer %d of %lu B not allocated", i, (unsigned long)(s_alt_set ? s_xfer_bytes * ISO_PACKETS : s_xfer_bytes));
            ok = false;
        }
    }
    if (ok) {
        s_buf  = 0;
        s_len  = 0;
        s_skip = false;
        s_fid  = 2;
        s_bulk_next   = BULK_SOF;
        s_submit_said = false;
        s_parked      = false;
        s_streaming   = true;
        // An isochronous stream opened while a guarded flash write is
        // pending starts without transfers: uvc_tick sends them out.
        if (!s_alt_set || !s_hapi->flash_guard_pending()) {
            for (int i = 0; i < N_XFERS && ok; i++)
                ok = s_alt_set ? s_hapi->iso_submit(s_pipe[i], iso_cb, 0)
                               : s_hapi->pipe_submit(s_pipe[i], s_xfer_bytes, bulk_cb, 0);
            if (!ok) ulog("uvc: FAIL: a transfer was not taken");
        }
    }
    if (!ok) {
        stream_teardown(true);
        return false;
    }
    ulog("uvc: streaming MJPEG %ux%u, %s packets of %u B", mode->w, mode->h,
         s_alt_set ? "isochronous" : "bulk", bytes);
    return true;
}

static void cam_close(void) {
    if (!s_claimed) return;
    stream_teardown(true);
    ulog("uvc: stream stopped");
}

static const UsbCamOps s_cam_ops = { &cam_open, &cam_close };

// ── Registry hooks ───────────────────────────────────────────────────────────

static bool uvc_probe(const UsbHostApi* api) {
    s_hapi = api;
    s_nmodes = 0;
    s_nalts  = 0;
    s_have_vs = false;
    s_vs_if = 0;
    s_bcd   = 0;
    s_bulk  = false;
    s_bulk_ep = 0;
    s_bulk_mps = 0;
    s_give_up = false;
    s_registered = false;
    s_streaming = false;
    s_parked  = false;
    s_claimed = false;
    s_alt_set = 0;
    s_buf = 0;
    for (int i = 0; i < N_XFERS; i++) s_pipe[i] = 0;

    const usb_device_desc_t* dd  = (const usb_device_desc_t*)api->device_desc();
    const usb_config_desc_t* cfg = (const usb_config_desc_t*)api->config_desc();
    if (!dd || !cfg) return false;
    s_vid = dd->idVendor;
    s_pid = dd->idProduct;

    bool    in_video = false;           // the walk is in a video interface
    uint8_t cur_sub = 0, cur_if = 0, cur_alt = 0;
    bool    have_bcd = false;
    uint8_t fmt = 0, fmt_index = 0;     // the format descriptor the walk is under; 0 = one this driver leaves
    uint8_t frame_sub = 0;              // that format's frame descriptor subtype
    const usb_standard_desc_t* d = (const usb_standard_desc_t*)cfg;
    int offset = 0;
    while ((d = usb_parse_next_descriptor(d, cfg->wTotalLength, &offset)) != 0) {
        const uint8_t* b = (const uint8_t*)d;
        if (d->bDescriptorType == USB_B_DESCRIPTOR_TYPE_INTERFACE && d->bLength >= 9) {
            const usb_intf_desc_t* i = (const usb_intf_desc_t*)d;
            in_video = (i->bInterfaceClass == USB_CLASS_VIDEO);
            cur_sub  = i->bInterfaceSubClass;
            cur_if   = i->bInterfaceNumber;
            cur_alt  = i->bAlternateSetting;
            if (in_video && cur_sub == UVC_SC_VIDEOSTREAMING && !s_have_vs) {
                s_have_vs = true;
                s_vs_if   = cur_if;
            }
            continue;
        }
        if (!in_video) continue;
        const bool in_vs = (cur_sub == UVC_SC_VIDEOSTREAMING && s_have_vs && cur_if == s_vs_if);
        if (d->bDescriptorType == UVC_CS_INTERFACE && d->bLength >= 3) {
            if (cur_sub == UVC_SC_VIDEOCONTROL && b[2] == UVC_VC_HEADER && d->bLength >= 5 && !have_bcd) {
                s_bcd    = (uint16_t)(b[3] | (b[4] << 8));
                have_bcd = true;
            } else if (in_vs && cur_alt == 0) {
                if (b[2] == UVC_VS_FORMAT_MJPEG && d->bLength >= 5) {
                    fmt = USB_CAM_FMT_MJPEG;
                    fmt_index = b[3];
                    frame_sub = UVC_VS_FRAME_MJPEG;
                } else if (b[2] == frame_sub && fmt && d->bLength >= 26) {
                    if (s_nmodes < USB_CAM_MODES_MAX) {
                        const uint32_t iv = le32(b + 21);
                        s_pub[s_nmodes].format = fmt;
                        s_pub[s_nmodes].w      = (uint16_t)(b[5] | (b[6] << 8));
                        s_pub[s_nmodes].h      = (uint16_t)(b[7] | (b[8] << 8));
                        s_pub[s_nmodes].fps    = iv ? (uint16_t)((10000000u + iv / 2) / iv) : 0;
                        s_mode[s_nmodes].fmt_index   = fmt_index;
                        s_mode[s_nmodes].frame_index = b[3];
                        s_mode[s_nmodes].interval    = iv;
                        s_nmodes++;
                    }
                } else if (b[2] >= UVC_VS_FORMAT_UNCOMP && b[2] != UVC_VS_FRAME_UNCOMP &&
                           b[2] != UVC_VS_FRAME_MJPEG && b[2] != UVC_VS_COLORFORMAT) {
                    // A descriptor of another format (uncompressed,
                    // frame-based, H.264, DV, ...), or a format descriptor
                    // too short to read: what follows is not a mode of this
                    // driver's.
                    fmt = 0;
                    frame_sub = 0;
                }
            }
        } else if (d->bDescriptorType == USB_B_DESCRIPTOR_TYPE_ENDPOINT && in_vs && d->bLength >= 7) {
            const usb_ep_desc_t* e = (const usb_ep_desc_t*)d;
            if (!USB_EP_DESC_GET_EP_DIR(e)) continue;
            if (USB_EP_DESC_GET_XFERTYPE(e) == USB_TRANSFER_TYPE_ISOC) {
                if (s_nalts < MAX_ALTS && cur_alt != 0) {
                    s_alt[s_nalts].alt   = cur_alt;
                    s_alt[s_nalts].ep    = e->bEndpointAddress;
                    s_alt[s_nalts].bytes = (uint16_t)(USB_EP_DESC_GET_MPS(e) * (USB_EP_DESC_GET_MULT(e) + 1));
                    s_nalts++;
                }
            } else if (USB_EP_DESC_GET_XFERTYPE(e) == USB_TRANSFER_TYPE_BULK && cur_alt == 0 && !s_bulk) {
                s_bulk     = true;
                s_bulk_ep  = e->bEndpointAddress;
                s_bulk_mps = USB_EP_DESC_GET_MPS(e);
            }
        }
    }
    if (!s_have_vs) return false;
    api->log(">>> Camera detected (UVC) - driver starting.");
    return true;
}

static bool uvc_want(void) { return !s_give_up; }

// The modes found, in log lines of at most 90 characters each.
static void log_modes(void) {
    static const char head[] = "uvc: MJPEG";
    char line[92];
    memcpy(line, head, sizeof(head));
    int len = (int)sizeof(head) - 1;
    int listed = 0;
    for (int i = 0; i < s_nmodes; i++) {
        char item[24];
        const int il = snprintf(item, sizeof(item), " %ux%u@%u", s_pub[i].w, s_pub[i].h, s_pub[i].fps);
        if (len + il >= (int)sizeof(line)) {
            ulog("%s", line);
            len = (int)sizeof(head) - 1;
        }
        memcpy(line + len, item, (size_t)il + 1);
        len += il;
        listed++;
    }
    if (listed) ulog("%s", line);
}

static bool uvc_start(const UsbHostApi* api) {
    if (s_registered) return true;
    if (s_nmodes == 0) {
        api->log("uvc: FAIL: no MJPEG mode");
        s_give_up = true;
        return false;
    }
    if (!s_bulk && s_nalts == 0) {
        api->log("uvc: FAIL: no streaming endpoint");
        s_give_up = true;
        return false;
    }
    if (!api->cam_register(&s_cam_ops, s_pub, s_nmodes)) {
        api->log("uvc: FAIL: the camera socket is taken, or this firmware has none");
        s_give_up = true;
        return false;
    }
    s_registered = true;
    api->log("uvc: VID %04X PID %04X, UVC %x.%02x, %d modes, %s", s_vid, s_pid, s_bcd >> 8, s_bcd & 0xFF,
             s_nmodes, s_bulk ? "bulk" : "isochronous");
    log_modes();
    return true;
}

static void uvc_stop(const UsbHostApi* api, bool dev_present) {
    if (s_claimed) stream_teardown(dev_present);
    if (s_registered) api->cam_unregister();
    s_registered = false;
}

static int uvc_busy(void) {
    if (!s_alt_set || !s_hapi) return 0;
    int n = 0;
    for (int i = 0; i < N_XFERS; i++)
        if (s_pipe[i] && s_hapi->pipe_in_flight(s_pipe[i])) n++;
    return n;
}

// The transfers in flight end by themselves within their packets' frames;
// their callbacks do not resubmit while parked.
static void uvc_park(void) {
    if (!s_streaming || !s_alt_set) return;
    s_parked = true;
    frame_end(false);
    s_fid = 2;
}

// Every idle transfer of an isochronous stream goes out again.
static void iso_restart(void) {
    for (int i = 0; i < N_XFERS; i++) {
        if (!s_pipe[i] || s_hapi->pipe_in_flight(s_pipe[i])) continue;
        if (!s_hapi->iso_submit(s_pipe[i], iso_cb, 0) && !s_submit_said) {
            s_submit_said = true;
            ulog("uvc: FAIL: a transfer was not taken back");
        }
    }
}

static void uvc_resume(void) {
    s_parked = false;
    if (s_streaming && s_alt_set) iso_restart();
}

// A callback that found a flash write pending did not resubmit. When that
// write ended before usb_task had parked the driver, no resume() follows:
// the idle transfers go out again from here.
static void uvc_tick(const UsbHostApi* api) {
    if (s_streaming && s_alt_set && !s_parked && !api->flash_guard_pending()) iso_restart();
}

static void uvc_status(char* out, uint32_t n) {
    if (s_streaming) snprintf(out, n, "MJPEG %ux%u", s_open_mode.w, s_open_mode.h);
    else             snprintf(out, n, "camera");
}

extern "C" const UsbDriverDesc usbdrv_ops = {
    USB_DRIVER_ABI_VERSION,
    "uvc",
    &uvc_probe,
    &uvc_want,
    &uvc_start,
    &uvc_stop,
    &uvc_busy,
    &uvc_park,
    &uvc_resume,
    &uvc_tick,
    &uvc_status,
};
