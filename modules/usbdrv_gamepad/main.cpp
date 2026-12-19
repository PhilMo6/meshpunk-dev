// Dynamic USB driver: GAMEPAD — HID + Xbox family, descriptor/table driven.
//
// Four protocol backends behind ONE shared engine (fields -> normalization
// -> semantic events -> rules -> routing); probe picks by interface triple:
//   HID     03/00/*  report descriptor parsed into the field table
//                     (generic pads, DS4/DualSense, 8BitDo D-input mode;
//                     DualShock 3 gets a wake SET_REPORT quirk)
//   XUSB    FF/5D/01  wired Xbox 360 protocol — genuine pads, most clones,
//                     8BitDo dongles in XInput mode. No handshake; field
//                     table FABRICATED from the fixed, documented layout.
//   XUSB-W  FF/5D/81  Microsoft Xbox 360 wireless receiver, player 1
//                     (wired frames nested at +4; presence messages).
//   GIP     FF/47/D0  wired Xbox One / Series — power-on handshake, input
//                     msg 0x20, guide button via msg 0x07 (+ ack).
//
// For HID, pads whose descriptor can't be parsed are REJECTED with the
// reason logged; there is deliberately no heuristic fallback.
//
// The engine is shared (src/hid/): hid_rdesc.h parses the HID report
// descriptor into the field table; hid_pad.h gives every control its role
// (the pad's layout), extracts and normalizes the fields, sends the Gamepad
// app's events, evaluates the rules and routes the codes. This file keeps
// the transport: the four backends' framing, the Xbox modes' fabricated
// tables, their layout and handshakes, the pipes, the reader of the Gamepad
// app's files, and the sink (hid_sink.h) that hands hid_pad's output to the
// UsbHostApi.
//
// The Gamepad app's files (pads, mypads, mapping, defaults; their format in
// hid_pad.h) are read from the app's folder, L: first, then S:, at every
// attach. A HID pad's layout is found by its vendor and product; the Xbox
// modes give their own. When the app changes its files while the pad runs it
// sends "reload" over the command channel (_usb_drv_write -> api->command)
// and pad_tick reads them again (pad_cmd_check).

#include <string.h>
#include <stdio.h>
#include "usb_shim.h"
#include "../../src/usb/usb_driver_abi.h"
#include "../../src/hid/hid_pad.h"

extern "C" const UsbDriverDesc usbdrv_ops;   // self — for publish(), command(), file_*()

#define ulog(...) do { if (s_hapi) s_hapi->log(__VA_ARGS__); } while (0)

#define HID_DESC_TYPE   0x21

struct PadProfile {
    bool     valid;
    uint8_t  ifnum;
    uint8_t  ep;          // interrupt IN
    uint16_t mps;
    uint8_t  ep_out;      // interrupt OUT (0 = none; LED/handshake/acks)
    uint16_t mps_out;
};
static PadProfile s_prof;

// Protocol backend, chosen by probe from the interface triple.
enum {
    MODE_HID = 0,     // report-descriptor driven
    MODE_XUSB,        // wired Xbox 360 protocol (clones, XInput dongles)
    MODE_XUSB_W,      // Xbox 360 wireless receiver (player 1)
    MODE_GIP,         // wired Xbox One / Series
};
static uint8_t  s_mode = MODE_HID;
static bool     s_ds3  = false;     // DualShock 3 wake quirk (054C:0268)
static uint16_t s_vid  = 0;         // the device descriptor's, the pad's identity
static uint16_t s_pid  = 0;

// ── Runtime ──────────────────────────────────────────────────────────────────

static const UsbHostApi* s_hapi = 0;
static UsbPipe*          s_pipe = 0;
static volatile bool     s_on   = false;

// The pad: field table (parsed, or fabricated for the Xbox modes), rules and
// state (src/hid/hid_pad.h).
static HidPad   s_pad;

static uint8_t  s_rdesc[HID_RDESC_BYTES_MAX];
static uint16_t s_rdesc_len = 0;

// The command channel's last blob (cap 256 + NUL) and the seq already
// handled.
#define PAD_CMD_MAX  256
static uint8_t  s_cmd[PAD_CMD_MAX + 1];
static uint32_t s_cmd_seq = 0;

// The Gamepad app's folder: the first of these that holds its pads file.
static const char* const kAppDirs[2] = {
    "L:/lua/apps/Games/Gamepad", "S:/meshpunk/apps/Games/Gamepad",
};
static const char* s_app_dir = 0;

#define PAD_LINE_MAX 320
static char    s_line[PAD_LINE_MAX];
static uint8_t s_chunk[128];
static char    s_path[96];

// ── The sink: hid_pad's output to this driver's UsbHostApi ───────────────────
// log is set to the api's log at probe; a pad sends no pointer state.

static void sink_key(void*, uint8_t code, bool pressed) { s_hapi->input_key(code, pressed); }
static void sink_set_held(void*, const bool held[128], int n) { s_hapi->input_set_held(held, n); }
static void sink_nav(void*, int up, int down, int left, int right, int click) {
    s_hapi->input_nav(up, down, left, right, click);
}
static bool sink_module_active(void*) { return s_hapi->input_module_active(); }
static uint32_t sink_ticks_ms(void*) { return s_hapi->ticks_ms(); }
static void sink_event(void*, const uint8_t* e, uint32_t n) { s_hapi->publish(&usbdrv_ops, e, n); }

static HidSink s_sink = {
    0, &sink_key, &sink_set_held, &sink_nav, 0, &sink_module_active,
    &sink_ticks_ms, &sink_event, 0,
};

// ── Fabricated field tables (Xbox modes) ─────────────────────────────────────
// Layouts are fixed and documented (Linux xpad lineage) — no descriptor to
// parse. The button numbers shared by all Xbox modes are the role numbers
// (hid_pad.h): A=1 B=2 X=3 Y=4 LB=5 RB=6 Back/View=7 Start/Menu=8 LStick=9
// RStick=10 Guide=11 DUp=12 DDown=13 DLeft=14 DRight=15. Dpad = 4 buttons
// (bits), so diagonals are naturally two-held. Stick axes reuse the GD
// usages (LX/LY=X/Y, RX/RY=Z/Rz, LT/RT=Rx/Ry). kLayoutXbox gives the roles.

static int s_guide_fidx = -1;   // GIP: guide lives in msg 0x07 (HID_FLD_EXT)

static const char kLayoutXbox[] =
    "B1=SOUTH B2=EAST B3=WEST B4=NORTH B5=L1 B6=R1 B7=SELECT B8=START B9=L3 B10=R3 B11=HOME "
    "B12=UP B13=DOWN B14=LEFT B15=RIGHT A30=LX A31=LY A32=RX A35=RY A33=LT A34=RT";

static HidField* fab_add(uint8_t kind, uint8_t id, uint16_t bit_off,
                         uint8_t bit_size, int32_t lmin, int32_t lmax,
                         uint8_t flags) {
    if (s_pad.tab.nfields >= HID_RDESC_MAX_FIELDS) return 0;
    HidField* f = &s_pad.tab.fields[s_pad.tab.nfields++];
    f->kind = kind; f->rep_id = 0; f->bit_size = bit_size; f->id = id;
    f->flags = flags; f->app = 0; f->bit_off = bit_off; f->lmin = lmin; f->lmax = lmax;
    return f;
}
static void fab_btn(uint8_t id, uint16_t byte, uint8_t bit) {
    fab_add(HID_FK_BTN, id, (uint16_t)(byte * 8 + bit), 1, 0, 1, 0);
}
static void fab_axis(uint8_t usage, uint16_t byte, uint8_t bits,
                     int32_t lmin, int32_t lmax, uint8_t flags) {
    fab_add(HID_FK_AXIS, usage, (uint16_t)(byte * 8), bits, lmin, lmax, flags);
}

// Wired Xbox 360 input report (msg type 0x00, length 0x14) — identical
// payload is nested at +4 by the wireless receiver.
static void fab_xusb(void) {
    s_pad.tab.nfields = 0; s_pad.tab.has_repid = false; s_guide_fidx = -1;
    fab_btn(12, 2, 0); fab_btn(13, 2, 1);            // dpad up, down
    fab_btn(14, 2, 2); fab_btn(15, 2, 3);            // dpad left, right
    fab_btn( 8, 2, 4); fab_btn( 7, 2, 5);            // start, back
    fab_btn( 9, 2, 6); fab_btn(10, 2, 7);            // stick clicks
    fab_btn( 5, 3, 0); fab_btn( 6, 3, 1);            // LB, RB
    fab_btn(11, 3, 2);                               // guide
    fab_btn( 1, 3, 4); fab_btn( 2, 3, 5);            // A, B
    fab_btn( 3, 3, 6); fab_btn( 4, 3, 7);            // X, Y
    fab_axis(0x33, 4, 8, 0, 255, 0);                 // LT -> Rx
    fab_axis(0x34, 5, 8, 0, 255, 0);                 // RT -> Ry
    fab_axis(0x30,  6, 16, -32768, 32767, 0);        // LX -> X
    fab_axis(0x31,  8, 16, -32768, 32767, HID_FLD_INV);  // LY -> Y (up-positive)
    fab_axis(0x32, 10, 16, -32768, 32767, 0);            // RX -> Z
    fab_axis(0x35, 12, 16, -32768, 32767, HID_FLD_INV);  // RY -> Rz
}

// Xbox One / Series GIP input report (msg type 0x20).
static void fab_gip(void) {
    s_pad.tab.nfields = 0; s_pad.tab.has_repid = false;
    fab_btn( 8, 4, 2); fab_btn( 7, 4, 3);            // menu, view
    fab_btn( 1, 4, 4); fab_btn( 2, 4, 5);            // A, B
    fab_btn( 3, 4, 6); fab_btn( 4, 4, 7);            // X, Y
    fab_btn(12, 5, 0); fab_btn(13, 5, 1);            // dpad up, down
    fab_btn(14, 5, 2); fab_btn(15, 5, 3);            // dpad left, right
    fab_btn( 5, 5, 4); fab_btn( 6, 5, 5);            // LB, RB
    fab_btn( 9, 5, 6); fab_btn(10, 5, 7);            // stick clicks
    HidField* g = fab_add(HID_FK_BTN, 11, 0, 1, 0, 1, HID_FLD_EXT);   // guide (msg 0x07)
    s_guide_fidx = g ? (int)(g - s_pad.tab.fields) : -1;
    fab_axis(0x33,  6, 16, 0, 1023, 0);                  // LT -> Rx (10-bit)
    fab_axis(0x34,  8, 16, 0, 1023, 0);                  // RT -> Ry
    fab_axis(0x30, 10, 16, -32768, 32767, 0);            // LX -> X
    fab_axis(0x31, 12, 16, -32768, 32767, HID_FLD_INV);  // LY -> Y
    fab_axis(0x32, 14, 16, -32768, 32767, 0);            // RX -> Z
    fab_axis(0x35, 16, 16, -32768, 32767, HID_FLD_INV);  // RY -> Rz
}

// One-shot interrupt-OUT send (LED / handshake / acks). Synchronous — the
// pipe layer self-pumps in usb_task context. Tolerated-fail, logged.
static UsbPipe* s_pipe_out = 0;

static bool out_send(const uint8_t* d, uint32_t n, const char* what) {
    if (!s_pipe_out) return false;
    memcpy(s_hapi->pipe_buf(s_pipe_out), d, n);
    if (s_hapi->pipe_xfer(s_pipe_out, n, 250) != USB_XFER_OK) {
        ulog("pad: %s send failed", what);
        return false;
    }
    return true;
}

// GIP ack for a guide-button message that requested one (xpad lineage) —
// unacked, some firmwares re-send the message forever.
static void gip_ack_guide(uint8_t seq) {
    uint8_t ack[13] = { 0x01, 0x20, seq, 0x09, 0x00, 0x07, 0x20, 0x02,
                        0x00, 0x00, 0x00, 0x00, 0x00 };
    out_send(ack, sizeof(ack), "gip ack");
}

static void pad_report(const uint8_t* r, uint32_t len) {
    if (len > 64) len = 64;

    // ── Mode framing: locate the input payload / handle side messages ──
    const uint8_t* p    = r;
    uint32_t      plen  = len;
    bool          extract = true;
    if (s_mode == MODE_XUSB) {
        // Type 0x00 = input; anything else (LED echo etc.) is ignored.
        if (len < 14 || r[0] != 0x00 || r[1] < 0x13) return;
    } else if (s_mode == MODE_XUSB_W) {
        if (len >= 2 && r[0] == 0x08) {               // presence change
            if (r[1] & 0x80) {
                ulog("pad: controller connected");
            } else {
                ulog("pad: controller disconnected");
                hid_pad_all_up(&s_pad, &s_sink);
            }
            return;
        }
        // Wired-format input frame nested at +4 when byte1 bit0 is set.
        if (len < 18 || r[0] != 0x00 || !(r[1] & 0x01)) return;
        p = r + 4; plen = len - 4;
        if (p[0] != 0x00 || p[1] < 0x13) return;
    } else if (s_mode == MODE_GIP) {
        if (len >= 5 && r[0] == 0x07) {               // guide button message
            if (r[1] == 0x30) gip_ack_guide(r[2]);
            hid_pad_set_state(&s_pad, s_guide_fidx, (uint8_t)(r[4] & 1), &s_sink);
            extract = false;    // no payload, but re-evaluate rules below
        } else if (len < 18 || r[0] != 0x20) {
            return;
        }
    }

    // Extract every field (an event per state change), then the rules.
    uint8_t        rep_id;
    const uint8_t* pay;
    uint32_t       paylen;
    if (extract && hid_report_split(&s_pad.tab, p, plen, &rep_id, &pay, &paylen))
        hid_pad_extract(&s_pad, rep_id, pay, paylen, &s_sink);
    hid_pad_eval(&s_pad, &s_sink);
}

// ── The Gamepad app's files ──────────────────────────────────────────────────

// The app's folder into s_app_dir: L: first, then S:. False (logged) when
// neither holds its pads file.
static bool app_dir_find(const UsbHostApi* api) {
    s_app_dir = 0;
    for (int k = 0; k < 2; k++) {
        snprintf(s_path, sizeof(s_path), "%s/pads", kAppDirs[k]);
        if (api->file_open(&usbdrv_ops, s_path)) {
            api->file_close(&usbdrv_ops);
            s_app_dir = kAppDirs[k];
            return true;
        }
    }
    ulog("gamepad: the Gamepad app's files are on neither drive (Games/Gamepad/pads)");
    return false;
}

// hid_pad's reader (HidPadReadFn): every line of the app's file `name` to
// fn. A line longer than PAD_LINE_MAX - 1 characters is skipped, logged.
static bool app_file_lines(void* rctx, const char* name, void (*fn)(void*, const char*), void* fctx) {
    const UsbHostApi* api = (const UsbHostApi*)rctx;
    snprintf(s_path, sizeof(s_path), "%s/%s", s_app_dir, name);
    if (!api->file_open(&usbdrv_ops, s_path)) return false;
    int  n = 0;
    bool over = false;
    for (;;) {
        const int32_t r = api->file_read(&usbdrv_ops, s_chunk, sizeof(s_chunk));
        if (r <= 0) break;
        for (int32_t i = 0; i < r; i++) {
            const char c = (char)s_chunk[i];
            if (c == '\n') {
                if (over) {
                    ulog("gamepad: %s: a line over %d characters skipped", name, PAD_LINE_MAX - 1);
                } else {
                    s_line[n] = 0;
                    fn(fctx, s_line);
                }
                n = 0;
                over = false;
            } else if (n < PAD_LINE_MAX - 1) {
                s_line[n++] = c;
            } else {
                over = true;
            }
        }
    }
    if (n && !over) {
        s_line[n] = 0;
        fn(fctx, s_line);
    }
    api->file_close(&usbdrv_ops);
    return true;
}

// The pad's roles and rules (hid_pad_setup): a HID pad's layout by its
// identity, the Xbox modes' kLayoutXbox.
static void pad_setup(const UsbHostApi* api) {
    const bool files = app_dir_find(api);
    hid_pad_setup(&s_pad, files ? app_file_lines : 0, (void*)api, "USB", s_vid, s_pid,
                  s_mode == MODE_HID ? 0 : kLayoutXbox, "XBOX", &s_sink, "gamepad");
}

// ── Report pipe ──────────────────────────────────────────────────────────────

static void pad_pipe_cb(UsbPipe* p, UsbXferResult res, uint32_t actual, void*) {
    if (res == USB_XFER_OK && actual >= 1)
        pad_report(s_hapi->pipe_buf(p), actual);
    if (s_on && !s_hapi->flash_guard_pending()
             && res != USB_XFER_NO_DEVICE
             && res != USB_XFER_CANCELED) {
        if (!s_hapi->pipe_submit(p, s_prof.mps, pad_pipe_cb, 0))
            ulog("pad: resubmit failed");
    }
}

// ── Lifecycle ────────────────────────────────────────────────────────────────

static bool pad_probe(const UsbHostApi* api) {
    s_hapi = api;
    s_sink.log = api->log;
    memset(&s_prof, 0, sizeof(s_prof));
    s_on = false;
    hid_pad_begin(&s_pad);
    s_rdesc_len = 0;
    s_mode = MODE_HID;
    s_ds3  = false;
    s_vid  = 0;
    s_pid  = 0;
    s_guide_fidx = -1;
    if (s_pipe)     { api->pipe_close(s_pipe);     s_pipe = 0; }
    if (s_pipe_out) { api->pipe_close(s_pipe_out); s_pipe_out = 0; }

    const usb_config_desc_t* cfg = (const usb_config_desc_t*)api->config_desc();
    if (!cfg) return false;

    // Walk the interfaces; the FIRST one that classifies to a backend and
    // has an interrupt-IN endpoint wins. The same interface's interrupt-OUT
    // (either side of the IN in declaration order) is kept for LED /
    // handshake / ack sends.
    int      cur_mode    = -1;
    int      sel_mode    = -1;
    uint8_t  cur_if      = 0;
    uint16_t cur_rdesc   = 0;
    uint8_t  cur_out     = 0;
    uint16_t cur_out_mps = 0;
    const usb_standard_desc_t* d = (const usb_standard_desc_t*)cfg;
    int offset = 0;
    while ((d = usb_parse_next_descriptor(d, cfg->wTotalLength, &offset)) != 0) {
        if (d->bDescriptorType == USB_B_DESCRIPTOR_TYPE_INTERFACE) {
            const usb_intf_desc_t* i = (const usb_intf_desc_t*)d;
            cur_mode = -1;
            if (i->bAlternateSetting == 0) {
                uint8_t c = i->bInterfaceClass;
                uint8_t s = i->bInterfaceSubClass;
                uint8_t pr = i->bInterfaceProtocol;
                // HID, NON-boot subclass (keyboards/mice claim subclass 1).
                if      (c == USB_CLASS_HID && s == 0)          cur_mode = MODE_HID;
                else if (c == 0xFF && s == 0x5D && pr == 0x01)  cur_mode = MODE_XUSB;
                else if (c == 0xFF && s == 0x5D && pr == 0x81)  cur_mode = MODE_XUSB_W;
                else if (c == 0xFF && s == 0x47 && pr == 0xD0)  cur_mode = MODE_GIP;
            }
            cur_if = i->bInterfaceNumber;
            cur_rdesc = 0;
            cur_out = 0;
            cur_out_mps = 0;
        } else if (d->bDescriptorType == HID_DESC_TYPE && cur_mode == MODE_HID) {
            // HID class descriptor: [6] = report desc type, [7..8] = length.
            const uint8_t* hb = (const uint8_t*)d;
            if (hb[0] >= 9 && hb[6] == 0x22 && cur_rdesc == 0)
                cur_rdesc = (uint16_t)(hb[7] | ((uint16_t)hb[8] << 8));
        } else if (d->bDescriptorType == USB_B_DESCRIPTOR_TYPE_ENDPOINT) {
            const usb_ep_desc_t* e = (const usb_ep_desc_t*)d;
            if (USB_EP_DESC_GET_XFERTYPE(e) == USB_TRANSFER_TYPE_INTR) {
                uint16_t mps = USB_EP_DESC_GET_MPS(e);
                if (mps > 64) mps = 64;
                if (USB_EP_DESC_GET_EP_DIR(e) != 0) {          // interrupt IN
                    if (!s_prof.valid && cur_mode >= 0) {
                        s_prof.valid   = true;
                        sel_mode       = cur_mode;
                        s_prof.ifnum   = cur_if;
                        s_prof.ep      = e->bEndpointAddress;
                        s_prof.mps     = mps;
                        s_prof.ep_out  = cur_out;
                        s_prof.mps_out = cur_out_mps;
                        s_rdesc_len    = cur_rdesc;
                    }
                } else {                                        // interrupt OUT
                    if (!s_prof.valid) {
                        cur_out = e->bEndpointAddress;
                        cur_out_mps = mps;
                    } else if (cur_if == s_prof.ifnum && !s_prof.ep_out) {
                        s_prof.ep_out  = e->bEndpointAddress;
                        s_prof.mps_out = mps;
                    }
                }
            }
        }
    }
    if (!s_prof.valid) return false;
    s_mode = (uint8_t)sel_mode;

    static const char* kModeName[4] = {
        "HID", "XUSB (Xbox 360 wired)",
        "XUSB-W (360 wireless receiver)", "GIP (Xbox One/Series)",
    };
    ulog("  gamepad: IF %u %s ep %02X mps %u out %02X",
         s_prof.ifnum, kModeName[s_mode], s_prof.ep, s_prof.mps, s_prof.ep_out);

    const usb_device_desc_t* dd = (const usb_device_desc_t*)api->device_desc();
    if (dd) {
        s_vid = dd->idVendor;
        s_pid = dd->idProduct;
    }

    if (s_mode == MODE_HID) {
        // Descriptor-driven, strictly: no descriptor -> no driver.
        if (s_rdesc_len == 0 || s_rdesc_len > HID_RDESC_BYTES_MAX) {
            ulog("gamepad: REJECTED - report descriptor length %u unusable",
                 s_rdesc_len);
            s_prof.valid = false;
            return false;
        }
        if (!api->control(0x81, 0x06 /*GET_DESCRIPTOR*/, 0x2200, s_prof.ifnum,
                          s_rdesc, s_rdesc_len)) {
            ulog("gamepad: REJECTED - report descriptor fetch failed");
            s_prof.valid = false;
            return false;
        }
        const char* err = "?";
        if (!hid_rdesc_parse(&s_pad.tab, s_rdesc, s_rdesc_len, &err)) {
            ulog("gamepad: REJECTED - descriptor parse: %s", err);
            s_prof.valid = false;
            return false;
        }
        // DualShock 3: enumerates HID but streams nothing until woken.
        s_ds3 = dd && s_vid == 0x054C && s_pid == 0x0268;
        if (s_ds3) ulog("gamepad: DualShock 3 - wake quirk armed");
    } else if (s_mode == MODE_GIP) {
        fab_gip();      // fixed layout — nothing to fetch
    } else {
        fab_xusb();     // wired 360 layout (also nested by the receiver)
    }
    hid_pad_log_fields(&s_pad, &s_sink, "gamepad");

    // Runtime field state: buttons up, hats centered, axes await rest.
    hid_pad_fields_ready(&s_pad);

    // Roles and rules from the Gamepad app's files.
    pad_setup(api);
    // A blob written before this attach is not a new reload: the files have
    // just been read.
    api->command(&usbdrv_ops, s_cmd, PAD_CMD_MAX, &s_cmd_seq);
    return true;
}

static bool pad_want(void) { return s_prof.valid; }

static bool pad_start(const UsbHostApi* api) {
    if (s_on) return true;
    if (!api->claim_interface(s_prof.ifnum, 0)) {
        s_prof.valid = false;
        return false;
    }
    if (s_mode == MODE_HID) {
        if (!api->control(0x21, 0x0A /*SET_IDLE*/, 0, s_prof.ifnum, 0, 0))
            ulog("pad SET_IDLE failed (continuing)");
        if (s_ds3) {
            // Magic SET_REPORT(0xF4): DS3 streams nothing until it arrives.
            uint8_t wake[4] = { 0x42, 0x0C, 0x00, 0x00 };
            if (!api->control(0x21, 0x09 /*SET_REPORT*/, 0x03F4,
                              s_prof.ifnum, wake, 4))
                ulog("pad: DS3 wake failed");
        }
    }

    s_pipe = api->pipe_open(s_prof.ep, s_prof.mps, s_prof.mps);
    if (!s_pipe) {
        ulog("pad pipe alloc failed");
        api->release_interface(s_prof.ifnum);
        s_prof.valid = false;
        return false;
    }
    if (s_prof.ep_out && s_mode != MODE_HID) {
        uint16_t m = s_prof.mps_out ? s_prof.mps_out : 32;
        s_pipe_out = api->pipe_open(s_prof.ep_out, m, m);
        if (!s_pipe_out) ulog("pad: OUT pipe alloc failed (LED/handshake off)");
    }
    s_on = true;
    if (!api->pipe_submit(s_pipe, s_prof.mps, pad_pipe_cb, 0)) {
        ulog("pad submit failed");
        s_on = false;
        api->pipe_close(s_pipe); s_pipe = 0;
        if (s_pipe_out) { api->pipe_close(s_pipe_out); s_pipe_out = 0; }
        api->release_interface(s_prof.ifnum);
        s_prof.valid = false;
        return false;
    }

    // Mode handshakes — sent AFTER the IN loop is armed so nothing is missed.
    if (s_mode == MODE_XUSB) {
        static const uint8_t led[3] = { 0x01, 0x03, 0x06 };   // player-1 steady
        out_send(led, sizeof(led), "led");
    } else if (s_mode == MODE_XUSB_W) {
        // Ask the receiver to announce an already-synced controller.
        static const uint8_t inq[12] = { 0x08, 0x00, 0x0F, 0xC0 };
        out_send(inq, sizeof(inq), "presence inquiry");
    } else if (s_mode == MODE_GIP) {
        // GIP power-on — the controller is silent until it gets this.
        static const uint8_t on[5] = { 0x05, 0x20, 0x00, 0x01, 0x00 };
        out_send(on, sizeof(on), "gip power-on");
    }
    ulog(">>> Gamepad ready.");
    return true;
}

static void pad_stop(const UsbHostApi* api, bool) {
    s_on = false;
    if (s_pipe)     { api->pipe_close(s_pipe);     s_pipe = 0; }
    if (s_pipe_out) { api->pipe_close(s_pipe_out); s_pipe_out = 0; }
    api->release_interface(s_prof.ifnum);
    hid_pad_all_up(&s_pad, &s_sink);
    ulog("Gamepad stopped.");
}

static int pad_busy(void) {
    return (s_pipe && s_hapi) ? s_hapi->pipe_in_flight(s_pipe) : 0;
}

static void pad_park(void) {
    if (s_pipe && s_hapi) s_hapi->pipe_cancel(s_pipe);
}

static void pad_resume(void) {
    if (!s_pipe || !s_hapi) return;
    if (s_hapi->pipe_in_flight(s_pipe)) return;
    s_hapi->pipe_reset(s_pipe);
    if (!s_hapi->pipe_submit(s_pipe, s_prof.mps, pad_pipe_cb, 0))
        ulog("pad: resume resubmit failed");
}

// A new blob "reload" on the command channel: the Gamepad app changed its
// files (the mapping, mypads). The pad releases what it holds, reads them
// again and applies them to the controls as they are now.
static void pad_cmd_check(const UsbHostApi* api) {
    uint32_t seq = 0;
    uint32_t n = api->command(&usbdrv_ops, s_cmd, PAD_CMD_MAX, &seq);
    if (seq == s_cmd_seq) return;
    s_cmd_seq = seq;
    if (n != 6 || memcmp(s_cmd, "reload", 6) != 0) return;
    hid_pad_all_up(&s_pad, &s_sink);
    pad_setup(api);
    hid_pad_eval(&s_pad, &s_sink);
}

static void pad_tick(const UsbHostApi* api) {
    pad_cmd_check(api);
    hid_pad_tick(&s_pad, &s_sink);
}

static void pad_status(char* out, uint32_t n) {
    static const char* m[4] = { "hid", "x360", "x360w", "gip" };
    snprintf(out, n, "%s %04X:%04X, layout %s, %d rules from the %s", m[s_mode], (unsigned)s_vid,
             (unsigned)s_pid, s_pad.layout[0] ? s_pad.layout : "none", s_pad.nrules,
             s_pad.defaults ? "defaults" : "mapping");
}

extern "C" const UsbDriverDesc usbdrv_ops = {
    USB_DRIVER_ABI_VERSION,
    "gamepad",
    &pad_probe,
    &pad_want,
    &pad_start,
    &pad_stop,
    &pad_busy,
    &pad_park,
    &pad_resume,
    &pad_tick,
    &pad_status,
};
