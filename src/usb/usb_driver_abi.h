#pragma once

// ── Meshpunk USB driver ABI ──────────────────────────────────────────────────
// The contract between the USB host core (src/usb/usb_core.cpp) and a class
// driver — whether compiled into firmware (src/usb/usb_drv_*.cpp) or loaded
// at runtime as a .drv.elf module. Plain C: this header is included verbatim
// by driver-module builds (modules/usbdrv_*), which have no Arduino headers.
//
// VERSIONING: after the first dynamic driver ships, both structs are
// APPEND-ONLY. A driver's `abi` names the host API it needs:
// USB_DRIVER_ABI_VERSION (1) = UsbHostApi up to mic_lost (v0.6.0-dev3),
// USB_DRIVER_ABI_POINTER (2) = also input_pointer, input_kbd_nav,
// input_mods, the screen socket (screen_open .. screen_row) and
// claim_endpoints. One
// number per release, counted against what has shipped: every entry added
// in the same release shares it. The core loads drivers of
// versions 1..USB_DRIVER_ABI_MAX and refuses any other (logged, non-fatal),
// so a core that predates a version refuses the drivers that need it.
//
// RULES (the invariants the vtable exists to enforce):
//  - probe/start/stop/want/tick run in usb_task (core 1) ONLY; the core
//    calls them there. Drivers never create tasks (v1).
//  - control() and pipe_xfer() are DUAL-CONTEXT: callable from any task.
//    On usb_task they self-pump the event handlers; elsewhere they block on
//    a per-waiter semaphore that usb_task's pump gives.
//  - pipe_submit() callbacks fire in usb_task. Transfers stay in flight
//    across internal-flash writes: a write stops both CPUs and the host
//    library's interrupt waits until it ends, so a resubmit loop runs on
//    through it.
//  - input_key() carries RAW host pseudo-codes, untranslated and pre-keymap:
//    printable ASCII, 0x0D/0x08/0x1B/0x09/0x7F, arrows 0x81-0x84, click
//    0x85, modifiers 0x80 shift / 0x8B ctrl / 0x8C alt / 0x8D gui, F-keys
//    0xB0-0xBB. 0x8C ALT EDGES ARE MANDATORY for keyboard drivers — the
//    module exit chord is Alt+Backspace and elf_host latches both from
//    these codes. stop()/detach must emit release edges for every held key
//    AND modifier (no stuck chords).
//  - No heap in drivers: static buffers + pipe_buf(). The module export
//    table deliberately has no malloc.
//  - Stack budget: <= 2KB per driver call (everything runs on usb_task's
//    8KB stack).
//  - Several devices can be attached at once (behind a hub). A driver serves
//    one device at a time: the one it probed true for. The calls below that
//    name no device (device_desc, config_desc, claim_interface,
//    claim_endpoints, release_interface, control, pipe_open) act on that
//    device; a pipe's
//    calls act on the device it was opened for. control() from outside
//    usb_task works only while one device is attached: pipe_control() names
//    the device through a pipe.
//  - The core calls start() on every pass of usb_task while the driver is
//    not running and want() is true or NULL. A driver that will not start
//    on this device drops its profile, so want() goes false: the core then
//    takes it off the device until the device is plugged in again. One
//    failed start is not for the driver to judge: a claim that found no
//    free host channel (the controller has 8 on the S3 boards, 16 on the
//    T-Display P4; the core logs it). The core then keeps the driver on the
//    device without calling start(), calls probe() again once a channel is
//    free, and start() after it.

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define USB_DRIVER_ABI_VERSION 1
#define USB_DRIVER_ABI_POINTER 2
#define USB_DRIVER_ABI_MAX     USB_DRIVER_ABI_POINTER

typedef struct UsbPipe UsbPipe;      // opaque, core-owned

typedef enum {
    USB_XFER_OK = 0,
    USB_XFER_STALL,
    USB_XFER_TIMEOUT,
    USB_XFER_NO_DEVICE,
    USB_XFER_CANCELED,
    USB_XFER_ERROR,
} UsbXferResult;

// Block-device socket: a storage driver registers this; the firmware's
// FatFs layer (usb_fs.cpp) mounts through it. One binding at a time.
typedef struct {
    bool     (*ready)(void);
    uint32_t (*sector_count)(void);
    uint32_t (*sector_size)(void);
    bool     (*read)(uint32_t lba, uint32_t count, uint8_t* buf);
    bool     (*write)(uint32_t lba, uint32_t count, const uint8_t* buf);
    bool     (*sync)(void);
} UsbBlockOps;

// Peer-link socket: the `espserial` driver registers this; the firmware's
// device-to-device bridge (src/tdeck_link.cpp) transmits frames through it.
// send() must deliver one whole frame (<= 64 bytes) and may block briefly
// (ride pipe_xfer — dual-context). One binding at a time.
typedef struct {
    bool (*send)(const uint8_t* d, uint32_t n);
} UsbLinkOps;

// Camera socket: a camera driver registers its modes and these operations;
// the firmware's camera code (src/usb_cam.h) opens one stream at a time
// through them. One binding at a time. open() negotiates `mode` with the
// camera and starts its stream, close() stops it; the core calls both in
// usb_task. While a stream is open the driver hands every frame over
// through cam_frame_begin / cam_frame_end.
#define USB_CAM_FMT_MJPEG 1          // each frame is one JPEG image
#define USB_CAM_MODES_MAX 64         // modes a driver can register

typedef struct {
    uint8_t  format;                 // USB_CAM_FMT_*
    uint16_t w, h;
    uint16_t fps;                    // the mode's default frame rate, rounded
} UsbCamMode;

typedef struct {
    bool (*open)(const UsbCamMode* mode);
    void (*close)(void);
} UsbCamOps;

// Microphone socket: a microphone driver registers these operations; the
// firmware's capture engine (src/audio/mic_capture.cpp, through
// src/usb_mic.h) opens one stream at a time through them. One binding at a
// time. open() starts the microphone's stream, close() stops it, and
// set_gain() sets the gain step 0..7 and returns the step applied, -1 when
// the microphone has no gain control; the core calls all three in usb_task.
// While a stream is open the driver hands its audio over through mic_push
// at USB_MIC_RATE_HZ, mono, signed 16-bit: converting from the microphone's
// own rate and channels is the driver's.
#define USB_MIC_RATE_HZ 16000

typedef struct {
    bool (*open)(void);
    void (*close)(void);
    int  (*set_gain)(uint8_t step);
} UsbMicOps;

// Host services passed to every driver call. All function pointers valid
// for the lifetime of the USB session; descriptor pointers valid from
// probe until the stop(dev_present=false)/detach that follows DEV_GONE.
typedef struct UsbHostApi {
    uint32_t abi;                    // == USB_DRIVER_ABI_MAX: the newest layout filled

    // Logging → the Tools/USB ring (serial is dead in host mode).
    void (*log)(const char* fmt, ...);

    // Cached descriptors of the driver's device (read-only; the audio
    // driver's MPS patch is a core-internal privilege, not an ABI feature).
    const void* (*device_desc)(void);        // const usb_device_desc_t*
    const void* (*config_desc)(void);        // const usb_config_desc_t*

    // Interface lifecycle.
    bool (*claim_interface)(uint8_t ifnum, uint8_t alt);
    void (*release_interface)(uint8_t ifnum);

    // Control transfer, DUAL-CONTEXT (any task). IN payloads (bmReqType
    // bit7) are copied out into `data` on success.
    bool (*control)(uint8_t bmReqType, uint8_t bReq, uint16_t wValue,
                    uint16_t wIndex, uint8_t* data, uint16_t wLength);

    // Pipes: the core allocates the DMA transfer object and owns
    // submit/wait/teardown. buf_len is the transfer buffer size; IN wire
    // lengths must be MPS-multiples (round up; short completions are fine).
    UsbPipe* (*pipe_open)(uint8_t ep_addr, uint16_t mps, uint32_t buf_len);
    void     (*pipe_close)(UsbPipe* p);
    uint8_t* (*pipe_buf)(UsbPipe* p);
    // Synchronous transfer (dual-context). Returns the final result; on
    // TIMEOUT the core has already forced the transfer to complete (halt +
    // flush + host-side clear) so the pipe is reusable.
    UsbXferResult (*pipe_xfer)(UsbPipe* p, uint32_t len, uint32_t timeout_ms);
    // Asynchronous submit; cb fires in usb_task. Resubmitting from inside
    // the callback is the intended idiom for interrupt-IN loops.
    bool (*pipe_submit)(UsbPipe* p, uint32_t len,
                        void (*cb)(UsbPipe* p, UsbXferResult res,
                                   uint32_t actual, void* ctx),
                        void* ctx);
    int  (*pipe_in_flight)(UsbPipe* p);       // 0 or 1
    // Force a pending transfer to complete (halt+flush, host side only).
    // The completion arrives as CANCELED through the normal path.
    void (*pipe_cancel)(UsbPipe* p);
    // Recover a halted endpoint on BOTH sides (wire CLEAR_FEATURE + host
    // endpoint clear — resets the data toggles). Does not resubmit.
    void (*pipe_reset)(UsbPipe* p);
    // actual_num_bytes of the pipe's most recent completed transfer.
    uint32_t (*pipe_actual)(UsbPipe* p);
    // Retarget an IDLE pipe to another endpoint (shares the buffer between
    // a bulk IN/OUT pair the way BOT reuses one transfer). No-op in flight.
    void (*pipe_set_ep)(UsbPipe* p, uint8_t ep_addr);

    // Input sockets (feed the firmware's two input pipelines).
    void (*input_key)(uint8_t code, bool pressed);         // → ELF module kq
    void (*input_set_held)(const bool held[128], int n);   // → UI held image
    void (*input_nav)(int up, int down, int left, int right, int click);
    // True while an ELF module owns input: route keys as input_key edges and
    // suppress input_nav (games consume the raw counters differently).
    bool (*input_module_active)(void);

    // Block-device socket.
    bool (*block_register)(const UsbBlockOps* ops);
    void (*block_unregister)(void);

    // Misc.
    uint32_t (*ticks_ms)(void);
    void     (*delay_ms)(uint32_t ms);
    // Always false: no internal-flash write pauses the drivers. The entry
    // stays for the drivers built to check it.
    bool     (*flash_guard_pending)(void);
    // Pump the host event handlers once (blocking up to ms). usb_task
    // context ONLY (no-op elsewhere) — for stop() paths that must keep
    // completions flowing while waiting out a foreign-task transaction.
    void     (*pump)(uint32_t ms);

    // ── Per-driver config + app channel ─────────────────────────────────────
    // Both take the driver's OWN exported desc as `self` so the shared
    // vtable can attribute the call (no hidden current-driver bookkeeping).
    //
    // config(): the optional `conf` file from the driver's install dir,
    // slurped by the core at attach (before probe) and freed at unload.
    // Re-read on every attach — REPLUGGING THE DEVICE APPLIES NEW CONFIG
    // (same lifecycle as the match manifest and .disabled). NULL/len 0 when
    // absent, and always for built-ins. Cap 1KB.
    const uint8_t* (*config)(const void* self, uint32_t* len);
    // publish(): driver → Lua app channel. The core keeps the LATEST blob
    // (cap 64 bytes) + a sequence counter per dynamic driver; apps poll it
    // with _usb_drv_read(name) -> blob, seq. Publish CHANGES, not every
    // report — this is a diagnostic/learning feed, not a data path.
    void (*publish)(const void* self, const void* data, uint32_t len);

    // ── Peer-link socket (mirror of the block socket) ───────────────────────
    // link_register in start(), link_unregister in stop(); link_rx feeds the
    // firmware bridge with received bytes (usb_task context, e.g. from a
    // bulk-IN resubmit loop's completion callback).
    bool (*link_register)(const UsbLinkOps* ops);
    void (*link_unregister)(void);
    void (*link_rx)(const uint8_t* data, uint32_t len);

    // ── App → driver channel (mirror of publish) ────────────────────────────
    // command(): copies the latest blob an app wrote with
    // _usb_drv_write(name, blob) into buf (cap 256 bytes) and returns its
    // length; 0 = none or cleared. *seq changes with every write, including
    // a clearing one. The blob is kept per driver NAME, so it is still there
    // for the instance that loads after the device re-enumerates; it is
    // dropped when USB host mode starts. Present from FW_API 15: a module
    // that calls anything below needs min_fw = 15 in the catalog.
    uint32_t (*command)(const void* self, uint8_t* buf, uint32_t cap, uint32_t* seq);

    // ── File access ─────────────────────────────────────────────────────────
    // One open file per driver. A bare file name (no drive, no folder) is a
    // file in the driver's own folder, on the drive it is installed on
    // (L:/usb_drivers/<driver> or S:/meshpunk/usb_drivers/<driver>): file_open
    // (reading) and file_create (writing, truncating) both take one. A path
    // an app gave the driver: file_open "S:/..." or "L:/...", file_create
    // "S:/..." only. Each closes a file the driver already has open; the core
    // closes it when the driver unloads. file_read returns the bytes read,
    // 0 at end of file, -1 on error; file_write returns the bytes written or
    // -1. usb_task context.
    bool     (*file_open)(const void* self, const char* path);
    uint32_t (*file_size)(const void* self);
    bool     (*file_seek)(const void* self, uint32_t offset);
    int32_t  (*file_read)(const void* self, uint8_t* buf, uint32_t len);
    void     (*file_close)(const void* self);
    bool     (*file_create)(const void* self, const char* path);
    int32_t  (*file_write)(const void* self, const uint8_t* buf, uint32_t len);

    // ── Control request through a pipe's device ─────────────────────────────
    // control(), sent to the device pipe p was opened for. DUAL-CONTEXT (any
    // task), for requests made outside usb_task while several devices are
    // attached. Present from FW_API 17.
    bool (*pipe_control)(UsbPipe* p, uint8_t bmReqType, uint8_t bReq, uint16_t wValue,
                         uint16_t wIndex, uint8_t* data, uint16_t wLength);

    // ── Isochronous IN pipes ────────────────────────────────────────────────
    // Present from FW_API 17, on the ESP-IDF 5 firmwares (on the S3 boards'
    // Arduino 2 firmware in_packet_max returns 0 and iso_open NULL).
    //
    // in_packet_max(): the largest packet an IN endpoint may carry on this
    // host controller as it is installed now; an interface claim or a pipe
    // with a larger one is refused.
    uint32_t (*in_packet_max)(void);
    // iso_open(): a pipe on an isochronous IN endpoint of the driver's
    // device. Each of its transfers is `packets` packets of `packet_bytes`
    // bytes: the endpoint's wMaxPacketSize times its transactions per
    // microframe. Packet i's data starts at pipe_buf(p) + i * packet_bytes.
    // A transfer spans `packets` times the endpoint's interval, a packet
    // every 1 << (bInterval - 1) (micro)frames, and may span 61 at most: the
    // host schedules one descriptor per (micro)frame of it from a list of 64
    // and keeps 3 as a start margin; iso_submit refuses a longer one. So an
    // endpoint with bInterval 1 takes up to 61 packets a transfer, one with
    // bInterval 4 (high speed: every 8 microframes) 7.
    // pipe_close closes it and waits for a transfer in flight to end by
    // itself; pipe_xfer, pipe_submit and pipe_cancel are not for this pipe.
    UsbPipe* (*iso_open)(uint8_t ep_addr, uint16_t packet_bytes, uint8_t packets);
    // iso_submit(): one transfer. cb fires in usb_task once the last packet's
    // (micro)frame has passed, with the transfer's own result: OK, NO_DEVICE
    // or CANCELED. Resubmitting from inside the callback keeps the stream
    // going.
    bool (*iso_submit)(UsbPipe* p, void (*cb)(UsbPipe* p, UsbXferResult res, void* ctx),
                       void* ctx);
    // iso_packet(): after a completion, the bytes packet i received and, in
    // *res, how it ended: OK; TIMEOUT = no packet in that (micro)frame;
    // ERROR = a damaged or oversized one.
    uint32_t (*iso_packet)(UsbPipe* p, uint8_t i, UsbXferResult* res);

    // ── Camera socket ───────────────────────────────────────────────────────
    // Present from FW_API 17, on the ESP-IDF 5 firmwares (elsewhere
    // cam_register returns false). cam_register in start() with the
    // camera's modes (at most USB_CAM_MODES_MAX, copied), cam_unregister in
    // stop(). cam_frame_begin(): the buffer the next frame goes into and, in
    // *cap, its size; NULL while no stream is open. cam_frame_end(): that
    // frame is complete with len bytes (ok), or lost (a transfer error, more
    // than cap bytes): a lost frame is counted and never handed on. All four
    // in usb_task.
    bool     (*cam_register)(const UsbCamOps* ops, const UsbCamMode* modes, int nmodes);
    void     (*cam_unregister)(void);
    uint8_t* (*cam_frame_begin)(uint32_t* cap);
    void     (*cam_frame_end)(uint32_t len, bool ok);

    // ── Microphone socket ───────────────────────────────────────────────────
    // Present from FW_API 17, on the ESP-IDF 5 firmwares (elsewhere
    // mic_register returns false). mic_register in start(), mic_unregister
    // in stop(). mic_push(): n samples of the open stream. mic_gap(): n
    // samples the stream lost (a stop in its transfers), which the capture
    // engine replaces with silence and counts as
    // dropped. mic_lost(): the open stream has stopped for good (a transfer
    // ended in an error, or one was not taken back): the session using it
    // ends with that reason. All three in usb_task, from the registered
    // driver; while no stream is open they are dropped.
    bool     (*mic_register)(const UsbMicOps* ops);
    void     (*mic_unregister)(void);
    void     (*mic_push)(const int16_t* samples, uint32_t n);
    void     (*mic_gap)(uint32_t n);
    void     (*mic_lost)(void);

    // ── Pointer socket (USB_DRIVER_ABI_POINTER) ─────────────────────────────
    // A mouse's state report: dx right and dy down in the device's own counts
    // since its previous report, wheel notches (positive = away from the
    // user), and the buttons held now (bit 0 left, 1 right, 2 middle). The
    // firmware's cursor moves by it; while a module runs, the module gets it
    // as the trackball's motion and click, the right button as key 0x95
    // (src/input/input_pointer.h). usb_task.
    // The driver's first report with any motion or button opens its pointer
    // source; the core closes the source when the driver stops. A driver
    // that stops sends (0, 0, 0, 0) first. A driver that calls it declares
    // abi USB_DRIVER_ABI_POINTER, which an older core refuses.
    void     (*input_pointer)(int dx, int dy, int wheel, uint32_t buttons);

    // ── Keyboard arrow socket (USB_DRIVER_ABI_POINTER) ──────────────────────
    // A keyboard's arrow keys in the UI, one step per press or repeat (the
    // driver repeats them): while a text field has focus they move its text
    // cursor, elsewhere they step the focus as input_nav's steps do; a
    // module gets them as trackball pulses (src/input/input_dev.h, the
    // keyboard step counters). usb_task. A pad's d-pad keeps input_nav. A
    // driver that calls it declares abi USB_DRIVER_ABI_POINTER, which an
    // older core refuses.
    void     (*input_kbd_nav)(int up, int down, int left, int right);

    // ── Modifier socket (USB_DRIVER_ABI_POINTER) ────────────────────────────
    // A keyboard's modifier levels held now: bit 0 Shift, 1 Ctrl, 2 Alt,
    // 3 Sym (src/input/input_ext.h INPUT_EXT_MOD_*). The UI treats them as
    // the board keyboard's own held modifiers (the Alt and Shift chords, the
    // Alt emoji layer while held, _kb_shift() / _kb_alt()); they never
    // toggle the board's tap latches. Characters are still shifted by the
    // driver (input_set_held); in a module the modifier edges keep going
    // through input_key. usb_task, at every report; a driver that stops
    // sends 0 (the core also clears the driver's levels when it stops). A
    // driver that calls it declares abi USB_DRIVER_ABI_POINTER, which an
    // older core refuses.
    void     (*input_mods)(uint32_t levels);

    // ── Screen socket (USB_DRIVER_ABI_POINTER) ──────────────────────────────
    // A display driver reads the screen copy (src/display/screen_out.h): what
    // the panel shows, in its current size (the UI's, or 320x240 in a game on
    // the S3 boards), RGB565 with the high byte first. screen_open in start()
    // or later, screen_close in stop(); the core also closes it when the
    // driver stops, its device goes or its module unloads. One display driver
    // at a time: another's screen_open returns false, as it does when the
    // copy cannot be allocated. While it is open, a change to the screen
    // wakes usb_task, so the driver's tick() runs at once. All five in
    // usb_task. A driver that calls them declares abi USB_DRIVER_ABI_POINTER,
    // which an older core refuses.
    bool            (*screen_open)(void);
    void            (*screen_close)(void);
    bool            (*screen_info)(uint16_t* w, uint16_t* h, uint32_t* gen);
    // The next changed row span: row y, columns x0..x1 inclusive, and the
    // generation it belongs to (a new one: read screen_info again; every row
    // of the new generation is marked). False = nothing pending.
    bool            (*screen_take)(uint16_t* y, uint16_t* x0, uint16_t* x1, uint32_t* gen);
    // Row y of the copy, screen_info's w pixels; NULL when y is not below its
    // h. The row may change while it is read; it is then marked again.
    const uint16_t* (*screen_row)(uint16_t y);

    // ── Claim with named endpoints (USB_DRIVER_ABI_POINTER) ─────────────────
    // As claim_interface, but of the alternate setting's endpoints only the
    // n whose addresses eps[] lists are allocated, each listed once. An
    // allocated endpoint holds one of the controller's host channels from
    // the claim to the release, used or not: a driver that does not use
    // every endpoint of its interface lists the ones it does. A transfer to
    // an endpoint that is not listed fails. release_interface releases the
    // claim. usb_task. A driver that calls it declares abi
    // USB_DRIVER_ABI_POINTER, which an older core refuses.
    bool            (*claim_endpoints)(uint8_t ifnum, uint8_t alt, const uint8_t* eps, uint8_t n);
} UsbHostApi;

// A class driver. Built-ins register this via the core; modules export it
// as the symbol `usbdrv_ops` (fetched with elf_lookup after load).
typedef struct {
    uint32_t    abi;                 // the host API it needs: USB_DRIVER_ABI_VERSION..USB_DRIVER_ABI_MAX
    const char* name;                // short + unique: "audio", "kbd", "msc"

    // Enumeration (usb_task): inspect config_desc(), return true to attach
    // to this device. The driver owns its profile capture (walk the raw
    // descriptor bytes; usb_parse_next_descriptor is available to built-ins,
    // modules walk manually — descriptors are plain packed structs).
    // MUST fully reset the driver's own state at entry (probe is also the
    // per-connect state reset).
    bool (*probe)(const UsbHostApi* api);

    // Optional: when non-NULL, the core starts the driver only while
    // want() is true and stops it (dev_present=true) when it goes false —
    // e.g. audio's routing pref. NULL = want whenever probed.
    bool (*want)(void);

    bool (*start)(const UsbHostApi* api);     // claim + arm; false = failed
    void (*stop)(const UsbHostApi* api, bool dev_present);

    // busy, park, resume: the core does not call them for a module driver;
    // pass NULL. (The built-in audio driver's resume() restarts playback
    // when a USB microphone's stream ends: usb_core.cpp audio_hold.)
    int  (*busy)(void);
    void (*park)(void);
    void (*resume)(void);

    // Optional per-pump-loop hook (LED updates, repeat timers). usb_task.
    void (*tick)(const UsbHostApi* api);

    // Short status fragment for the UI ("1.9GB", "kbd"). Optional.
    void (*status)(char* out, uint32_t n);
} UsbDriverDesc;

#ifdef __cplusplus
}
#endif
