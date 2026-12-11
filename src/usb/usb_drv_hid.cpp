// USB class driver: HID boot-protocol keyboard — VTABLE-CLEAN.
//
// Everything goes through the UsbHostApi: control requests (SET_PROTOCOL /
// SET_IDLE / LED SET_REPORT / CLEAR_FEATURE via pipe_reset), the interrupt-IN
// report loop (async pipe with resubmit-in-callback), and the input sockets.
// This file is also the dogfood source for the dynamic-module build
// (modules/usbdrv_kbd).
//
// The keyboard translation (the held image, modifier levels, module edges,
// arrows with repeat, lock keys and their LED byte, release-all) is the
// shared src/hid/hid_kbd.h, fed through a HidSink built from the UsbHostApi.
// This file is the USB transport: the boot interface, the report pipe, the
// LED report.
//
// INPUT CONTRACT (load-bearing, kept by hid_kbd.h): input_key carries RAW
// host pseudo-codes, pre-keymap — including modifier edges
// 0x80/0x8B/0x8C/0x8D. 0x8C (Alt) is consumed by elf_host's Alt+Backspace
// module-exit chord; stop()/unplug sweep release edges for held keys AND
// modifiers (hid_kbd_release_all).

// DUAL-BUILD: this file compiles (a) into firmware as the built-in driver
// and (b) unchanged as the dogfood dynamic module (modules/usbdrv_kbd/,
// -DUSB_DRV_MODULE). The module build has no Arduino/IDF headers:
// descriptor structs come from the local usb_shim.h and logging goes
// through the vtable.
#ifdef USB_DRV_MODULE
  #include <string.h>
  #include <stdio.h>
  #include "usb_shim.h"                       // packed descriptor structs + walker
  #include "../../src/usb/usb_driver_abi.h"
  #define ulog(...) do { if (s_hapi) s_hapi->log(__VA_ARGS__); } while (0)
#else
  #include "../usb_manager.h"
  #include "usb_core_int.h"
  #include <Arduino.h>
  #define ulog usbcore_log
#endif

#include "../hid/hid_kbd.h"                   // the shared keyboard translation

// ── Profile + state ──────────────────────────────────────────────────────────

struct HidKbdProfile {
    bool     valid;
    uint8_t  ifnum;
    uint8_t  ep;          // interrupt-IN endpoint address (0x8x)
    uint16_t mps;
    uint8_t  binterval;
};
static HidKbdProfile s_kbd_prof;

static const UsbHostApi* s_hapi  = NULL;   // captured at probe (session-stable)
static UsbPipe*          s_pipe  = NULL;   // interrupt-IN report pipe
static volatile bool     s_hid_on = false; // interface claimed + pipe armed
// The keyboard's translation state (hid_kbd.h). The report callback and
// tick() both run on usb_task, so they never overlap. The LED byte is taken
// in tick() only: control transfers must not run inside a transfer
// completion, nor start mid-flash-guard.
static HidKbd            s_kbd;

// ── The sink: hid_kbd's output to this driver's UsbHostApi ───────────────────

static void sink_key(void*, uint8_t code, bool pressed) { s_hapi->input_key(code, pressed); }
static void sink_set_held(void*, const bool held[128], int n) { s_hapi->input_set_held(held, n); }
static bool sink_module_active(void*) { return s_hapi->input_module_active(); }
static uint32_t sink_ticks_ms(void*) { return s_hapi->ticks_ms(); }
static void sink_kbd_nav(void*, int up, int down, int left, int right) {
    s_hapi->input_kbd_nav(up, down, left, right);
}
static void sink_mods(void*, uint32_t levels) { s_hapi->input_mods(levels); }

static HidSink s_sink = {
    0, &sink_key, &sink_set_held, 0, 0, &sink_module_active,
    &sink_ticks_ms, 0, 0, &sink_kbd_nav, &sink_mods,
};

// ── Report pipe (async interrupt IN, resubmit-in-callback) ──────────────────
// One 8-byte boot report: [0]=modifiers [1]=reserved [2..7]=usages. Reports
// are ABSOLUTE (all currently-held keys), so hid_kbd rebuilds the image and
// diffs the edges from scratch each time — nothing can stick.

static void kbd_pipe_cb(UsbPipe* p, UsbXferResult res, uint32_t actual, void*) {
    if (res == USB_XFER_OK && actual >= 8) {
        const uint8_t* r = s_hapi->pipe_buf(p);
        hid_kbd_report(&s_kbd, r[0], r + 2, 6, &s_sink);
    }
    // Same drain discipline as the ISO stream: no resubmit while a flash
    // write is pending or once the device/driver is gone. busy() reads the
    // pipe's in-flight count, so declining here drains it to zero.
    if (s_hid_on && !s_hapi->flash_guard_pending()
                 && res != USB_XFER_NO_DEVICE
                 && res != USB_XFER_CANCELED) {
        if (!s_hapi->pipe_submit(p, s_kbd_prof.mps, kbd_pipe_cb, NULL))
            ulog("hid: resubmit failed");
    }
}

// ── Lifecycle hooks ──────────────────────────────────────────────────────────

static bool kbd_probe(const UsbHostApi* api) {
    s_hapi = api;
    memset(&s_kbd_prof, 0, sizeof(s_kbd_prof));
    s_hid_on = false;
    hid_kbd_init(&s_kbd);
    if (s_pipe) { api->pipe_close(s_pipe); s_pipe = NULL; }   // defensive

    const usb_config_desc_t* cfg = (const usb_config_desc_t*)api->config_desc();
    if (!cfg) return false;

    bool cur_kbd = false;
    uint8_t cur_if = 0;
    const usb_standard_desc_t* d = (const usb_standard_desc_t*)cfg;
    int offset = 0;
    while ((d = usb_parse_next_descriptor(d, cfg->wTotalLength, &offset)) != NULL) {
        if (d->bDescriptorType == USB_B_DESCRIPTOR_TYPE_INTERFACE) {
            const usb_intf_desc_t* i = (const usb_intf_desc_t*)d;
            // HID boot-protocol keyboard (subclass 1 = boot, protocol 1 = kbd).
            cur_kbd = (i->bInterfaceClass == USB_CLASS_HID &&
                       i->bInterfaceSubClass == 1 &&
                       i->bInterfaceProtocol == 1 &&
                       i->bAlternateSetting == 0);
            cur_if = i->bInterfaceNumber;
        } else if (d->bDescriptorType == USB_B_DESCRIPTOR_TYPE_ENDPOINT) {
            const usb_ep_desc_t* e = (const usb_ep_desc_t*)d;
            bool is_int = USB_EP_DESC_GET_XFERTYPE(e) == USB_TRANSFER_TYPE_INTR;
            bool is_in  = USB_EP_DESC_GET_EP_DIR(e) != 0;
            if (is_int && is_in && cur_kbd && !s_kbd_prof.valid
                       && USB_EP_DESC_GET_MPS(e) >= 8) {   // boot report = 8B
                s_kbd_prof.valid     = true;
                s_kbd_prof.ifnum     = cur_if;
                s_kbd_prof.ep        = e->bEndpointAddress;
                s_kbd_prof.mps       = USB_EP_DESC_GET_MPS(e);
                s_kbd_prof.binterval = e->bInterval;
                ulog("  boot kbd: IF %u ep %02X mps %u intv %u",
                     cur_if, s_kbd_prof.ep, s_kbd_prof.mps, s_kbd_prof.binterval);
            }
        }
    }
    return s_kbd_prof.valid;
}

static bool kbd_want(void) { return s_kbd_prof.valid; }

static bool kbd_start(const UsbHostApi* api) {
    if (s_hid_on) return true;
    if (!api->claim_interface(s_kbd_prof.ifnum, 0)) {
        s_kbd_prof.valid = false;               // don't retry-spin
        return false;
    }
    // Boot protocol + report-on-change (idle 0). Both non-fatal on STALL:
    // reports are absolute snapshots, so periodic idle re-sends of an
    // unchanged report just produce zero diffs.
    if (!api->control(0x21, 0x0B /*SET_PROTOCOL*/, 0 /*boot*/, s_kbd_prof.ifnum, NULL, 0))
        ulog("SET_PROTOCOL boot failed (continuing)");
    if (!api->control(0x21, 0x0A /*SET_IDLE*/, 0, s_kbd_prof.ifnum, NULL, 0))
        ulog("SET_IDLE failed (continuing)");

    // Fresh keyboard = fresh lock state (Caps off, NumLock on); tick() sends
    // the initial LEDs on its next pass.
    hid_kbd_start(&s_kbd);
    s_pipe = api->pipe_open(s_kbd_prof.ep, s_kbd_prof.mps, s_kbd_prof.mps);
    if (!s_pipe) {
        ulog("kbd pipe alloc failed");
        api->release_interface(s_kbd_prof.ifnum);
        s_kbd_prof.valid = false;
        return false;
    }
    s_hid_on = true;   // before submit: the callback consults it
    if (!api->pipe_submit(s_pipe, s_kbd_prof.mps, kbd_pipe_cb, NULL)) {
        ulog("kbd transfer submit failed");
        s_hid_on = false;
        api->pipe_close(s_pipe); s_pipe = NULL;
        api->release_interface(s_kbd_prof.ifnum);
        s_kbd_prof.valid = false;
        return false;
    }
    ulog(">>> Keyboard ready.");
    return true;
}

static void kbd_stop(const UsbHostApi* api, bool dev_present) {
    (void)dev_present;
    s_hid_on = false;                 // callback declines resubmit from here
    if (s_pipe) {
        // pipe_close cancels a pending transfer (halt+flush — a quiet
        // keyboard's IN never completes on its own), drains it, and frees.
        api->pipe_close(s_pipe);
        s_pipe = NULL;
    }
    api->release_interface(s_kbd_prof.ifnum);
    hid_kbd_release_all(&s_kbd, &s_sink);
    ulog("Keyboard stopped.");
}

// ── Flash-guard hooks ────────────────────────────────────────────────────────
// An idle interrupt-IN never completes on its own — park forces a CANCELED
// completion (halt+flush) so busy() drains fast. Resume clears the halt on
// BOTH sides (pipe_reset = wire CLEAR_FEATURE + host clear, data toggles
// back in sync) and re-arms.

static int kbd_busy(void) {
    return (s_pipe && s_hapi) ? s_hapi->pipe_in_flight(s_pipe) : 0;
}

static void kbd_park(void) {
    if (s_pipe && s_hapi) s_hapi->pipe_cancel(s_pipe);
}

static void kbd_resume(void) {
    if (!s_pipe || !s_hapi) return;
    if (s_hapi->pipe_in_flight(s_pipe)) return;   // park drain timed out
    s_hapi->pipe_reset(s_pipe);
    if (!s_hapi->pipe_submit(s_pipe, s_kbd_prof.mps, kbd_pipe_cb, NULL))
        ulog("hid: resume resubmit failed");
}

// ── Per-loop tick: arrow repeat + deferred LED report ───────────────────────

static void kbd_tick(const UsbHostApi* api) {
    hid_kbd_tick(&s_kbd, &s_sink);
    // Push the lock-key LED state (boot output report: bit0 Num, bit1 Caps).
    // tick() context — control transfers must never run inside the report
    // callback, and never start one mid-flash-guard.
    uint8_t led;
    if (!api->flash_guard_pending() && hid_kbd_led_take(&s_kbd, &led)) {
        if (!api->control(0x21, 0x09 /*SET_REPORT*/, 0x0200 /*Output, report 0*/,
                          s_kbd_prof.ifnum, &led, 1))
            ulog("kbd LED report failed (continuing)");
    }
}

static void kbd_status(char* out, uint32_t n) {
    snprintf(out, n, "kbd");
}

#ifdef USB_DRV_MODULE
extern "C" const UsbDriverDesc usbdrv_ops =
#else
static const UsbDriverDesc s_kbd_desc =
#endif
{
    USB_DRIVER_ABI_POINTER,   // abi 2: calls input_kbd_nav and input_mods
    "kbd",
    &kbd_probe,
    &kbd_want,
    &kbd_start,
    &kbd_stop,
    &kbd_busy,
    &kbd_park,
    &kbd_resume,
    &kbd_tick,
    &kbd_status,
};

#ifndef USB_DRV_MODULE
const UsbDriverDesc* usbkbd_desc(void) { return &s_kbd_desc; }
#endif
