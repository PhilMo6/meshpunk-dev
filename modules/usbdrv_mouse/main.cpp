// Dynamic USB driver: HID MOUSE on a boot-mouse interface (match 03/01/02).
//
// At probe the driver reads the interface's report descriptor
// (src/hid/hid_rdesc.h). When it gives the mouse report a wheel and that
// report fits the endpoint's packets, the mouse runs in report protocol and
// its reports are decoded by those fields; otherwise it runs in boot
// protocol, the protocol every boot mouse
// declares, whose report is [0]=buttons (bit0 L, bit1 R, bit2 M), [1]=dx,
// [2]=dy (both int8), [3]=wheel (int8, when the report has a fourth byte).
// The log names the protocol and, for boot, the reason. Decoding is
// src/hid/hid_mouse.h.
//
// Every report goes to the firmware through the pointer socket
// (input_pointer): motion, wheel, buttons. The firmware decides what it does
// (the cursor in the UI; in a running module, the trackball's motion and
// click plus key 0x95 for the right button). The first report's length is
// logged once per device (the USB Host log). Calls the pointer socket, so it
// declares USB_DRIVER_ABI_POINTER.
//
// Flash-guard: interrupt-IN loop → busy/park/resume, same discipline as the
// keyboard driver. Stop/unplug releases held buttons (no stuck edges).

#include <string.h>
#include <stdio.h>
#include "usb_shim.h"
#include "../../src/usb/usb_driver_abi.h"
#include "../../src/hid/hid_mouse.h"

#define ulog(...) do { if (s_hapi) s_hapi->log(__VA_ARGS__); } while (0)

#define HID_DESC_TYPE   0x21

struct MouseProfile {
    bool     valid;
    uint8_t  ifnum;
    uint8_t  ep;
    uint16_t mps;
};
static MouseProfile s_prof;

static const UsbHostApi* s_hapi  = 0;
static UsbPipe*          s_pipe  = 0;
static volatile bool     s_on    = false;
static bool              s_len_logged = false;   // the report length was logged

// The decoder, and the descriptor it was set up from (probe only).
static HidMouse  s_mouse;
static HidRdesc  s_rd;
static uint8_t   s_rdesc[HID_RDESC_BYTES_MAX];
static uint16_t  s_rdesc_len = 0;

// ── The sink: hid_mouse's output to this driver's UsbHostApi ─────────────────
// Only pointer is called; log is set to the api's log at probe.

static void sink_pointer(void*, int dx, int dy, int wheel, uint32_t buttons) {
    s_hapi->input_pointer(dx, dy, wheel, buttons);
}

static HidSink s_sink = { 0, 0, 0, 0, &sink_pointer, 0, 0, 0, 0 };

// ── Report handling ──────────────────────────────────────────────────────────

static void mouse_report(const uint8_t* r, uint32_t len) {
    if (!s_len_logged) {
        s_len_logged = true;
        ulog("mouse: report %u bytes", (unsigned)len);
    }
    hid_mouse_report(&s_mouse, r, len, &s_sink);
}

static void mouse_pipe_cb(UsbPipe* p, UsbXferResult res, uint32_t actual, void*) {
    if (res == USB_XFER_OK && actual >= 1)
        mouse_report(s_hapi->pipe_buf(p), actual);
    if (s_on && !s_hapi->flash_guard_pending()
             && res != USB_XFER_NO_DEVICE
             && res != USB_XFER_CANCELED) {
        if (!s_hapi->pipe_submit(p, s_prof.mps, mouse_pipe_cb, 0))
            ulog("mouse: resubmit failed");
    }
}

// ── Lifecycle ────────────────────────────────────────────────────────────────

// The protocol (see the top of this file): report protocol when the
// interface's report descriptor gives the mouse report a wheel, else boot
// protocol; logged either way.
static void mouse_choose_protocol(const UsbHostApi* api) {
    const char* err = "?";
    if (s_rdesc_len == 0) {
        ulog("mouse: boot protocol, no wheel: no report descriptor length");
    } else if (s_rdesc_len > HID_RDESC_BYTES_MAX) {
        ulog("mouse: boot protocol, no wheel: report descriptor %u bytes, over %u",
             (unsigned)s_rdesc_len, (unsigned)HID_RDESC_BYTES_MAX);
    } else if (!api->control(0x81, 0x06 /*GET_DESCRIPTOR*/, 0x2200, s_prof.ifnum,
                             s_rdesc, s_rdesc_len)) {
        ulog("mouse: boot protocol, no wheel: report descriptor fetch failed");
    } else if (!hid_rdesc_parse(&s_rd, s_rdesc, s_rdesc_len, &err)) {
        ulog("mouse: boot protocol, no wheel: descriptor parse: %s", err);
    } else if (!hid_mouse_use_rdesc(&s_mouse, &s_rd, &err)) {
        ulog("mouse: boot protocol, no wheel: %s", err);
    } else if (hid_mouse_report_bytes(&s_mouse) > s_prof.mps) {
        // One packet is read per report (mouse_pipe_cb).
        ulog("mouse: boot protocol, no wheel: the mouse report takes %u bytes, "
             "the endpoint's packets %u", (unsigned)hid_mouse_report_bytes(&s_mouse),
             (unsigned)s_prof.mps);
    } else {
        int nbtn = 0;
        for (int i = 0; i < 3; i++) if (s_mouse.btn[i].bit_size) nbtn++;
        ulog("mouse: report protocol, wheel on; report ID %u: X bits %u+%u, "
             "Y bits %u+%u, wheel bits %u+%u, %d of buttons 1-3",
             s_mouse.rep_id, s_mouse.x.bit_off, s_mouse.x.bit_size,
             s_mouse.y.bit_off, s_mouse.y.bit_size,
             s_mouse.wheel.bit_off, s_mouse.wheel.bit_size, nbtn);
        return;
    }
    hid_mouse_boot(&s_mouse);
}

static bool mouse_probe(const UsbHostApi* api) {
    s_hapi = api;
    s_sink.log = api->log;
    memset(&s_prof, 0, sizeof(s_prof));
    s_on = false;
    s_len_logged = false;
    s_rdesc_len = 0;
    hid_mouse_boot(&s_mouse);
    if (s_pipe) { api->pipe_close(s_pipe); s_pipe = 0; }

    const usb_config_desc_t* cfg = (const usb_config_desc_t*)api->config_desc();
    if (!cfg) return false;

    bool cur_mouse = false;
    uint8_t cur_if = 0;
    uint16_t cur_rdesc = 0;
    const usb_standard_desc_t* d = (const usb_standard_desc_t*)cfg;
    int offset = 0;
    while ((d = usb_parse_next_descriptor(d, cfg->wTotalLength, &offset)) != 0) {
        if (d->bDescriptorType == USB_B_DESCRIPTOR_TYPE_INTERFACE) {
            const usb_intf_desc_t* i = (const usb_intf_desc_t*)d;
            cur_mouse = (i->bInterfaceClass == USB_CLASS_HID &&
                         i->bInterfaceSubClass == 1 &&
                         i->bInterfaceProtocol == 2 &&        // boot MOUSE
                         i->bAlternateSetting == 0);
            cur_if = i->bInterfaceNumber;
            cur_rdesc = 0;
        } else if (d->bDescriptorType == HID_DESC_TYPE && cur_mouse) {
            // HID class descriptor: [6] = report desc type, [7..8] = length.
            const uint8_t* hb = (const uint8_t*)d;
            if (hb[0] >= 9 && hb[6] == 0x22 && cur_rdesc == 0)
                cur_rdesc = (uint16_t)(hb[7] | ((uint16_t)hb[8] << 8));
        } else if (d->bDescriptorType == USB_B_DESCRIPTOR_TYPE_ENDPOINT) {
            const usb_ep_desc_t* e = (const usb_ep_desc_t*)d;
            if (cur_mouse && !s_prof.valid &&
                USB_EP_DESC_GET_XFERTYPE(e) == USB_TRANSFER_TYPE_INTR &&
                USB_EP_DESC_GET_EP_DIR(e) != 0 &&
                USB_EP_DESC_GET_MPS(e) >= 3) {                // boot report = 3B+
                s_prof.valid = true;
                s_prof.ifnum = cur_if;
                s_prof.ep    = e->bEndpointAddress;
                s_prof.mps   = USB_EP_DESC_GET_MPS(e);
                s_rdesc_len  = cur_rdesc;
                ulog("  boot mouse: IF %u ep %02X mps %u",
                     cur_if, s_prof.ep, s_prof.mps);
            }
        }
    }
    if (!s_prof.valid) return false;
    mouse_choose_protocol(api);
    return true;
}

static bool mouse_want(void) { return s_prof.valid; }

static bool mouse_start(const UsbHostApi* api) {
    if (s_on) return true;
    if (!api->claim_interface(s_prof.ifnum, 0)) {
        s_prof.valid = false;
        return false;
    }
    // SET_PROTOCOL: 1 = report, 0 = boot.
    if (!api->control(0x21, 0x0B /*SET_PROTOCOL*/, s_mouse.report ? 1 : 0,
                      s_prof.ifnum, 0, 0))
        ulog("mouse SET_PROTOCOL failed (continuing)");

    s_pipe = api->pipe_open(s_prof.ep, s_prof.mps, s_prof.mps);
    if (!s_pipe) {
        ulog("mouse pipe alloc failed");
        api->release_interface(s_prof.ifnum);
        s_prof.valid = false;
        return false;
    }
    s_on = true;
    if (!api->pipe_submit(s_pipe, s_prof.mps, mouse_pipe_cb, 0)) {
        ulog("mouse submit failed");
        s_on = false;
        api->pipe_close(s_pipe); s_pipe = 0;
        api->release_interface(s_prof.ifnum);
        s_prof.valid = false;
        return false;
    }
    ulog(">>> Mouse ready.");
    return true;
}

static void mouse_stop(const UsbHostApi* api, bool) {
    s_on = false;
    if (s_pipe) { api->pipe_close(s_pipe); s_pipe = 0; }
    api->release_interface(s_prof.ifnum);
    // No button stays held (the core closes this driver's pointer source
    // after stop as well).
    hid_mouse_stop(&s_sink);
    ulog("Mouse stopped.");
}

static int mouse_busy(void) {
    return (s_pipe && s_hapi) ? s_hapi->pipe_in_flight(s_pipe) : 0;
}

static void mouse_park(void) {
    if (s_pipe && s_hapi) s_hapi->pipe_cancel(s_pipe);
}

static void mouse_resume(void) {
    if (!s_pipe || !s_hapi) return;
    if (s_hapi->pipe_in_flight(s_pipe)) return;
    s_hapi->pipe_reset(s_pipe);
    if (!s_hapi->pipe_submit(s_pipe, s_prof.mps, mouse_pipe_cb, 0))
        ulog("mouse: resume resubmit failed");
}

static void mouse_status(char* out, uint32_t n) {
    snprintf(out, n, "%s", s_mouse.report ? "mouse, report protocol" : "mouse, boot protocol");
}

extern "C" const UsbDriverDesc usbdrv_ops = {
    USB_DRIVER_ABI_POINTER,
    "mouse",
    &mouse_probe,
    &mouse_want,
    &mouse_start,
    &mouse_stop,
    &mouse_busy,
    &mouse_park,
    &mouse_resume,
    0,              // tick
    &mouse_status,
};
