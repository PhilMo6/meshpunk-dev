// USB-OTG host CORE — task, pump, enumeration, registry, pipes, sockets.
//
// The class drivers (audio/kbd/msc, src/usb/usb_drv_*.cpp) attach through the
// UsbDriverDesc registry; everything device-class-specific lives in them.
// This file owns the invariants (see memory: usb-host-experiments):
//   - install the host stack from a task pinned to CORE 1 (esp_intr_alloc is
//     calling-core-local and core 0's slots are full), intr_flags = 0;
//   - on the S3 the internal PHY select is an RTC-domain register that
//     SURVIVES warm resets — restore it to Serial-JTAG on teardown and on
//     boot, or USB serial stays dead (Windows Code 43) until a full power
//     cycle (the T-Display P4's OTG high-speed PHY is its own and its
//     console is a CH343 UART: nothing to restore there);
//   - EP0 control-transfer completions route through the LIBRARY event
//     handler first, so every wait loop must pump BOTH lib and client
//     handlers or control requests silently time out;
//   - an internal-flash write stops both CPUs, and ESP-IDF holds the host
//     library's interrupt (intr_flags 0: not IRAM-safe) until the cache is
//     back: transfers stay in flight across the write and complete after
//     it, so nothing is paused for one;
//   - several devices at once (behind a hub, s_devs): each driver serves the
//     one device it probed true for; the driver call context (s_cur,
//     s_cur_slot: CallCtx) is set around every hook and pipe callback, and
//     the api calls that name no device act on it.
//
// Task/locking model: all driver lifecycle hooks and transfer completions
// run in usb_task (core 1). api->control and api->pipe_xfer are dual-context
// (foreign tasks block on a waiter semaphore that usb_task's pump gives;
// usb_task-context callers self-pump instead).

#include "usb_manager.h"
#include "usb_driver_abi.h"
#include "usb_core_int.h"
#include "../usb_cam.h"             // the camera socket's consumer side
#include "../usb_mic.h"             // the microphone socket's consumer side
#include "../display/screen_out.h"  // the screen socket's copy

#include <Arduino.h>
#include <usb/usb_host.h>
#include <esp_heap_caps.h>
#include <esp_system.h>               // esp_system_abort: a host stop that cannot finish
#include <esp_intr_alloc.h>           // the host interrupt's boot allocation (usb_manager_boot_residents)
#include <soc/usb_dwc_periph.h>       // usb_dwc_info: the controller's interrupt source
#include "../boards/core1_job.h"      // board_run_on_core1
#if CONFIG_IDF_TARGET_ESP32S3
#include <soc/rtc_cntl_struct.h>    // the S3's PHY select (restore_serial_jtag_phy)
#include <soc/usb_serial_jtag_struct.h>
#endif
#include "elf_host.h"               // elf_input_inject + elf_usb_driver_load/unload
#include "usb_fs.h"                 // usb_fs_mounted — Lua bridge status field
#include "meshpunk_sync.h"          // sd_spi_take — SD-base driver-dir scans
#include "heap_fit.h"               // HEAP_FIT: usb_task's stack size
#include "tdeck_link.h"             // peer-link bridge (link socket backend)
#include "power/power_dev.h"        // USB host port power (board)
#include "input/input_dev.h"        // the nav and keyboard step counters
#include "input/input_ext.h"        // the input sockets and each driver's source
#include <dirent.h>                 // POSIX dir walk over the driver bases
#include <sys/stat.h>               // .disabled marker probe
#include <errno.h>                  // driver file errors → the USB log

// The host library's port switch-off, declared in its private header
// (private_include/hub.h), not in usb_host.h. It is to be called from the task
// that runs usb_host_lib_handle_events: usb_task. The S3 and the T-Display P4
// build the vendored copies s3/libraries/usb and p4/libraries/usb (ESP-IDF
// 5.5.6), whose ext_hub.c leaves a hub's interrupt URB alone while it is
// enqueued: with ESP-IDF's own copy this call on an idle host aborts
// (their MESHPUNK.md).
extern "C" esp_err_t hub_port_disable(usb_device_handle_t parent_dev_hdl, uint8_t parent_port_num);

extern "C" {
#include <lua.h>
#include <lauxlib.h>
}

// ── Log line ring (usb task -> Lua poll; serial is dead in host mode) ───────

#define ULOG_LINES    48
#define ULOG_LINE_LEN 96

// The ring's lines: PSRAM, taken in usb_manager_init(). Tasks write and read
// them (no interrupt handler logs).
static char   (*s_log)[ULOG_LINE_LEN] = nullptr;
static uint8_t  s_log_head = 0;
static uint8_t  s_log_tail = 0;
static portMUX_TYPE s_log_mux = portMUX_INITIALIZER_UNLOCKED;

static void ulog_line(const char* line) {
    portENTER_CRITICAL(&s_log_mux);
    strncpy(s_log[s_log_head], line, ULOG_LINE_LEN - 1);
    s_log[s_log_head][ULOG_LINE_LEN - 1] = 0;
    s_log_head = (s_log_head + 1) % ULOG_LINES;
    if (s_log_head == s_log_tail) s_log_tail = (s_log_tail + 1) % ULOG_LINES;
    portEXIT_CRITICAL(&s_log_mux);
#if CONFIG_IDF_TARGET_ESP32P4
    // The T-Display P4's console is a CH343 UART, up throughout host mode,
    // so every line goes to the serial log as well. On the S3 boards the
    // OTG controller owns the USB pins while host mode runs and USB serial
    // is dead: the on-screen panel (ulog_pop) is the only view there.
    SLog.printf("[USB] %s\n", line);
#endif
}

void usbcore_log(const char* fmt, ...) {
    char line[ULOG_LINE_LEN];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    ulog_line(line);
}
#define ulog usbcore_log

// Public wrapper (usb_fs.cpp and other siblings).
void usb_ulog(const char* fmt, ...) {
    char line[ULOG_LINE_LEN];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    ulog_line(line);
}

static bool ulog_pop(char* out) {
    bool got = false;
    portENTER_CRITICAL(&s_log_mux);
    if (s_log_tail != s_log_head) {
        memcpy(out, s_log[s_log_tail], ULOG_LINE_LEN);
        s_log_tail = (s_log_tail + 1) % ULOG_LINES;
        got = true;
    }
    portEXIT_CRITICAL(&s_log_mux);
    return got;
}

// ── Host + device state ──────────────────────────────────────────────────────

static volatile bool            s_running    = false;
static volatile bool            s_stop_req   = false;
static usb_host_client_handle_t s_client     = NULL;
static TaskHandle_t             s_usb_task_handle = nullptr;
static bool                     s_installed  = false;   // usb_host_install succeeded, not uninstalled

#if CONFIG_IDF_TARGET_ESP32S3
// The S3's host FIFO: 200 lines of 4 bytes, split between receive (every IN
// packet), non-periodic transmit (control and bulk OUT) and periodic
// transmit (interrupt and isochronous OUT). The split is fixed when the host
// library is installed (usb_host_config_t.fifo_settings_custom); a pipe
// whose packets do not fit is refused (IDF components/usb/hcd_dwc.c, "EP MPS
// exceeds supported limit"). Limits (components/hal/usb_dwc_hal.c): IN
// packets up to (receive - 2) x 4 bytes, OUT up to lines x 4. Two splits,
// chosen by the attached devices:
//  - devices: receive 104, non-periodic 48, periodic 48 = IN 408, OUT 192.
//    IDF 4.4.7's balanced split (components/usb/hcd_dwc.c v4.4.7,
//    fifo_config_default); the USB audio driver sends 192-byte packets
//    (usb_drv_audio.cpp), and IDF 5.5.6's balanced split gives periodic OUT
//    128 only.
//  - camera: IDF 5.5.6's bias-IN split (hcd_dwc.c, _calculate_fifo_from_bias):
//    receive 152, non-periodic 16, periodic 32 = IN 600, control and bulk
//    OUT 64, periodic OUT 128.
// The last line of the receive FIFO is the controller's own: with the camera
// split, packets over 596 bytes fail (Espressif's usb_host_uvc 2.6.0,
// private_include/uvc_idf_version_priv.h). fifo_in_limit() is that bound,
// (receive - 3) x 4 bytes, and what api->in_packet_max tells a driver.
// A device with a video interface whose isochronous IN packets are larger
// than the devices split carries, and with a driver bound, needs the camera
// split; an audio dongle needs the devices split; every other device runs
// under either. A device that needs the other split than the installed one
// gets the host library installed again with it (host_reinstall), and every
// attached device enumerates again; so the split changes at most once until
// every device has gone (a camera and an audio dongle at once: the second
// one's driver fails at its pipe). The split stays installed for the next
// host session.
enum FifoSplit : uint8_t { SPLIT_DEVICES, SPLIT_CAMERA, SPLIT_EITHER };   // EITHER: a need, never installed
static FifoSplit s_split         = SPLIT_DEVICES;   // the installed split
static FifoSplit s_split_next    = SPLIT_DEVICES;   // describe_device: install this one
static bool      s_split_change  = false;           // describe_device asked for a reinstall
static bool      s_split_changed = false;           // changed since the device table was last empty

static const char* split_name(FifoSplit s) {
    return s == SPLIT_CAMERA ? "camera" : s == SPLIT_DEVICES ? "devices" : "either";
}

static uint32_t fifo_rx_lines(FifoSplit s) { return s == SPLIT_CAMERA ? 152 : 104; }
static uint32_t fifo_in_limit(FifoSplit s) { return (fifo_rx_lines(s) - 3) * 4; }
#endif

#if CONFIG_IDF_TARGET_ESP32P4
// The P4's high-speed port would reach a full/low-speed device behind a
// high-speed hub only through the hub's transaction translator, which the
// host library does not drive: it refuses such a device
// (usb_host_lib_fsls_wanted()). The usb_task loop then installs the library
// again full/low-speed only (p4/libraries/usb, fsls_only: HCFG.FSLSSupp),
// so the core answers no high-speed chirp, a high-speed hub runs at full
// speed, and every attached device enumerates again at full or low speed,
// isochronous pipes (cameras, audio) included, as on the S3 boards
// (host_reinstall_fs). The mode ends when host mode stops, or when every
// device it served has gone (s_fs_idle) and the device that connects next is
// on the port itself, not behind a hub: the library is installed again
// without it and that device enumerates again (s_fs_leave), at high speed
// when it has it. A hub does not count as that device, and a device that
// connects while the mode still serves one changes nothing.
static bool s_fs_only  = false;
static bool s_fs_idle  = false;         // full-speed-only mode is on and the device table emptied by a disconnect
static bool s_fs_leave = false;         // describe_device asked for the reinstall without it
#endif

static void (*s_prefs_save)()   = nullptr;

enum UsbKind { UKIND_NONE, UKIND_AUDIO, UKIND_HID, UKIND_MSC, UKIND_CDC, UKIND_HUB, UKIND_VIDEO, UKIND_OTHER };

struct UsbDeviceInfo {
    bool     connected;
    uint16_t vid, pid;
    char     product[32];
    UsbKind  kind;
    uint32_t rate;      // AUDIO: chosen sample rate (via usbcore_note_audio)
    uint8_t  bits;      // AUDIO: bit depth
};

// ── Attached devices ─────────────────────────────────────────────────────────
// Up to USB_MAX_DEVICES at once (behind a hub). A hub itself is not kept: the
// host library's hub driver runs it, and every device behind it arrives as
// its own NEW_DEV event. usb_task reads and writes the table; the Lua side
// (_usb_device) copies the info fields without a lock, as it read the one
// device's before (a torn read shows a stale field for one call).

#define USB_MAX_DEVICES 4
#define USB_DEV_IFACES  12           // interfaces kept of one device
#define USB_DEV_DECLINES 4           // drivers that gave up on one device, kept by name

// One interface of a device, from its alternate setting 0. A HID interface
// also carries the first usage page and usage of its report descriptor (what
// kind of HID device it is: 1/6 a keyboard, 1/2 a mouse, 1/5 a gamepad, 1/4
// a joystick); 0/0 for every other class and when the device did not send
// the descriptor.
struct UsbIface {
    uint8_t  num, cls, sub, proto;
    uint16_t usage_page, usage;
};

struct UsbDev {
    usb_device_handle_t      dev;    // NULL = a free entry
    uint8_t                  addr;
    uint8_t                  port;   // the hub port it is on (usb_device_info_t.parent); 0 = the board's own port
    bool                     gone;   // DEV_GONE arrived for it
    const usb_device_desc_t* dd;     // cached descriptors, valid open..close;
    const usb_config_desc_t* cfg;    //   drivers read them through the api
    UsbDeviceInfo            info;
    UsbIface                 ifs[USB_DEV_IFACES];
    uint8_t                  nifs;
    uint32_t                 video_in_max;   // largest isochronous IN packet of a video interface
    // Isochronous endpoints whose pipe a transfer error has halted in the
    // host library (iso_ep_bit): core_pipe_close flushes the transfers that
    // wait behind the error.
    uint32_t                 iso_halted;
    // The drivers that gave up on this device (driver_gave_up), by the first
    // 11 characters of their names: none of them is offered it again while
    // it stays attached.
    char                     declined[USB_DEV_DECLINES][12];
    uint8_t                  ndeclined;
};
static UsbDev s_devs[USB_MAX_DEVICES];

// The devices switched off in this host session (their hub ports disabled:
// by _usb_port_off through port_off_dev, or by the host library after
// kept_filter refused them), for _usb_device().off. A device switched off
// again takes its entry again, one that is back attached leaves the list
// (off_forget), and host mode's start clears it. usb_task writes an entry
// before it counts it.
#define USB_MAX_OFF 4
struct UsbOffDev {
    uint16_t vid, pid;
    char     product[32];
    uint8_t  port;
};
static UsbOffDev    s_off[USB_MAX_OFF];
static volatile int s_noff    = 0;
static volatile int s_off_req = -1;     // the address _usb_port_off asked for; -1 = none

// The devices the user keeps switched off: USB_OFF_FILE, one a line,
// "VVVV:PPPP name" (VID and PID in hex; the name is what the app's page and
// the log show). USB Host writes the file (its devices page). kept_load
// reads up to USB_OFF_LINES lines of it into s_kept, in usb_task, when host
// mode starts and at every _usb_port_off (USB Host writes the file, then
// asks for the switch-off). kept_filter looks in s_kept: it runs inside the
// host library's processing, where it must not block, so it reads no file.
// s_kept is PSRAM, allocated by the first load that finds the file and
// freed when host mode stops.
#define USB_OFF_FILE  "/littlefs/meshpunk/usb_off"
#define USB_OFF_LINES 16
struct UsbKept {
    uint16_t vid, pid;
    char     name[32];
};
static UsbKept* s_kept  = NULL;
static int      s_nkept = 0;

// The controller's host channels (usb_host_lib_channels: 8 on the S3, 16 on
// the P4's high-speed port) and how many are allocated, read by usb_task
// once a pass (chan_service) for _usb_device().channels; 0 while host mode is
// off. A device holds one from its enumeration, a hub two, and a claim one
// per endpoint it allocates.
static volatile int s_chan_total  = 0;
static volatile int s_chan_in_use = 0;
// The allocated count at the latest claim that failed for want of a channel
// (core_claim); -1 = none since the waiting drivers were last tried. A count
// below it means a channel came free (chan_service).
static int s_chan_wait_mark = -1;

// The device and the registry slot of the driver call in progress
// (usb_task): set around every driver hook and pipe callback (CallCtx,
// below), so the api calls that name no device act on that driver's.
static UsbDev* s_cur      = NULL;
static int     s_cur_slot = -1;

// NEW_DEV addresses not opened yet, oldest first. client_event_cb runs
// inside usb_host_client_handle_events, which only usb_task calls.
#define NEW_ADDR_MAX 8
static uint8_t s_new_addrs[NEW_ADDR_MAX];
static int     s_new_count = 0;

static UsbDev* dev_by_handle(usb_device_handle_t h) {
    for (int i = 0; i < USB_MAX_DEVICES; i++)
        if (h && s_devs[i].dev == h) return &s_devs[i];
    return NULL;
}

static int dev_count(void) {
    int n = 0;
    for (int i = 0; i < USB_MAX_DEVICES; i++)
        if (s_devs[i].dev) n++;
    return n;
}

static const char* kind_name(UsbKind k) {
    switch (k) {
        case UKIND_AUDIO: return "audio";
        case UKIND_HID:   return "HID";
        case UKIND_MSC:   return "storage";
        case UKIND_CDC:   return "serial";
        case UKIND_HUB:   return "hub";
        case UKIND_VIDEO: return "camera";
        case UKIND_OTHER: return "other";
        default:          return "none";
    }
}

usb_host_client_handle_t usbcore_client(void) { return s_client; }
usb_device_handle_t      usbcore_dev(void)    { return s_cur ? s_cur->dev : NULL; }

void usbcore_note_audio(uint32_t rate, uint8_t bits) {
    if (!s_cur) return;
    s_cur->info.kind = UKIND_AUDIO;
    s_cur->info.rate = rate;
    s_cur->info.bits = bits;
}

// ── Driver registry ──────────────────────────────────────────────────────────
// Fixed slots; built-ins register from usb_manager_init in lifecycle order
// (audio, kbd, msc — the monolith's want-block order). Iteration is always
// forward, matching the old explicit call order for start/stop/DEV_GONE/
// teardown alike. Mutations happen pre-task (built-ins) or in usb_task
// (dynamic drivers); Lua-facing reads snapshot booleans only.

#define USB_MAX_DRIVERS 8

struct DrvSlot {
    const UsbDriverDesc* d;
    bool  probed;           // bound to the device s_devs[dev]
    bool  running;
    bool  builtin;
    int8_t dev;             // index into s_devs, -1 = no device
    void* mod;              // elf module handle (dynamic drivers only)
    char  dir[32];          // the install dir it was loaded from (dynamic drivers only)
    const char* base;       //   and that dir's parent, "L:/usb_drivers" or "S:/meshpunk/usb_drivers"
    // The driver's input source (input_ext.h): its held keys and its
    // pointer. Opened with the slot, cleared whenever the driver stops or
    // the host starts, closed with the slot; -1 when the table was full
    // (the driver's input then goes nowhere, logged).
    int8_t  src;
    // Per-driver config blob (the install dir's `conf` file, re-read each
    // attach; heap-caps alloc, freed on slot removal) + the publish channel.
    uint8_t* conf;
    uint32_t conf_len;
    uint8_t  pub[64];
    uint8_t  pub_len;
    uint32_t pub_seq;
    // The driver's one open file (api file_*); usb_task only.
    FILE*    file;
    bool     file_sd;
    uint32_t file_size;
    // Host channels (usb_task only). chan_short: a claim of the driver's
    // failed for want of a channel during its latest start (core_claim).
    // chan_wait: that start failed, so the driver waits for a channel: the
    // loop does not start it again until chan_service has probed it again.
    bool     chan_short;
    bool     chan_wait;
};

#define DRV_CONF_MAX 1024
static DrvSlot s_drv[USB_MAX_DRIVERS];
static int     s_ndrv = 0;
// Guards slot add/remove/compaction (usb_task) vs the Lua-side snapshot
// (_usb_drivers, core 0). Flag flips alone are atomic; the array shape isn't.
static portMUX_TYPE s_reg_mux = portMUX_INITIALIZER_UNLOCKED;

void usb_registry_add_builtin(const UsbDriverDesc* d) {
    if (!d || s_ndrv >= USB_MAX_DRIVERS) return;
    if (d->abi < USB_DRIVER_ABI_VERSION || d->abi > USB_DRIVER_ABI_MAX) return;
    const int src = input_ext_open();
    if (src < 0) ulog("drv: %s: no free input source, its input goes nowhere", d->name);
    portENTER_CRITICAL(&s_reg_mux);
    s_drv[s_ndrv].d        = d;
    s_drv[s_ndrv].probed   = false;
    s_drv[s_ndrv].running  = false;
    s_drv[s_ndrv].builtin  = true;
    s_drv[s_ndrv].dev      = -1;
    s_drv[s_ndrv].mod      = NULL;
    s_drv[s_ndrv].dir[0]   = 0;
    s_drv[s_ndrv].base     = NULL;
    s_drv[s_ndrv].src      = (int8_t)src;
    s_drv[s_ndrv].conf     = NULL;
    s_drv[s_ndrv].conf_len = 0;
    s_drv[s_ndrv].pub_len  = 0;
    s_drv[s_ndrv].pub_seq  = 0;
    s_drv[s_ndrv].file     = NULL;
    s_drv[s_ndrv].chan_short = false;
    s_drv[s_ndrv].chan_wait  = false;
    s_ndrv++;
    portEXIT_CRITICAL(&s_reg_mux);
}

static DrvSlot* slot_by_name(const char* name) {
    for (int i = 0; i < s_ndrv; i++)
        if (strcmp(s_drv[i].d->name, name) == 0) return &s_drv[i];
    return NULL;
}

// A driver named `name` is bound to a device (any of them).
bool usb_registry_probed(const char* name) {
    DrvSlot* s = slot_by_name(name);
    return s && s->probed;
}

static UsbDev* slot_dev(int i) { return s_drv[i].dev >= 0 ? &s_devs[s_drv[i].dev] : NULL; }

// A driver named `name` is bound to device ud.
static bool drv_bound(const char* name, const UsbDev* ud) {
    DrvSlot* s = slot_by_name(name);
    return s && s->probed && s->dev == (int)(ud - s_devs);
}

// A driver named `name` gave up on device ud (UsbDev.declined).
static bool drv_declined(const UsbDev* ud, const char* name) {
    for (int k = 0; k < ud->ndeclined; k++)
        if (strncmp(ud->declined[k], name, sizeof(ud->declined[k]) - 1) == 0) return true;
    return false;
}

static int slot_index_by_desc(const UsbDriverDesc* d) {
    for (int i = 0; i < s_ndrv; i++)
        if (s_drv[i].d == d) return i;
    return -1;
}

// The driver call context (s_cur, s_cur_slot) for the scope of one driver
// call, put back afterwards: pipe callbacks run nested inside hooks that
// pump the event handlers.
struct CallCtx {
    UsbDev* prev_dev;
    int     prev_slot;
    CallCtx(int slot, UsbDev* dev) : prev_dev(s_cur), prev_slot(s_cur_slot) {
        s_cur      = dev;
        s_cur_slot = slot;
    }
    ~CallCtx() {
        s_cur      = prev_dev;
        s_cur_slot = prev_slot;
    }
};

// ── Dynamic drivers: manifest matching + attach-time load/unload ────────────
// Installed drivers live in per-driver dirs under L:/usb_drivers/ and
// S:/meshpunk/usb_drivers/, each holding the module (DRV_ELF_EXT below), a
// `match` manifest (one `class/subclass/protocol` hex pattern per line, `*`
// wildcards), the store's .version, and optionally a `.disabled` marker. At
// device attach — after the interface walk, before probes — every enabled
// dir whose manifest matches an interface triple of the device is loaded
// into the driver pool
// and registered; probe-false and detach unload again. Nothing is ever
// loaded for devices that don't match, and installs activate on the next
// plug (no restart). All of this runs in usb_task.

#define DYN_MAX_TRIPLES 16

// The module file a driver dir holds for this CPU: <name>.drv.elf (Xtensa),
// <name>.drv.rv32.elf on the T-Display P4 (RISC-V; the ".rv32.elf" naming of
// elf_arch_path and of the catalog's files_rv32, lib/downloader.lua).
#if CONFIG_IDF_TARGET_ESP32P4
#define DRV_ELF_EXT ".drv.rv32.elf"
#else
#define DRV_ELF_EXT ".drv.elf"
#endif

struct IfTriple { uint8_t cls, sub, proto; };

static bool match_field(const char* tok, uint8_t v) {
    while (*tok == ' ') tok++;
    if (tok[0] == '*') return true;
    return (uint8_t)strtoul(tok, NULL, 16) == v;
}

// One manifest line "cc/ss/pp" vs the device's interface triples.
static bool match_line(char* line, const IfTriple* t, int nt) {
    char* c1 = strchr(line, '/'); if (!c1) return false;
    char* c2 = strchr(c1 + 1, '/'); if (!c2) return false;
    *c1 = 0; *c2 = 0;
    for (int i = 0; i < nt; i++)
        if (match_field(line, t[i].cls) &&
            match_field(c1 + 1, t[i].sub) &&
            match_field(c2 + 1, t[i].proto)) return true;
    return false;
}

// Structural validation of a module's exported ops.
static bool dyn_desc_valid(const UsbDriverDesc* d) {
    if (!d || d->abi < USB_DRIVER_ABI_VERSION || d->abi > USB_DRIVER_ABI_MAX) return false;
    return d->name && d->name[0] && d->probe && d->start && d->stop;
}

static void slot_file_close(DrvSlot* s) {
    if (!s->file) return;
    if (s->file_sd) sd_spi_take();
    fclose(s->file);
    if (s->file_sd) sd_spi_release();
    s->file = NULL;
}

// The slot's input source holds nothing: no keys, no buttons, and with no
// mouse left the cursor has none. Called whenever the driver stops.
static void slot_input_clear(DrvSlot* s) {
    input_ext_clear(s->src);
}

static void slot_screen_release(const DrvSlot* s);   // the screen socket, below

// Remove one dynamic slot (must not be running) and unload its module.
static void dyn_remove_slot(int i) {
    slot_screen_release(&s_drv[i]);
    slot_file_close(&s_drv[i]);
    input_ext_close(s_drv[i].src);
    void*    mod  = s_drv[i].mod;
    uint8_t* conf = s_drv[i].conf;
    portENTER_CRITICAL(&s_reg_mux);
    for (int j = i; j < s_ndrv - 1; j++) s_drv[j] = s_drv[j + 1];
    s_ndrv--;
    portEXIT_CRITICAL(&s_reg_mux);
    if (conf) heap_caps_free(conf);
    elf_usb_driver_unload(mod);
}

static void dyn_unload_all(void) {
    for (int i = s_ndrv - 1; i >= 0; i--)
        if (!s_drv[i].builtin) dyn_remove_slot(i);
}

static void dyn_unload_unprobed(void) {
    for (int i = s_ndrv - 1; i >= 0; i--)
        if (!s_drv[i].builtin && !s_drv[i].probed) dyn_remove_slot(i);
}

// Scan both driver bases and load every enabled, manifest-matching module.
static void dyn_scan_and_load(const IfTriple* triples, int ntriples) {
    struct Base { const char* vfs; const char* drv; bool sd; };
    static const Base kBases[] = {
        { "/littlefs/usb_drivers",    "L:/usb_drivers",          false },
        { "/sd/meshpunk/usb_drivers", "S:/meshpunk/usb_drivers", true  },
    };
    char loaded[USB_MAX_DRIVERS][32];
    int  nloaded = 0;

    for (size_t b = 0; b < sizeof(kBases) / sizeof(kBases[0]); b++) {
        const Base& base = kBases[b];
        if (base.sd) sd_spi_take();              // POSIX /sd access needs the bus
        DIR* dir = opendir(base.vfs);
        if (!dir) { if (base.sd) sd_spi_release(); continue; }   // base absent

        struct dirent* de;
        while ((de = readdir(dir)) != NULL) {
            if (de->d_name[0] == '.') continue;

            bool dup = false;                    // L: beats S: by dir name
            for (int i = 0; i < nloaded; i++)
                if (strncmp(loaded[i], de->d_name, 32) == 0) { dup = true; break; }
            if (dup) { ulog("drv: %s on both drives — L: wins", de->d_name); continue; }
            // Loaded already, for a device attached before this one: a driver
            // serves one device at a time.
            bool resident = false;
            for (int i = 0; i < s_ndrv; i++)
                if (!s_drv[i].builtin && strncmp(s_drv[i].dir, de->d_name, sizeof(s_drv[i].dir)) == 0) {
                    resident = true;
                    break;
                }
            if (resident) continue;
            if (s_ndrv >= USB_MAX_DRIVERS) {
                ulog("drv: registry full — skipping %s", de->d_name);
                continue;
            }

            char p[192];
            struct stat st;
            snprintf(p, sizeof(p), "%s/%s/.disabled", base.vfs, de->d_name);
            if (stat(p, &st) == 0) continue;     // disabled: never load

            // Manifest match (no manifest = never matches).
            snprintf(p, sizeof(p), "%s/%s/match", base.vfs, de->d_name);
            FILE* mf = fopen(p, "r");
            if (!mf) continue;
            bool hit = false;
            char line[48];
            while (!hit && fgets(line, sizeof(line), mf))
                hit = match_line(line, triples, ntriples);
            fclose(mf);
            if (!hit) continue;

            // Find the module file.
            char elfname[64] = {0};
            snprintf(p, sizeof(p), "%s/%s", base.vfs, de->d_name);
            DIR* sub = opendir(p);
            if (sub) {
                struct dirent* fe;
                const size_t ext_n = sizeof(DRV_ELF_EXT) - 1;
                while ((fe = readdir(sub)) != NULL) {
                    size_t n = strlen(fe->d_name);
                    if (n > ext_n && strcmp(fe->d_name + n - ext_n, DRV_ELF_EXT) == 0) {
                        strncpy(elfname, fe->d_name, sizeof(elfname) - 1);
                        break;
                    }
                }
                closedir(sub);
            }
            if (!elfname[0]) { ulog("drv: %s has no %s", de->d_name, DRV_ELF_EXT); continue; }

            char epath[192];
            snprintf(epath, sizeof(epath), "%s/%s/%s", base.drv, de->d_name, elfname);
            const void* ops = NULL;
            void* mod = elf_usb_driver_load(epath, &ops);   // re-takes the SD lock
            if (!mod) continue;                              // (recursive) as needed
            const UsbDriverDesc* d = (const UsbDriverDesc*)ops;
            if (!dyn_desc_valid(d)) {
                ulog("drv: %s invalid ops (abi %u, need %u..%u)", de->d_name,
                     d ? (unsigned)d->abi : 0, (unsigned)USB_DRIVER_ABI_VERSION,
                     (unsigned)USB_DRIVER_ABI_MAX);
                elf_usb_driver_unload(mod);
                continue;
            }

            // Optional per-driver config (the `conf` file beside the elf).
            // Re-read on every attach: replug applies new config.
            uint8_t* conf = NULL;
            uint32_t conf_len = 0;
            snprintf(p, sizeof(p), "%s/%s/conf", base.vfs, de->d_name);
            FILE* cf = fopen(p, "r");
            if (cf) {
                conf = (uint8_t*)heap_caps_malloc(DRV_CONF_MAX,
                                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                if (conf) {
                    conf_len = fread(conf, 1, DRV_CONF_MAX - 1, cf);
                    conf[conf_len] = 0;   // NUL for text-parsing drivers
                }
                fclose(cf);
            }

            const int src = input_ext_open();
            if (src < 0) ulog("drv: %s: no free input source, its input goes nowhere", d->name);
            portENTER_CRITICAL(&s_reg_mux);
            s_drv[s_ndrv].d        = d;
            s_drv[s_ndrv].probed   = false;
            s_drv[s_ndrv].running  = false;
            s_drv[s_ndrv].builtin  = false;
            s_drv[s_ndrv].dev      = -1;
            s_drv[s_ndrv].mod      = mod;
            strncpy(s_drv[s_ndrv].dir, de->d_name, sizeof(s_drv[s_ndrv].dir) - 1);
            s_drv[s_ndrv].dir[sizeof(s_drv[s_ndrv].dir) - 1] = 0;
            s_drv[s_ndrv].base     = base.drv;
            s_drv[s_ndrv].src      = (int8_t)src;
            s_drv[s_ndrv].conf     = conf;
            s_drv[s_ndrv].conf_len = conf_len;
            s_drv[s_ndrv].pub_len  = 0;
            s_drv[s_ndrv].pub_seq  = 0;
            s_drv[s_ndrv].file     = NULL;
            s_drv[s_ndrv].chan_short = false;
            s_drv[s_ndrv].chan_wait  = false;
            s_ndrv++;
            portEXIT_CRITICAL(&s_reg_mux);
            strncpy(loaded[nloaded], de->d_name, 31);
            loaded[nloaded][31] = 0;
            if (nloaded < USB_MAX_DRIVERS - 1) nloaded++;
        }
        closedir(dir);
        if (base.sd) sd_spi_release();
    }
}

// ── PHY restore (S3: RTC-domain; survives warm reset) ───────────────────────
// Hand-inlined usb_phy_ll_int_jtag_enable() — hal/usb_phy_ll.h can't be
// included from C++ (an unrelated inline copies a volatile struct).
// Non-static: usb_msc_dev.cpp calls it when a drive-mode session ends.
// The S3 shares one PHY between USB-Serial-JTAG and OTG; the T-Display P4's
// OTG high-speed PHY is its own and its console is a CH343 UART, so there
// is nothing to hand back on that board.
void restore_serial_jtag_phy() {
#if CONFIG_IDF_TARGET_ESP32S3
    USB_SERIAL_JTAG.conf0.phy_sel           = 0;
    USB_SERIAL_JTAG.conf0.pad_pull_override = 0;
    USB_SERIAL_JTAG.conf0.dp_pullup         = 1;
    USB_SERIAL_JTAG.conf0.usb_pad_enable    = 1;
    RTCCNTL.usb_conf.sw_hw_usb_phy_sel = 1;
    RTCCNTL.usb_conf.sw_usb_phy_sel    = 0;
#endif
}

// ── Enumeration events + helpers ─────────────────────────────────────────────

// usbcore_ctrl_req's transfer has completed (usb_task). A transfer the
// request gave up on carries itself as its context and is freed here: the
// host library holds a submitted transfer until its completion, and
// usb_host_transfer_free does not test for that. A transfer given up on is
// canceled where it is given up (ctrl_given_up), so its completion comes at
// the library's next processing, not when the device answers or is unplugged.
static volatile bool s_ctrl_done = false;

// Control transfers given up on and not yet returned by the host library.
// usb_host_device_close asserts on a device with a control transfer in
// flight (usbh_dev_close), so device_release waits for them
// (ctrl_orphans_drain).
static portMUX_TYPE s_orphan_lock = portMUX_INITIALIZER_UNLOCKED;
static int s_ctrl_orphans = 0;
static void ctrl_orphans_add(int n) {
    portENTER_CRITICAL(&s_orphan_lock);
    s_ctrl_orphans += n;
    portEXIT_CRITICAL(&s_orphan_lock);
}

// A control transfer nobody waits for any more (its context is already the
// transfer itself): counted, and canceled in the host library
// (usb_host_device_cancel_control: the device's default endpoint is flushed),
// which returns it through its callback. Any task.
static void ctrl_given_up(usb_device_handle_t dev) {
    ctrl_orphans_add(1);
    usb_host_device_cancel_control(s_client, dev);
}

// Before a device is closed (usb_task): the transfers given up on come back.
// Each was canceled where it was given up; the library returns them as it
// processes, which the passes here let it do, for up to 1 s. One that stays
// out on this device ends in the library's assert at the close.
static void ctrl_orphans_drain(usb_device_handle_t dev) {
    if (s_ctrl_orphans <= 0) return;
    usb_host_device_cancel_control(s_client, dev);
    for (int i = 0; i < 100 && s_ctrl_orphans > 0; i++) {
        uint32_t f = 0;
        usb_host_lib_handle_events(0, &f);
        usb_host_client_handle_events(s_client, pdMS_TO_TICKS(10));
    }
    if (s_ctrl_orphans > 0)
        ulog("USB: %d control transfer(s) not returned after their cancel", s_ctrl_orphans);
}

static void ctrl_cb(usb_transfer_t* t) {
    if (t->context) {
        usb_host_transfer_free(t);
        ctrl_orphans_add(-1);
        return;
    }
    s_ctrl_done = true;
}

static void client_event_cb(const usb_host_client_event_msg_t* msg, void*) {
    if (msg->event == USB_HOST_CLIENT_EVENT_NEW_DEV) {
        if (s_new_count < NEW_ADDR_MAX) s_new_addrs[s_new_count++] = msg->new_dev.address;
        else ulog("device addr %u not opened: %d devices waiting", msg->new_dev.address, s_new_count);
    } else if (msg->event == USB_HOST_CLIENT_EVENT_DEV_GONE) {
        UsbDev* ud = dev_by_handle(msg->dev_gone.dev_hdl);
        if (ud) ud->gone = true;
    }
}

// A string descriptor as ASCII; a code unit outside it becomes '?'. The text
// ends at the descriptor's length or at its first zero code unit (the Brio
// 101's product string is "Brio 101" and eight zeros).
static void str_desc_ascii(const usb_str_desc_t* sd, char* out, int out_len) {
    int n = 0;
    if (sd) {
        int chars = (sd->bLength - 2) / 2;
        for (int i = 0; i < chars && n < out_len - 1; i++) {
            uint16_t c = sd->wData[i];
            if (c == 0) break;
            out[n++] = (c >= 0x20 && c < 0x7F) ? (char)c : '?';
        }
    }
    out[n] = 0;
}

static const char* class_name(uint8_t cls) {
    switch (cls) {
        case USB_CLASS_PER_INTERFACE: return "per-interface";
        case USB_CLASS_AUDIO:         return "AUDIO";
        case USB_CLASS_COMM:          return "comm";
        case USB_CLASS_HID:           return "HID";
        case USB_CLASS_MASS_STORAGE:  return "mass storage";
        case USB_CLASS_HUB:           return "hub";
        case USB_CLASS_CDC_DATA:      return "cdc data";
        case 0x0E:                    return "video";
        case USB_CLASS_VENDOR_SPEC:   return "vendor";
        default:                      return "other";
    }
}

static UsbKind class_to_kind(uint8_t cls) {
    switch (cls) {
        case USB_CLASS_AUDIO:        return UKIND_AUDIO;
        case USB_CLASS_HID:          return UKIND_HID;
        case USB_CLASS_MASS_STORAGE: return UKIND_MSC;
        case USB_CLASS_COMM:
        case USB_CLASS_CDC_DATA:     return UKIND_CDC;
        case USB_CLASS_HUB:          return UKIND_HUB;
        case 0x0E:                   return UKIND_VIDEO;
        default:                     return UKIND_OTHER;
    }
}

// ── EP0 control request — usb_task context ONLY (self-pumping) ──────────────

bool usbcore_ctrl_req(uint8_t bmReqType, uint8_t bReq, uint16_t wValue,
                      uint16_t wIndex, const uint8_t* data, uint16_t wLength) {
    if (!s_cur || !s_cur->dev) return false;      // the calling driver's device
    usb_transfer_t* t = NULL;
    if (usb_host_transfer_alloc(8 + wLength, 0, &t) != ESP_OK) return false;
    uint8_t* b = t->data_buffer;
    b[0] = bmReqType; b[1] = bReq;
    b[2] = wValue & 0xFF;  b[3] = wValue >> 8;
    b[4] = wIndex & 0xFF;  b[5] = wIndex >> 8;
    b[6] = wLength & 0xFF; b[7] = wLength >> 8;
    if (data && wLength) memcpy(b + 8, data, wLength);
    t->num_bytes        = 8 + wLength;
    t->device_handle    = s_cur->dev;
    t->bEndpointAddress = 0;
    t->callback         = ctrl_cb;
    t->context          = NULL;
    s_ctrl_done = false;
    if (usb_host_transfer_submit_control(s_client, t) != ESP_OK) {
        usb_host_transfer_free(t);
        return false;
    }
    // Pump BOTH handlers — EP0 completes on the default pipe (library-owned).
    for (int i = 0; i < 100 && !s_ctrl_done; i++) {
        uint32_t flags = 0;
        usb_host_lib_handle_events(0, &flags);
        usb_host_client_handle_events(s_client, pdMS_TO_TICKS(10));
    }
    if (!s_ctrl_done) {
        t->context = t;                 // still with the host library: ctrl_cb frees it
        ctrl_given_up(t->device_handle);
        ulog("ctrl %02X/%u: no answer in 1 s, given up", bmReqType, bReq);
        return false;
    }
    bool ok = t->status == USB_TRANSFER_STATUS_COMPLETED;
    if (!ok)
        ulog("ctrl %02X/%u: %s", bmReqType, bReq,
             t->status == USB_TRANSFER_STATUS_STALL ? "STALL" : "error");
    usb_host_transfer_free(t);
    return ok;
}

// ── Dual-context wait primitive ──────────────────────────────────────────────
// On usb_task the pump isn't running (we ARE usb_task) — pump events until
// the flag. Foreign tasks block on the semaphore the usb_task pump gives.

static bool core_wait(volatile bool* flag, SemaphoreHandle_t sem, uint32_t timeout_ms) {
    if (xTaskGetCurrentTaskHandle() == s_usb_task_handle) {
        uint32_t t0 = millis();
        while (!*flag) {
            uint32_t f = 0;
            usb_host_lib_handle_events(0, &f);
            usb_host_client_handle_events(s_client, pdMS_TO_TICKS(10));
            if (millis() - t0 > timeout_ms) return false;
        }
        return true;
    }
    // The flag decides; the semaphore only wakes the waiter. A give can
    // arrive late, after the wait it was meant for has ended, and then wakes
    // the next wait on the same semaphore.
    const TickType_t t0    = xTaskGetTickCount();
    const TickType_t total = pdMS_TO_TICKS(timeout_ms);
    for (;;) {
        if (*flag) return true;
        const TickType_t gone = xTaskGetTickCount() - t0;
        if (gone >= total) return false;
        xSemaphoreTake(sem, total - gone);
    }
}

// ── Pipe layer (the generalized MSC transaction engine) ─────────────────────

#define PIPE_IO_TIMEOUT_FLOOR 1

struct UsbPipe {
    usb_transfer_t*   xf;
    usb_device_handle_t  dev;          // the device it was opened for
    const UsbDriverDesc* owner;        // the driver that opened it (callback context)
    uint8_t           ep;
    uint16_t          mps;
    volatile int      in_flight;      // 0/1
    volatile bool     done_flag;      // sync wait
    SemaphoreHandle_t done_sem;
    bool              async_mode;
    bool              closing;        // core_pipe_close runs: no new submit
    bool              given_up;       // core_pipe_close returned with the transfer in flight: its completion frees the pipe
    uint8_t           iso_packets;    // an isochronous pipe: packets a transfer (mps = bytes a packet); else 0
    bool              iso_err_said;   // an isochronous transfer's error status was logged (once a pipe)
    bool              iso_sub_said;   // a refused isochronous submit was logged (once a pipe)
    void (*acb)(UsbPipe*, UsbXferResult, uint32_t, void*);
    void (*icb)(UsbPipe*, UsbXferResult, void*);   // isochronous completion
    void* actx;
};

static UsbXferResult map_status(usb_transfer_status_t st) {
    switch (st) {
        case USB_TRANSFER_STATUS_COMPLETED: return USB_XFER_OK;
        case USB_TRANSFER_STATUS_STALL:     return USB_XFER_STALL;
        case USB_TRANSFER_STATUS_TIMED_OUT: return USB_XFER_TIMEOUT;
        case USB_TRANSFER_STATUS_NO_DEVICE: return USB_XFER_NO_DEVICE;
        case USB_TRANSFER_STATUS_CANCELED:  return USB_XFER_CANCELED;
        default:                            return USB_XFER_ERROR;
    }
}

// The host library's transfer status by name, for the log.
static const char* xfer_status_name(usb_transfer_status_t st) {
    switch (st) {
        case USB_TRANSFER_STATUS_COMPLETED: return "completed";
        case USB_TRANSFER_STATUS_ERROR:     return "error";
        case USB_TRANSFER_STATUS_TIMED_OUT: return "timed out";
        case USB_TRANSFER_STATUS_CANCELED:  return "canceled";
        case USB_TRANSFER_STATUS_STALL:     return "stall";
        case USB_TRANSFER_STATUS_NO_DEVICE: return "no device";
        case USB_TRANSFER_STATUS_OVERFLOW:  return "overflow";
        case USB_TRANSFER_STATUS_SKIPPED:   return "skipped";
        default:                            return "?";
    }
}

// An endpoint address as a bit of UsbDev.iso_halted: its number, + 16 for IN.
static inline uint32_t iso_ep_bit(uint8_t ep) {
    return 1u << ((ep & 0x0F) + ((ep & 0x80) ? 16 : 0));
}

// The pipe's transfer, semaphore and object (no transfer in flight).
static void pipe_free(UsbPipe* p) {
    usb_host_transfer_free(p->xf);
    vSemaphoreDelete(p->done_sem);
    free(p);
}

static void pipe_cb(usb_transfer_t* t) {
    UsbPipe* p = (UsbPipe*)t->context;
    p->in_flight = 0;                 // before the callback so it can resubmit
    if (p->given_up) {                // its driver closed it and may be unloaded: nobody is called
        pipe_free(p);
        return;
    }
    if (p->async_mode) {
        if (p->acb) {
            CallCtx c(slot_index_by_desc(p->owner), dev_by_handle(p->dev));
            p->acb(p, map_status(t->status), t->actual_num_bytes, p->actx);
        }
    } else {
        p->done_flag = true;
        xSemaphoreGive(p->done_sem);
    }
}

// For the calling driver's device (usb_task: drivers open pipes in start()).
static UsbPipe* core_pipe_open(uint8_t ep_addr, uint16_t mps, uint32_t buf_len) {
    if (!s_cur || !s_cur->dev) return NULL;
    UsbPipe* p = (UsbPipe*)calloc(1, sizeof(UsbPipe));
    if (!p) return NULL;
    p->dev   = s_cur->dev;
    p->owner = s_cur_slot >= 0 ? s_drv[s_cur_slot].d : NULL;
    p->ep  = ep_addr;
    p->mps = mps ? mps : 64;
    p->done_sem = xSemaphoreCreateBinary();
    if (!p->done_sem) { free(p); return NULL; }
    if (usb_host_transfer_alloc(buf_len, 0, &p->xf) != ESP_OK) {
        vSemaphoreDelete(p->done_sem);
        free(p);
        return NULL;
    }
    return p;
}

// usb_task context only (drivers close pipes from stop()).
static void core_pipe_close(UsbPipe* p) {
    if (!p) return;
    p->closing = true;
    // An isochronous transfer in flight ends by itself within its packets'
    // (micro)frames, unless a transfer error has halted the endpoint's pipe:
    // the transfers queued behind it never run, and the flush hands them back
    // as canceled (on a pipe that runs, the host library refuses the flush).
    // Every other kind is forced to complete.
    if (p->in_flight && p->iso_packets) {
        UsbDev* ud = dev_by_handle(p->dev);
        if (ud && (ud->iso_halted & iso_ep_bit(p->ep))) {
            usb_host_endpoint_flush(p->dev, p->ep);
            ud->iso_halted &= ~iso_ep_bit(p->ep);
        }
    } else if (p->in_flight) {
        usb_host_endpoint_halt(p->dev, p->ep);
        usb_host_endpoint_flush(p->dev, p->ep);
    }
    // Drain the completion so the transfer object is idle before free.
    for (int i = 0; i < 100 && p->in_flight; i++) {
        uint32_t f = 0;
        usb_host_lib_handle_events(0, &f);
        usb_host_client_handle_events(s_client, pdMS_TO_TICKS(10));
    }
    if (p->in_flight) {
        // No completion in 1 s. The host library still holds the transfer:
        // pipe_cb / pipe_iso_cb free the pipe when it completes.
        p->given_up = true;
        ulog("pipe %02X: no completion in 1 s at close; freed when it comes", p->ep);
        return;
    }
    pipe_free(p);
}

static uint8_t* core_pipe_buf(UsbPipe* p)      { return p ? p->xf->data_buffer : NULL; }
static int      core_pipe_in_flight(UsbPipe* p){ return p ? p->in_flight : 0; }
static uint32_t core_pipe_actual(UsbPipe* p)   { return p ? p->xf->actual_num_bytes : 0; }
static void     core_pipe_set_ep(UsbPipe* p, uint8_t ep) {
    if (p && !p->in_flight) p->ep = ep;
}

static UsbXferResult core_pipe_xfer(UsbPipe* p, uint32_t len, uint32_t timeout_ms) {
    if (!p || !p->dev) return USB_XFER_NO_DEVICE;
    if (p->iso_packets || p->closing) return USB_XFER_ERROR;
    if (timeout_ms < PIPE_IO_TIMEOUT_FLOOR) timeout_ms = PIPE_IO_TIMEOUT_FLOOR;
    p->async_mode       = false;
    p->xf->device_handle    = p->dev;
    p->xf->bEndpointAddress = p->ep;
    p->xf->num_bytes        = (int)len;
    p->xf->callback         = pipe_cb;
    p->xf->context          = p;
    p->done_flag = false;
    xSemaphoreTake(p->done_sem, 0);   // drain a stale give
    p->in_flight = 1;
    if (usb_host_transfer_submit(p->xf) != ESP_OK) {
        p->in_flight = 0;
        return USB_XFER_ERROR;
    }
    if (!core_wait(&p->done_flag, p->done_sem, timeout_ms)) {
        // Still in flight past the timeout — force completion so the pipe is
        // reusable before we return (host side only; wire recovery is the
        // caller's call via pipe_reset).
        usb_host_endpoint_halt(p->dev, p->ep);
        usb_host_endpoint_flush(p->dev, p->ep);
        core_wait(&p->done_flag, p->done_sem, 1000);
        usb_host_endpoint_clear(p->dev, p->ep);
        return USB_XFER_TIMEOUT;
    }
    return map_status(p->xf->status);
}

static bool core_pipe_submit(UsbPipe* p, uint32_t len,
                             void (*cb)(UsbPipe*, UsbXferResult, uint32_t, void*),
                             void* ctx) {
    if (!p || !p->dev || p->in_flight || p->closing || p->iso_packets) return false;
    p->async_mode       = true;
    p->acb              = cb;
    p->actx             = ctx;
    p->xf->device_handle    = p->dev;
    p->xf->bEndpointAddress = p->ep;
    p->xf->num_bytes        = (int)len;
    p->xf->callback         = pipe_cb;
    p->xf->context          = p;
    p->in_flight = 1;
    if (usb_host_transfer_submit(p->xf) != ESP_OK) {
        p->in_flight = 0;
        return false;
    }
    return true;
}

static void core_pipe_cancel(UsbPipe* p) {
    if (!p || !p->dev || p->iso_packets) return;
    usb_host_endpoint_halt(p->dev, p->ep);
    usb_host_endpoint_flush(p->dev, p->ep);
}

// ── Isochronous IN pipes (api->iso_*) ────────────────────────────────────────
// One transfer object a pipe, as above, divided into equal packets (UsbPipe:
// mps = the bytes of one packet). A transfer in flight ends by itself once
// its last packet's (micro)frame has passed; nothing here halts or flushes
// the endpoint.

static uint32_t core_in_packet_max(void) {
#if CONFIG_IDF_TARGET_ESP32S3
    return fifo_in_limit(s_split);
#else
    return 3072;    // high speed: three transactions of 1,024 bytes a microframe
#endif
}

static void pipe_iso_cb(usb_transfer_t* t) {
    UsbPipe* p = (UsbPipe*)t->context;
    p->in_flight = 0;                 // before the callback so it can resubmit
    if (p->given_up) {                // as pipe_cb
        pipe_free(p);
        return;
    }
    // A transfer that ended in a channel error has halted the endpoint's
    // pipe in the host library: a resubmit is refused from here on, and the
    // transfers queued behind it wait until core_pipe_close flushes them.
    if (t->status != USB_TRANSFER_STATUS_COMPLETED && t->status != USB_TRANSFER_STATUS_NO_DEVICE &&
        t->status != USB_TRANSFER_STATUS_CANCELED) {
        UsbDev* ud = dev_by_handle(p->dev);
        if (ud) ud->iso_halted |= iso_ep_bit(p->ep);
        if (!p->iso_err_said) {
            p->iso_err_said = true;
            ulog("iso ep %02X: a transfer ended: %s", p->ep, xfer_status_name(t->status));
        }
    }
    if (!p->icb) return;
    CallCtx c(slot_index_by_desc(p->owner), dev_by_handle(p->dev));
    p->icb(p, map_status(t->status), p->actx);
}

// For the calling driver's device (usb_task: drivers open pipes in start()
// or in a socket operation the core calls there).
static UsbPipe* core_iso_open(uint8_t ep_addr, uint16_t packet_bytes, uint8_t packets) {
    if (!s_cur || !s_cur->dev || !packet_bytes || !packets) return NULL;
    UsbPipe* p = (UsbPipe*)calloc(1, sizeof(UsbPipe));
    if (!p) return NULL;
    p->dev   = s_cur->dev;
    p->owner = s_cur_slot >= 0 ? s_drv[s_cur_slot].d : NULL;
    p->ep    = ep_addr;
    p->mps   = packet_bytes;
    p->iso_packets = packets;
    p->done_sem = xSemaphoreCreateBinary();
    if (!p->done_sem) { free(p); return NULL; }
    if (usb_host_transfer_alloc((size_t)packet_bytes * packets, packets, &p->xf) != ESP_OK) {
        vSemaphoreDelete(p->done_sem);
        free(p);
        return NULL;
    }
    return p;
}

static bool core_iso_submit(UsbPipe* p, void (*cb)(UsbPipe*, UsbXferResult, void*), void* ctx) {
    if (!p || !p->dev || !p->iso_packets || p->in_flight || p->closing) return false;
    p->icb  = cb;
    p->actx = ctx;
    p->xf->device_handle    = p->dev;
    p->xf->bEndpointAddress = p->ep;
    p->xf->num_bytes        = (int)p->mps * p->iso_packets;
    for (int i = 0; i < p->iso_packets; i++) p->xf->isoc_packet_desc[i].num_bytes = p->mps;
    p->xf->callback         = pipe_iso_cb;
    p->xf->context          = p;
    p->in_flight = 1;
    const esp_err_t err = usb_host_transfer_submit(p->xf);
    if (err != ESP_OK) {
        p->in_flight = 0;
        if (!p->iso_sub_said) {
            p->iso_sub_said = true;
            ulog("iso ep %02X: submit refused: %s", p->ep, esp_err_to_name(err));
        }
        return false;
    }
    return true;
}

static uint32_t core_iso_packet(UsbPipe* p, uint8_t i, UsbXferResult* res) {
    if (!p || i >= p->iso_packets) {
        if (res) *res = USB_XFER_ERROR;
        return 0;
    }
    const usb_isoc_packet_desc_t* d = &p->xf->isoc_packet_desc[i];
    if (res) {
        switch (d->status) {
            case USB_TRANSFER_STATUS_COMPLETED: *res = USB_XFER_OK;        break;
            case USB_TRANSFER_STATUS_TIMED_OUT:
            case USB_TRANSFER_STATUS_SKIPPED:   *res = USB_XFER_TIMEOUT;   break;
            case USB_TRANSFER_STATUS_NO_DEVICE: *res = USB_XFER_NO_DEVICE; break;
            case USB_TRANSFER_STATUS_CANCELED:  *res = USB_XFER_CANCELED;  break;
            default:                            *res = USB_XFER_ERROR;     break;
        }
    }
    return (uint32_t)d->actual_num_bytes;
}

// ── Dual-context control transfer (api->control) ────────────────────────────
// Serialized by a mutex (control transactions are short); its own waiter so a
// foreign task's control can't tangle with a pipe wait.

static SemaphoreHandle_t s_ctrlx_mutex = nullptr;
static SemaphoreHandle_t s_ctrlx_sem   = nullptr;
static volatile bool     s_ctrlx_flag  = false;
// The waiter's give-up and the completion (usb_task) decide under this lock
// which of them frees the transfer.
static portMUX_TYPE      s_ctrlx_lock  = portMUX_INITIALIZER_UNLOCKED;

// usb_task. A transfer core_control_dev gave up on carries itself as its
// context and is freed here (see ctrl_cb).
static void ctrlx_cb(usb_transfer_t* t) {
    portENTER_CRITICAL(&s_ctrlx_lock);
    const bool given_up = t->context != NULL;
    if (!given_up) s_ctrlx_flag = true;
    portEXIT_CRITICAL(&s_ctrlx_lock);
    if (given_up) {
        usb_host_transfer_free(t);
        ctrl_orphans_add(-1);
        return;
    }
    xSemaphoreGive(s_ctrlx_sem);
}

static bool core_control_dev(usb_device_handle_t dev, uint8_t bmReqType, uint8_t bReq, uint16_t wValue,
                             uint16_t wIndex, uint8_t* data, uint16_t wLength) {
    if (!dev || !s_ctrlx_mutex) return false;
    if (xSemaphoreTake(s_ctrlx_mutex, pdMS_TO_TICKS(10000)) != pdTRUE) return false;
    usb_transfer_t* t = NULL;
    bool ok = false;
    if (usb_host_transfer_alloc(8 + wLength, 0, &t) == ESP_OK) {
        uint8_t* b = t->data_buffer;
        b[0] = bmReqType; b[1] = bReq;
        b[2] = wValue & 0xFF;  b[3] = wValue >> 8;
        b[4] = wIndex & 0xFF;  b[5] = wIndex >> 8;
        b[6] = wLength & 0xFF; b[7] = wLength >> 8;
        if (data && wLength && !(bmReqType & 0x80)) memcpy(b + 8, data, wLength);
        t->num_bytes        = 8 + wLength;
        t->device_handle    = dev;
        t->bEndpointAddress = 0;
        t->callback         = ctrlx_cb;
        t->context          = NULL;
        s_ctrlx_flag = false;
        xSemaphoreTake(s_ctrlx_sem, 0);
        const esp_err_t serr = usb_host_transfer_submit_control(s_client, t);
        if (serr == ESP_OK) {
            bool done = core_wait(&s_ctrlx_flag, s_ctrlx_sem, 5000);
            if (!done) {
                portENTER_CRITICAL(&s_ctrlx_lock);
                done = s_ctrlx_flag;            // it completed after the wait ended
                if (!done) t->context = t;      // given up: ctrlx_cb frees it
                portEXIT_CRITICAL(&s_ctrlx_lock);
            }
            if (done) {
                ok = t->status == USB_TRANSFER_STATUS_COMPLETED;
                if (ok && data && wLength && (bmReqType & 0x80)) memcpy(data, b + 8, wLength);
                if (!ok)
                    ulog("ctrl %02X/%u value %04X index %04X: %s", bmReqType, bReq, wValue, wIndex,
                         xfer_status_name(t->status));
                usb_host_transfer_free(t);
            } else {
                ctrl_given_up(dev);
                ulog("ctrl %02X/%u: no answer in 5 s, given up", bmReqType, bReq);
            }
        } else {
            ulog("ctrl %02X/%u: submit refused: %s", bmReqType, bReq, esp_err_to_name(serr));
            usb_host_transfer_free(t);
        }
    } else {
        ulog("ctrl %02X/%u: no transfer of %u B", bmReqType, bReq, (unsigned)(8 + wLength));
    }
    xSemaphoreGive(s_ctrlx_mutex);
    return ok;
}

// api->control: in usb_task, the calling driver's device; from another task,
// the one device attached. With several attached the device is not known
// there (pipe_control names it): refused.
static bool core_control(uint8_t bmReqType, uint8_t bReq, uint16_t wValue,
                         uint16_t wIndex, uint8_t* data, uint16_t wLength) {
    usb_device_handle_t dev = NULL;
    if (xTaskGetCurrentTaskHandle() == s_usb_task_handle) {
        dev = s_cur ? s_cur->dev : NULL;
    } else {
        int n = 0;
        for (int i = 0; i < USB_MAX_DEVICES; i++)
            if (s_devs[i].dev) { dev = s_devs[i].dev; n++; }
        if (n > 1) {
            ulog("ctrl %02X/%u from another task, %d devices: refused", bmReqType, bReq, n);
            return false;
        }
    }
    return core_control_dev(dev, bmReqType, bReq, wValue, wIndex, data, wLength);
}

static bool core_pipe_control(UsbPipe* p, uint8_t bmReqType, uint8_t bReq, uint16_t wValue,
                              uint16_t wIndex, uint8_t* data, uint16_t wLength) {
    return p && core_control_dev(p->dev, bmReqType, bReq, wValue, wIndex, data, wLength);
}

static void core_pipe_reset(UsbPipe* p) {
    if (!p || !p->dev) return;
    core_control_dev(p->dev, 0x02, 0x01 /*CLEAR_FEATURE(ENDPOINT_HALT)*/, 0, p->ep, NULL, 0);
    usb_host_endpoint_clear(p->dev, p->ep);
}

// ── Input sockets ────────────────────────────────────────────────────────────
// input_ext.h: each driver feeds its own source (DrvSlot.src), so a keyboard
// and a gamepad behind a hub do not clear each other's keys; the UI merges
// every source's (input_ext_snapshot). The stateless sockets (key edges,
// steps, module_active) are input_ext's functions themselves (s_api).

// usb_task: the calling driver's held image.
static void sock_input_set_held(const bool held[128], int n) {
    if (s_cur_slot < 0) return;
    input_ext_set_held(s_drv[s_cur_slot].src, held, n);
}

// usb_task: the calling driver's pointer (a source becomes a mouse at its
// first report with motion or a button).
static void sock_input_pointer(int dx, int dy, int wheel, uint32_t buttons) {
    if (s_cur_slot < 0) return;
    input_ext_pointer(s_drv[s_cur_slot].src, dx, dy, wheel, buttons);
}

// usb_task: the calling driver's modifier levels.
static void sock_input_mods(uint32_t levels) {
    if (s_cur_slot < 0) return;
    input_ext_mods(s_drv[s_cur_slot].src, levels);
}

// ── Screen socket ────────────────────────────────────────────────────────────
// One display driver at a time reads the screen copy (display/screen_out.h)
// through one reader of it. A change to the copy wakes usb_task
// (usb_host_client_unblock), so the driver's tick()
// runs at once. The reader is closed when its driver stops, its device goes
// or its module unloads, before the host client is deregistered: the copy's
// close waits for feeders still calling the wake-up.

static const UsbDriverDesc* s_screen_owner  = NULL;
static int                  s_screen_reader = -1;

// The feeding task (LVGL's, a game's blit task).
static void screen_wake(void*) {
    if (s_client) usb_host_client_unblock(s_client);
}

static bool screen_caller_is_owner(void) {
    return s_cur_slot >= 0 && s_screen_owner && s_drv[s_cur_slot].d == s_screen_owner;
}

static void screen_release(void) {
    if (s_screen_reader >= 0) screen_out_close(s_screen_reader);
    s_screen_reader = -1;
    s_screen_owner  = NULL;
}

// usb_task: wherever a driver stops or its slot goes.
static void slot_screen_release(const DrvSlot* s) {
    if (s_screen_owner && s->d == s_screen_owner) screen_release();
}

// usb_task (a driver's start() or later).
static bool sock_screen_open(void) {
    if (s_cur_slot < 0 || s_screen_owner) return false;
    const int id = screen_out_open(&screen_wake, NULL);
    if (id < 0) {
        ulog("screen: no reader of the screen copy (both in use, or no PSRAM for the copy)");
        return false;
    }
    s_screen_reader = id;
    s_screen_owner  = s_drv[s_cur_slot].d;
    return true;
}

static void sock_screen_close(void) {
    if (screen_caller_is_owner()) screen_release();
}

static bool sock_screen_info(uint16_t* w, uint16_t* h, uint32_t* gen) {
    if (!screen_caller_is_owner()) return false;
    ScreenOutInfo in;
    if (!screen_out_info(s_screen_reader, &in)) return false;
    if (w)   *w   = in.w;
    if (h)   *h   = in.h;
    if (gen) *gen = in.gen;
    return true;
}

static bool sock_screen_take(uint16_t* y, uint16_t* x0, uint16_t* x1, uint32_t* gen) {
    if (!screen_caller_is_owner()) return false;
    ScreenOutSpan sp;
    if (!screen_out_take(s_screen_reader, &sp)) return false;
    if (y)   *y   = sp.y;
    if (x0)  *x0  = sp.x0;
    if (x1)  *x1  = sp.x1;
    if (gen) *gen = sp.gen;
    return true;
}

static const uint16_t* sock_screen_row(uint16_t y) {
    if (!screen_caller_is_owner()) return NULL;
    return screen_out_row(s_screen_reader, y);
}

// ── Peer-link socket ─────────────────────────────────────────────────────────
// One binding, registered by the dynamic `espserial` driver; routes straight
// into the device-to-device bridge (src/tdeck_link.cpp).

static const UsbLinkOps* s_link_ops = NULL;

static bool sock_link_register(const UsbLinkOps* ops) {
    if (!ops || !ops->send || s_link_ops) return false;
    s_link_ops = ops;
    tdeck_link_usb_register(ops->send);
    return true;
}

static void sock_link_unregister(void) {
    tdeck_link_usb_unregister();
    s_link_ops = NULL;
}

static void sock_link_rx(const uint8_t* d, uint32_t n) {
    if (s_link_ops && d && n) tdeck_link_usb_rx(d, n);
}

// ── Block-device socket ──────────────────────────────────────────────────────
// One binding. usb_fs still calls the msc sector API directly; the socket
// is registered/unregistered by the msc driver so the plumbing is
// exercised, and becomes load-bearing when storage drivers go dynamic.

static const UsbBlockOps* s_block_ops = NULL;

static bool sock_block_register(const UsbBlockOps* ops) {
    if (s_block_ops || !ops) return false;
    s_block_ops = ops;
    return true;
}
static void sock_block_unregister(void) { s_block_ops = NULL; }

// ── Camera socket ────────────────────────────────────────────────────────────
// One binding, registered by a camera driver; the consumer's side is
// ../usb_cam.h. The socket owns the open stream's three frame buffers
// (PSRAM): the driver fills one (cam_frame_begin .. cam_frame_end, usb_task),
// the newest complete frame waits in another, and the consumer copies out of
// the third (usbcam_read), so the driver never writes into a frame that is
// being read. Open and close are the consumer's requests to usb_task
// (s_cam.req), which calls the driver there; the consumer waits for the
// answer. A driver that unregisters under an open stream (its camera was
// unplugged) leaves the stream dead: reads fail, and the consumer's
// usbcam_close frees the buffers.

#define CAM_BUFS 3
enum { CAM_REQ_NONE = 0, CAM_REQ_OPEN, CAM_REQ_CLOSE };

static struct {
    const UsbCamOps*     ops;        // NULL = no camera driver registered
    const UsbDriverDesc* owner;      // the driver that registered
    UsbCamMode*          modes;      // PSRAM, USB_CAM_MODES_MAX entries, from the first register on
    int                  nmodes;
    bool                 open;       // a stream is open: the buffers are allocated
    bool                 dead;       // the open stream's camera has gone
    UsbCamMode           mode;       // the open stream's
    uint8_t*             buf[CAM_BUFS];
    size_t               cap;        // bytes of each buffer
    int8_t               fill;       // buffer indices, -1 = none: being filled,
    int8_t               ready;      //   the newest complete frame,
    int8_t               reading;    //   being copied by usbcam_read
    uint32_t             ready_len;
    uint32_t             seq;        // complete frames since the open
    uint32_t             dropped;    // lost frames since the open
    volatile int         req;        // CAM_REQ_*: the consumer's request, usb_task answers
    bool                 req_ok;
} s_cam = { NULL, NULL, NULL, 0, false, false, {}, { NULL, NULL, NULL }, 0, -1, -1, -1, 0, 0, 0, CAM_REQ_NONE, false };
static portMUX_TYPE      s_cam_lock = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t s_cam_done = nullptr;   // usb_task has answered s_cam.req
static SemaphoreHandle_t s_cam_user = nullptr;   // one consumer call at a time

// usb_task (a driver's start()).
static bool sock_cam_register(const UsbCamOps* ops, const UsbCamMode* modes, int nmodes) {
    if (!ops || !ops->open || !ops->close || !modes || nmodes <= 0 || s_cam.ops || s_cur_slot < 0) return false;
    if (nmodes > USB_CAM_MODES_MAX) nmodes = USB_CAM_MODES_MAX;
    if (!s_cam.modes) {
        s_cam.modes = (UsbCamMode*)heap_caps_malloc(USB_CAM_MODES_MAX * sizeof(UsbCamMode),
                                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_cam.modes) return false;
    }
    portENTER_CRITICAL(&s_cam_lock);
    memcpy(s_cam.modes, modes, (size_t)nmodes * sizeof(UsbCamMode));
    s_cam.nmodes = nmodes;
    s_cam.owner  = s_drv[s_cur_slot].d;
    s_cam.ops    = ops;
    portEXIT_CRITICAL(&s_cam_lock);
    return true;
}

// usb_task (the registered driver's stop()).
static void sock_cam_unregister(void) {
    if (s_cur_slot < 0 || s_cam.owner != s_drv[s_cur_slot].d) return;
    portENTER_CRITICAL(&s_cam_lock);
    s_cam.ops    = NULL;
    s_cam.owner  = NULL;
    s_cam.nmodes = 0;
    s_cam.fill   = -1;
    if (s_cam.open) s_cam.dead = true;
    portEXIT_CRITICAL(&s_cam_lock);
}

static uint8_t* sock_cam_frame_begin(uint32_t* cap) {
    uint8_t* b = NULL;
    portENTER_CRITICAL(&s_cam_lock);
    if (s_cam.ops && s_cam.open && !s_cam.dead) {
        int i = 0;
        while (i == s_cam.ready || i == s_cam.reading) i++;   // two of three at most are taken
        s_cam.fill = (int8_t)i;
        b = s_cam.buf[i];
    }
    portEXIT_CRITICAL(&s_cam_lock);
    if (cap) *cap = b ? (uint32_t)s_cam.cap : 0;
    return b;
}

static void sock_cam_frame_end(uint32_t len, bool ok) {
    portENTER_CRITICAL(&s_cam_lock);
    if (s_cam.fill >= 0) {
        if (ok && len > 0 && len <= s_cam.cap) {
            s_cam.ready     = s_cam.fill;
            s_cam.ready_len = len;
            s_cam.seq++;
        } else {
            s_cam.dropped++;
        }
        s_cam.fill = -1;
    }
    portEXIT_CRITICAL(&s_cam_lock);
}

// usb_task, every loop pass and once after the host library is released:
// the consumer's pending open or close.
static void cam_service(void) {
    const int req = s_cam.req;
    if (req == CAM_REQ_NONE) return;
    bool ok = false;
    const UsbCamOps* ops = s_cam.ops;
    const int slot = ops ? slot_index_by_desc(s_cam.owner) : -1;
    if (req == CAM_REQ_OPEN) {
        if (ops && slot >= 0 && s_drv[slot].running) {
            portENTER_CRITICAL(&s_cam_lock);
            s_cam.fill = s_cam.ready = s_cam.reading = -1;
            s_cam.seq     = 0;
            s_cam.dropped = 0;
            s_cam.dead    = false;
            s_cam.open    = true;       // cam_frame_begin hands out buffers from here on
            portEXIT_CRITICAL(&s_cam_lock);
            {
                CallCtx c(slot, slot_dev(slot));
                ok = ops->open(&s_cam.mode);
            }
            if (!ok) {
                portENTER_CRITICAL(&s_cam_lock);
                s_cam.open = false;
                s_cam.fill = -1;
                portEXIT_CRITICAL(&s_cam_lock);
            }
        }
    } else {
        if (ops && slot >= 0 && s_cam.open && !s_cam.dead) {
            CallCtx c(slot, slot_dev(slot));
            ops->close();
        }
        portENTER_CRITICAL(&s_cam_lock);
        s_cam.open = false;
        s_cam.dead = false;
        s_cam.fill = s_cam.ready = -1;
        portEXIT_CRITICAL(&s_cam_lock);
        ok = true;
    }
    s_cam.req_ok = ok;
    s_cam.req    = CAM_REQ_NONE;
    xSemaphoreGive(s_cam_done);
}

// The consumer's task: hands `req` to usb_task and waits for its answer
// (s_cam.req_ok). False when host mode is not running: no usb_task answers,
// and the request is taken back.
static bool cam_request(int req) {
    xSemaphoreTake(s_cam_done, 0);              // an answer nobody waited for
    s_cam.req_ok = false;
    s_cam.req    = req;
    for (;;) {
        if (xSemaphoreTake(s_cam_done, pdMS_TO_TICKS(50)) == pdTRUE) return true;
        if (!s_running) {
            s_cam.req = CAM_REQ_NONE;
            return false;
        }
    }
}

// The consumer's task, no stream open (usb_task fills no buffer).
static void cam_free_bufs(void) {
    for (int i = 0; i < CAM_BUFS; i++) {
        if (s_cam.buf[i]) heap_caps_free(s_cam.buf[i]);
        s_cam.buf[i] = NULL;
    }
    s_cam.cap = 0;
}

bool usbcam_present(void) { return s_cam.ops != NULL; }

bool usbcam_driver_dir(char* out, size_t n) {
    const char* base = NULL;
    char dir[sizeof(s_drv[0].dir)];
    portENTER_CRITICAL(&s_reg_mux);
    for (int i = 0; i < s_ndrv && !base; i++) {
        if (s_drv[i].d != s_cam.owner || !s_drv[i].base) continue;
        base = s_drv[i].base;
        memcpy(dir, s_drv[i].dir, sizeof(dir));
    }
    portEXIT_CRITICAL(&s_reg_mux);
    return base && snprintf(out, n, "%s/%s", base, dir) < (int)n;
}

int usbcam_modes(UsbCamMode* out, int max) {
    if (!out || max <= 0) return 0;
    int n = 0;
    portENTER_CRITICAL(&s_cam_lock);
    if (s_cam.ops) {
        n = s_cam.nmodes < max ? s_cam.nmodes : max;
        memcpy(out, s_cam.modes, (size_t)n * sizeof(UsbCamMode));
    }
    portEXIT_CRITICAL(&s_cam_lock);
    return n;
}

bool usbcam_open(const UsbCamMode* mode) {
    if (!mode || !s_cam_user) return false;
    bool ok = false;
    xSemaphoreTake(s_cam_user, portMAX_DELAY);
    if (!s_cam.ops) {
        ulog("camera: open refused: no camera");
    } else if (s_cam.open) {
        ulog("camera: open refused: a stream is open");
    } else if (mode->format != USB_CAM_FMT_MJPEG) {
        ulog("camera: open refused: format %u is not MJPEG", mode->format);
    } else {
        const size_t cap = (size_t)mode->w * mode->h / 2;
        bool mem = cap > 0;
        for (int i = 0; i < CAM_BUFS && mem; i++) {
            s_cam.buf[i] = (uint8_t*)heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            mem = s_cam.buf[i] != NULL;
        }
        if (!mem) {
            ulog("camera: FAIL: no memory for %d frame buffers of %u bytes", CAM_BUFS, (unsigned)cap);
        } else {
            s_cam.cap  = cap;
            s_cam.mode = *mode;
            ok = cam_request(CAM_REQ_OPEN) && s_cam.req_ok;
        }
        if (!ok) cam_free_bufs();
    }
    xSemaphoreGive(s_cam_user);
    return ok;
}

size_t usbcam_frame_max(void) { return s_cam.open ? s_cam.cap : 0; }

uint32_t usbcam_dropped(void) { return s_cam.dropped; }

bool usbcam_read(uint32_t timeout_ms, uint8_t* buf, size_t cap, UsbCamFrame* out) {
    if (!buf || !out) return false;
    const uint32_t t0 = millis();
    for (;;) {
        int      idx = -1;
        uint32_t len = 0, seq = 0;
        bool     dead;
        portENTER_CRITICAL(&s_cam_lock);
        dead = !s_cam.open || s_cam.dead;
        if (!dead && s_cam.ready >= 0) {
            idx           = s_cam.ready;
            s_cam.reading = (int8_t)idx;
            s_cam.ready   = -1;
            len           = s_cam.ready_len;
            seq           = s_cam.seq;
        }
        portEXIT_CRITICAL(&s_cam_lock);
        if (idx >= 0) {
            const bool fits = len <= cap;
            if (fits) {
                memcpy(buf, s_cam.buf[idx], len);
                out->data   = buf;
                out->len    = len;
                out->format = s_cam.mode.format;
                out->w      = s_cam.mode.w;
                out->h      = s_cam.mode.h;
                out->seq    = seq;
            }
            portENTER_CRITICAL(&s_cam_lock);
            s_cam.reading = -1;
            portEXIT_CRITICAL(&s_cam_lock);
            if (!fits) ulog("camera: FAIL: a frame of %u bytes for a %u-byte buffer", (unsigned)len, (unsigned)cap);
            return fits;
        }
        if (dead) return false;
        if (millis() - t0 >= timeout_ms) return false;
        vTaskDelay(pdMS_TO_TICKS(5));
    }
}

void usbcam_close(void) {
    if (!s_cam_user) return;
    xSemaphoreTake(s_cam_user, portMAX_DELAY);
    if (s_cam.open) {
        if (!cam_request(CAM_REQ_CLOSE)) {
            // Host mode has stopped: its teardown stopped the driver, and no
            // usb_task fills a buffer any more.
            portENTER_CRITICAL(&s_cam_lock);
            s_cam.open = false;
            s_cam.dead = false;
            s_cam.fill = s_cam.ready = -1;
            portEXIT_CRITICAL(&s_cam_lock);
        }
        ulog("camera: stream closed: %lu frames, %lu lost", (unsigned long)s_cam.seq, (unsigned long)s_cam.dropped);
        cam_free_bufs();
    }
    xSemaphoreGive(s_cam_user);
}

// ── Microphone socket ────────────────────────────────────────────────────────
// One binding, registered by a microphone driver; the consumer's side is
// ../usb_mic.h (the capture engine). Open, close and a gain change are the
// consumer's requests to usb_task (s_mic.req), which calls the driver there
// and answers; the consumer waits for the answer, as the camera socket's
// does. While a stream is open the driver's mic_push and mic_gap go to the
// sink and gap callbacks the consumer gave at the open, in usb_task. A
// driver that unregisters under an open stream (its microphone was
// unplugged, or host mode stopped), or reports it lost (mic_lost: a
// transfer error), leaves it dead: usbmic_lost() says why, and the
// consumer's usbmic_close ends it.
//
// While a microphone's stream is open, the built-in audio driver's playback
// transfers pause (s_mic_holds_audio; a capture session mutes playback
// anyway) and go out again when the stream closes. With both streams on the
// SF-900 (C-Media 0D8C:016C, on the T-Display P4) the capture's transfers
// ended in an overflow within 100 ms, with the playback at 44.1 and at
// 48 kHz; with the playback paused the capture runs clean. The pause sends
// the device nothing: its playback interface keeps its alternate setting.
static bool s_mic_holds_audio = false;

bool usbcore_audio_held(void) { return s_mic_holds_audio; }

enum { MIC_REQ_NONE = 0, MIC_REQ_OPEN, MIC_REQ_CLOSE, MIC_REQ_GAIN };

static struct {
    const UsbMicOps*     ops;        // NULL = no microphone driver registered
    const UsbDriverDesc* owner;      // the driver that registered
    volatile bool        open;       // a stream is open: mic_push / mic_gap reach the consumer
    volatile bool        dead;       // the open stream gives no more audio,
    const char* volatile why;        //   for this reason (usbmic_lost)
    UsbMicSink           sink;       // the open stream's consumer callbacks
    UsbMicGap            gap;
    uint8_t              gain_step;  // MIC_REQ_GAIN: the step asked for,
    int                  gain_res;   //   and the step the driver applied (-1: none)
    volatile uint32_t    seq;        // registrations so far (usbmic_seq)
    volatile int         req;        // MIC_REQ_*: the consumer's request, usb_task answers
    bool                 req_ok;
} s_mic = { NULL, NULL, false, false, NULL, NULL, NULL, 0, -1, 0, MIC_REQ_NONE, false };
static portMUX_TYPE      s_mic_lock = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t s_mic_done = nullptr;   // usb_task has answered s_mic.req
static SemaphoreHandle_t s_mic_user = nullptr;   // one consumer call at a time

// The driver call in progress is the registered microphone driver's.
static bool mic_caller_is_owner(void) {
    return s_cur_slot >= 0 && s_mic.owner && s_drv[s_cur_slot].d == s_mic.owner;
}

// usb_task (a driver's start()).
static bool sock_mic_register(const UsbMicOps* ops) {
    if (!ops || !ops->open || !ops->close || s_mic.ops || s_cur_slot < 0) return false;
    portENTER_CRITICAL(&s_mic_lock);
    s_mic.owner = s_drv[s_cur_slot].d;
    s_mic.ops   = ops;
    s_mic.seq   = s_mic.seq + 1;
    portEXIT_CRITICAL(&s_mic_lock);
    return true;
}

// usb_task (the registered driver's stop()).
static void sock_mic_unregister(void) {
    if (!mic_caller_is_owner()) return;
    portENTER_CRITICAL(&s_mic_lock);
    s_mic.ops   = NULL;
    s_mic.owner = NULL;
    if (s_mic.open && !s_mic.dead) {
        s_mic.why  = "the USB microphone is gone";
        s_mic.dead = true;
    }
    portEXIT_CRITICAL(&s_mic_lock);
}

// usb_task (the registered driver: its open stream stopped for good).
static void sock_mic_lost(void) {
    if (!mic_caller_is_owner() || !s_mic.open || s_mic.dead) return;
    portENTER_CRITICAL(&s_mic_lock);
    s_mic.why  = "the USB microphone's stream failed (the USB log says why)";
    s_mic.dead = true;
    portEXIT_CRITICAL(&s_mic_lock);
}

// The built-in audio driver's playback paused (on: its transfers are not
// resubmitted and have ended when this returns, then 50 ms pass) or resumed
// (off: its resume hook sends them out again). usb_task.
static void audio_hold(bool on) {
    s_mic_holds_audio = on;
    for (int i = 0; i < s_ndrv; i++) {
        if (s_drv[i].d != usbaud_desc() || !s_drv[i].running) continue;
        if (!on) {
            CallCtx c(i, slot_dev(i));
            if (s_drv[i].d->resume) s_drv[i].d->resume();
            continue;
        }
        for (int k = 0; k < 100 && usbaud_iso_busy() > 0; k++) {
            uint32_t f = 0;
            usb_host_lib_handle_events(0, &f);
            usb_host_client_handle_events(s_client, pdMS_TO_TICKS(2));
        }
        if (usbaud_iso_busy() > 0) ulog("audio: playback transfers still out after 200 ms");
        // Then 50 ms pass before the microphone's first request (with them,
        // the SF-900's microphone opened 40 times in 40 on the T-Deck).
        for (uint32_t t0 = millis(); millis() - t0 < 50; ) {
            uint32_t f = 0;
            usb_host_lib_handle_events(0, &f);
            usb_host_client_handle_events(s_client, pdMS_TO_TICKS(2));
        }
    }
}

// usb_task (the registered driver's transfer callbacks).
static void sock_mic_push(const int16_t* samples, uint32_t n) {
    if (!samples || n == 0 || !s_mic.open || s_mic.dead || !mic_caller_is_owner()) return;
    s_mic.sink(samples, n);
}

static void sock_mic_gap(uint32_t n) {
    if (n == 0 || !s_mic.open || s_mic.dead || !mic_caller_is_owner()) return;
    s_mic.gap(n);
}

// usb_task, every loop pass and once after the host library is released:
// the consumer's pending request.
static void mic_service(void) {
    const int req = s_mic.req;
    if (req == MIC_REQ_NONE) return;
    bool ok = false;
    const UsbMicOps* ops = s_mic.ops;
    const int slot = ops ? slot_index_by_desc(s_mic.owner) : -1;
    if (req == MIC_REQ_OPEN) {
        if (ops && slot >= 0 && s_drv[slot].running) {
            audio_hold(true);           // the playback transfers pause first
            s_mic.why  = NULL;
            s_mic.dead = false;
            s_mic.open = true;          // the driver's pushes reach the sink from here on
            {
                CallCtx c(slot, slot_dev(slot));
                ok = ops->open();
            }
            if (!ok) {
                s_mic.open = false;
                audio_hold(false);
            }
        }
    } else if (req == MIC_REQ_CLOSE) {
        // A stream that failed (mic_lost) is closed too: the driver tears
        // its transfers and its interface down. One whose microphone has
        // gone has been torn down by the driver's stop().
        if (ops && slot >= 0 && s_mic.open) {
            CallCtx c(slot, slot_dev(slot));
            ops->close();
        }
        s_mic.open = false;
        s_mic.dead = false;
        s_mic.why  = NULL;
        audio_hold(false);              // the playback transfers go out again
        ok = true;
    } else {
        s_mic.gain_res = -1;
        if (ops && slot >= 0 && s_drv[slot].running && ops->set_gain) {
            CallCtx c(slot, slot_dev(slot));
            s_mic.gain_res = ops->set_gain(s_mic.gain_step);
        }
        ok = true;
    }
    s_mic.req_ok = ok;
    s_mic.req    = MIC_REQ_NONE;
    xSemaphoreGive(s_mic_done);
}

// The consumer's task: hands `req` to usb_task, wakes it, and waits for its
// answer (s_mic.req_ok). False when host mode is not running: no usb_task
// answers, and the request is taken back.
static bool mic_request(int req) {
    xSemaphoreTake(s_mic_done, 0);              // an answer nobody waited for
    s_mic.req_ok = false;
    s_mic.req    = req;
    if (s_client) usb_host_client_unblock(s_client);
    for (;;) {
        if (xSemaphoreTake(s_mic_done, pdMS_TO_TICKS(50)) == pdTRUE) return true;
        if (!s_running) {
            s_mic.req = MIC_REQ_NONE;
            return false;
        }
    }
}

bool usbmic_supported(void) { return true; }

bool usbmic_present(void) { return s_mic.ops != NULL; }

uint32_t usbmic_seq(void) { return s_mic.seq; }

bool usbmic_open(UsbMicSink sink, UsbMicGap gap) {
    if (!sink || !gap || !s_mic_user) return false;
    bool ok = false;
    xSemaphoreTake(s_mic_user, portMAX_DELAY);
    if (!s_mic.ops) {
        ulog("microphone: open refused: no USB microphone");
    } else if (s_mic.open) {
        ulog("microphone: open refused: a stream is open");
    } else {
        s_mic.sink = sink;
        s_mic.gap  = gap;
        ok = mic_request(MIC_REQ_OPEN) && s_mic.req_ok;
        if (!ok) ulog("microphone: the stream did not start");
    }
    xSemaphoreGive(s_mic_user);
    return ok;
}

const char* usbmic_lost(void) { return (s_mic.open && s_mic.dead) ? s_mic.why : NULL; }

void usbmic_close(void) {
    if (!s_mic_user) return;
    xSemaphoreTake(s_mic_user, portMAX_DELAY);
    if (s_mic.open && !mic_request(MIC_REQ_CLOSE)) {
        // Host mode has stopped: its teardown stopped the driver, and no
        // usb_task pushes any more.
        s_mic.open = false;
        s_mic.dead = false;
    }
    xSemaphoreGive(s_mic_user);
}

int usbmic_set_gain(uint8_t step) {
    if (!s_mic_user) return -1;
    int r = -1;
    xSemaphoreTake(s_mic_user, portMAX_DELAY);
    if (s_mic.ops) {
        s_mic.gain_step = step;
        if (mic_request(MIC_REQ_GAIN)) r = s_mic.gain_res;
    }
    xSemaphoreGive(s_mic_user);
    return r;
}

// ── Misc api glue ────────────────────────────────────────────────────────────

// The calling driver's device (usb_task).
static const void* api_device_desc(void) { return s_cur ? s_cur->dd : NULL; }
static const void* api_config_desc(void) { return s_cur ? s_cur->cfg : NULL; }

// A claim for the calling driver's device (usb_task): every endpoint of the
// alternate setting (eps NULL), or the n listed ones
// (usb_host_interface_claim_endpoints: the others take no host channel).
// The host library refuses a pipe that finds no free channel with
// ESP_ERR_NOT_SUPPORTED, the code an unsupported pipe gets too: a claim
// refused with it while fewer channels were free than it has endpoints
// failed for want of a channel. The driver's slot is then marked
// (chan_short) and the count kept (s_chan_wait_mark), so the usb_task loop
// has the driver wait for a channel in place of its give-up. *no_channel,
// when given, says which it was.
static esp_err_t core_claim(uint8_t ifnum, uint8_t alt, const uint8_t* eps, uint8_t n, bool* no_channel) {
    if (no_channel) *no_channel = false;
    if (!s_cur || !s_cur->dev) return ESP_ERR_INVALID_STATE;
    int total = 0, in_use = 0;
    usb_host_lib_channels(&total, &in_use);
    const esp_err_t err = eps ? usb_host_interface_claim_endpoints(s_client, s_cur->dev, ifnum, alt, eps, n)
                              : usb_host_interface_claim(s_client, s_cur->dev, ifnum, alt);
    if (err == ESP_OK) return ESP_OK;
    int need = n;
    if (!eps) {
        int off = 0;
        const usb_intf_desc_t* id = s_cur->cfg ? usb_parse_interface_descriptor(s_cur->cfg, ifnum, alt, &off) : NULL;
        need = id ? id->bNumEndpoints : 0;
    }
    if (err == ESP_ERR_NOT_SUPPORTED && total > 0 && total - in_use < need) {
        if (s_cur_slot >= 0) s_drv[s_cur_slot].chan_short = true;
        s_chan_wait_mark = in_use;
        if (no_channel) *no_channel = true;
        ulog("No free USB channel for %s: %d of %d in use, it needs %d",
             s_cur_slot >= 0 ? s_drv[s_cur_slot].d->name : "the driver", in_use, total, need);
    } else {
        ulog("claim IF%u alt%u failed: %s", ifnum, alt, esp_err_to_name(err));
    }
    return err;
}

static bool api_claim_interface(uint8_t ifnum, uint8_t alt) {
    return core_claim(ifnum, alt, NULL, 0, NULL) == ESP_OK;
}

static bool api_claim_endpoints(uint8_t ifnum, uint8_t alt, const uint8_t* eps, uint8_t n) {
    if (!eps || n == 0) return false;
    return core_claim(ifnum, alt, eps, n, NULL) == ESP_OK;
}

esp_err_t usbcore_claim(uint8_t ifnum, uint8_t alt, bool* no_channel) {
    return core_claim(ifnum, alt, NULL, 0, no_channel);
}

static void api_release_interface(uint8_t ifnum) {
    if (s_cur && s_cur->dev) usb_host_interface_release(s_client, s_cur->dev, ifnum);
}

static uint32_t api_ticks_ms(void) { return millis(); }
static void     api_delay_ms(uint32_t ms) { vTaskDelay(pdMS_TO_TICKS(ms)); }
// No internal-flash write pauses USB; the UsbHostApi entry stays for the
// drivers built to check it.
static bool     api_guard_pending(void) { return false; }

static void api_pump(uint32_t ms) {
    if (xTaskGetCurrentTaskHandle() != s_usb_task_handle) return;
    uint32_t f = 0;
    usb_host_lib_handle_events(0, &f);
    usb_host_client_handle_events(s_client, pdMS_TO_TICKS(ms));
}

static DrvSlot* slot_by_desc(const void* self) {
    for (int i = 0; i < s_ndrv; i++)
        if ((const void*)s_drv[i].d == self) return &s_drv[i];
    return NULL;
}

static const uint8_t* api_config(const void* self, uint32_t* len) {
    DrvSlot* s = slot_by_desc(self);
    if (!s || !s->conf) { if (len) *len = 0; return NULL; }
    if (len) *len = s->conf_len;
    return s->conf;
}

static void api_publish(const void* self, const void* data, uint32_t len) {
    DrvSlot* s = slot_by_desc(self);
    if (!s || !data) return;
    if (len > sizeof(s->pub)) len = sizeof(s->pub);
    portENTER_CRITICAL(&s_reg_mux);
    memcpy(s->pub, data, len);
    s->pub_len = (uint8_t)len;
    s->pub_seq++;
    portEXIT_CRITICAL(&s_reg_mux);
}

// ── App → driver command blobs ───────────────────────────────────────────────
// Latest blob per driver NAME (not per loaded slot): written from Lua with
// _usb_drv_write, read by the driver through api->command. Lives in PSRAM,
// allocated on the first write. s_cmd_counter never repeats a value, so a
// driver can tell any two writes apart.

#define DRV_CMD_MAX   256
#define DRV_CMD_NAMES 4

struct DrvCmd {
    char     name[24];
    uint8_t  blob[DRV_CMD_MAX];
    uint16_t len;
    uint32_t seq;
};
static DrvCmd*  s_cmd = NULL;
static uint32_t s_cmd_counter = 0;

static bool drv_cmd_write(const char* name, const uint8_t* blob, size_t len) {
    if (!name[0] || strlen(name) >= sizeof(s_cmd[0].name) || len > DRV_CMD_MAX) return false;
    if (!s_cmd) {
        DrvCmd* t = (DrvCmd*)heap_caps_calloc(DRV_CMD_NAMES, sizeof(DrvCmd),
                                              MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!t) return false;
        s_cmd = t;
    }
    bool ok = false;
    portENTER_CRITICAL(&s_reg_mux);
    DrvCmd* c = NULL;
    for (int i = 0; i < DRV_CMD_NAMES && !c; i++)
        if (strcmp(s_cmd[i].name, name) == 0) c = &s_cmd[i];
    for (int i = 0; i < DRV_CMD_NAMES && !c; i++)
        if (!s_cmd[i].name[0]) { c = &s_cmd[i]; strcpy(c->name, name); }
    if (c) {
        if (len) memcpy(c->blob, blob, len);
        c->len = (uint16_t)len;
        c->seq = ++s_cmd_counter;
        ok = true;
    }
    portEXIT_CRITICAL(&s_reg_mux);
    return ok;
}

static void drv_cmd_clear_all(void) {
    if (!s_cmd) return;
    portENTER_CRITICAL(&s_reg_mux);
    for (int i = 0; i < DRV_CMD_NAMES; i++) {
        s_cmd[i].len = 0;
        s_cmd[i].seq = ++s_cmd_counter;
    }
    portEXIT_CRITICAL(&s_reg_mux);
}

static uint32_t api_command(const void* self, uint8_t* buf, uint32_t cap, uint32_t* seq) {
    uint32_t n = 0, sq = 0;
    DrvSlot* s = slot_by_desc(self);
    if (s && s_cmd) {
        portENTER_CRITICAL(&s_reg_mux);
        for (int i = 0; i < DRV_CMD_NAMES; i++) {
            if (strcmp(s_cmd[i].name, s->d->name) != 0) continue;
            sq = s_cmd[i].seq;
            n  = s_cmd[i].len;
            if (n > cap) n = cap;
            if (buf && n) memcpy(buf, s_cmd[i].blob, n);
            break;
        }
        portEXIT_CRITICAL(&s_reg_mux);
    }
    if (seq) *seq = sq;
    return n;
}

// ── Driver file access (usb_task) ────────────────────────────────────────────

// A driver's file path as a VFS path in out. "S:/..." is the SD card,
// "L:/..." the internal drive (only when internal_ok); a bare file name (no
// drive, no folder) is the driver's own folder on the drive it is installed
// on: base/dir, L:/usb_drivers/<dir> or S:/meshpunk/usb_drivers/<dir> (a
// built-in driver has none). *sd: the file is on the SD card (the SPI lock).
static bool drv_file_path(const DrvSlot* s, const char* path, bool internal_ok,
                          char* out, size_t n, bool* sd) {
    if (!path || !path[0]) return false;
    int len;
    if (strncmp(path, "S:/", 3) == 0) {
        *sd = true;
        len = snprintf(out, n, "/sd/%s", path + 3);
    } else if (strncmp(path, "L:/", 3) == 0) {
        if (!internal_ok) return false;
        *sd = false;
        len = snprintf(out, n, "/littlefs/%s", path + 3);
    } else {
        if (strchr(path, ':') || strchr(path, '/') || !s->base || !s->dir[0]) return false;
        *sd = strncmp(s->base, "S:/", 3) == 0;
        len = snprintf(out, n, "%s%s/%s/%s", *sd ? "/sd/" : "/littlefs/", s->base + 3, s->dir, path);
    }
    return len > 0 && (size_t)len < n;
}

static bool api_file_open(const void* self, const char* path) {
    DrvSlot* s = slot_by_desc(self);
    if (!s) return false;
    char p[192];
    bool sd;
    if (!drv_file_path(s, path, true, p, sizeof(p), &sd)) return false;
    slot_file_close(s);
    if (sd) sd_spi_take();
    FILE* f = fopen(p, "rb");
    long size = -1;
    if (f) {
        setvbuf(f, NULL, _IOFBF, 4096);
        if (fseek(f, 0, SEEK_END) == 0) size = ftell(f);
        if (size < 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); f = NULL; }
    }
    if (sd) sd_spi_release();
    if (!f) return false;
    s->file      = f;
    s->file_sd   = sd;
    s->file_size = (uint32_t)size;
    return true;
}

static uint32_t api_file_size(const void* self) {
    DrvSlot* s = slot_by_desc(self);
    return (s && s->file) ? s->file_size : 0;
}

static bool api_file_seek(const void* self, uint32_t offset) {
    DrvSlot* s = slot_by_desc(self);
    if (!s || !s->file) return false;
    if (s->file_sd) sd_spi_take();
    bool ok = fseek(s->file, (long)offset, SEEK_SET) == 0;
    if (s->file_sd) sd_spi_release();
    return ok;
}

static int32_t api_file_read(const void* self, uint8_t* buf, uint32_t len) {
    DrvSlot* s = slot_by_desc(self);
    if (!s || !s->file || !buf) return -1;
    if (s->file_sd) sd_spi_take();
    size_t n = fread(buf, 1, len, s->file);
    bool err = n < len && ferror(s->file);
    if (s->file_sd) sd_spi_release();
    return err ? -1 : (int32_t)n;
}

static void api_file_close(const void* self) {
    DrvSlot* s = slot_by_desc(self);
    if (s) slot_file_close(s);
}

// A bare file name (the driver's own folder) or "S:/..." (a path an app
// chose): see the ABI header.
static bool api_file_create(const void* self, const char* path) {
    DrvSlot* s = slot_by_desc(self);
    if (!s) return false;
    char p[192];
    bool sd;
    if (!drv_file_path(s, path, false, p, sizeof(p), &sd)) return false;
    slot_file_close(s);
    if (sd) sd_spi_take();
    FILE* f = fopen(p, "wb");
    int err = errno;
    if (f) setvbuf(f, NULL, _IOFBF, 4096);
    if (sd) sd_spi_release();
    if (!f) {
        ulog("drv file create %s: %s", path, strerror(err));
        return false;
    }
    s->file      = f;
    s->file_sd   = sd;
    s->file_size = 0;
    return true;
}

static int32_t api_file_write(const void* self, const uint8_t* buf, uint32_t len) {
    DrvSlot* s = slot_by_desc(self);
    if (!s || !s->file || !buf) return -1;
    if (s->file_sd) sd_spi_take();
    size_t n = fwrite(buf, 1, len, s->file);
    int err = errno;
    if (s->file_sd) sd_spi_release();
    if (n != len) {
        ulog("drv file write at %u: %s", (unsigned)s->file_size, strerror(err));
        return -1;
    }
    s->file_size += (uint32_t)n;
    return (int32_t)n;
}

static const UsbHostApi s_api = {
    USB_DRIVER_ABI_MAX,
    &usbcore_log,
    &api_device_desc,
    &api_config_desc,
    &api_claim_interface,
    &api_release_interface,
    &core_control,
    &core_pipe_open,
    &core_pipe_close,
    &core_pipe_buf,
    &core_pipe_xfer,
    &core_pipe_submit,
    &core_pipe_in_flight,
    &core_pipe_cancel,
    &core_pipe_reset,
    &core_pipe_actual,
    &core_pipe_set_ep,
    &input_ext_key,
    &sock_input_set_held,
    &input_ext_nav,
    &input_ext_module_active,
    &sock_block_register,
    &sock_block_unregister,
    &api_ticks_ms,
    &api_delay_ms,
    &api_guard_pending,
    &api_pump,
    &api_config,
    &api_publish,
    &sock_link_register,
    &sock_link_unregister,
    &sock_link_rx,
    &api_command,
    &api_file_open,
    &api_file_size,
    &api_file_seek,
    &api_file_read,
    &api_file_close,
    &api_file_create,
    &api_file_write,
    &core_pipe_control,
    &core_in_packet_max,
    &core_iso_open,
    &core_iso_submit,
    &core_iso_packet,
    &sock_cam_register,
    &sock_cam_unregister,
    &sock_cam_frame_begin,
    &sock_cam_frame_end,
    &sock_mic_register,
    &sock_mic_unregister,
    &sock_mic_push,
    &sock_mic_gap,
    &sock_mic_lost,
    &sock_input_pointer,
    &input_ext_kbd_nav,
    &sock_input_mods,
    &sock_screen_open,
    &sock_screen_close,
    &sock_screen_info,
    &sock_screen_take,
    &sock_screen_row,
    &api_claim_endpoints,
};

const UsbHostApi* usbcore_api(void) { return &s_api; }

// The first usage page and usage of a HID report descriptor: the items in
// front of its first collection (HID 1.11, 6.2.2: an item is a prefix byte
// with its size in the low two bits and its tag and type above, then 0, 1,
// 2 or 4 data bytes; a usage of 4 bytes carries its page in the upper two).
static void hid_top_usage(const uint8_t* d, int n, uint16_t* page, uint16_t* usage) {
    *page  = 0;
    *usage = 0;
    int i = 0;
    while (i < n) {
        const uint8_t b = d[i];
        if (b == 0xFE) break;                           // a long item
        const int size = (b & 3) == 3 ? 4 : (b & 3);
        if (i + 1 + size > n) break;
        uint32_t v = 0;
        for (int k = 0; k < size; k++) v |= (uint32_t)d[i + 1 + k] << (8 * k);
        const uint8_t tag = b & 0xFC;
        if (tag == 0x04) {                              // Usage Page
            *page = (uint16_t)v;
        } else if (tag == 0x08) {                       // Usage
            if (size == 4) *page = (uint16_t)(v >> 16);
            *usage = (uint16_t)v;
        } else if (tag == 0xA0) {                       // Collection
            break;
        }
        i += 1 + size;
    }
}

#if CONFIG_IDF_TARGET_ESP32S3
// The FIFO split device ud needs (see s_split), `bound` = a driver serves
// it; the usb_task loop makes a change before any driver starts.
static void fifo_note(const UsbDev* ud, bool bound) {
    FifoSplit want = SPLIT_EITHER;
    if (bound && ud->video_in_max > fifo_in_limit(SPLIT_DEVICES)) want = SPLIT_CAMERA;
    else if (drv_bound("audio", ud))                              want = SPLIT_DEVICES;
    if (want == SPLIT_EITHER || want == s_split) return;
    if (s_split_changed) {
        ulog("FIFO: %s split wanted, %s kept (changed once already)", split_name(want), split_name(s_split));
    } else {
        ulog("FIFO: %s split for this device; host restarts, devices reconnect", split_name(want));
        s_split_changed = true;
        s_split_next    = want;
        s_split_change  = true;
    }
}
#endif

// ── Enumeration ──────────────────────────────────────────────────────────────
// Open the device into entry ud, log its identity + interface map, classify,
// then let every driver that serves no device yet probe it. Keeps the device
// open so DEV_GONE fires on unplug. A hub is closed again: with
// CONFIG_USB_HOST_HUBS_SUPPORTED the host library's hub driver runs it, and
// every device behind it connects as its own NEW_DEV event. A device behind
// a hub that USB_OFF_FILE lists does not come here: kept_filter refuses it
// during its enumeration.

static void off_forget(const UsbDev* ud);

static void describe_device(UsbDev* ud, uint8_t addr) {
    ulog("Device connected, addr %u — opening...", addr);

    usb_device_handle_t dev = NULL;
    esp_err_t err = usb_host_device_open(s_client, addr, &dev);
    if (err != ESP_OK) { ulog("open failed: %s", esp_err_to_name(err)); return; }

    memset(ud, 0, sizeof(*ud));
    ud->dev  = dev;
    ud->addr = addr;
    ud->info.connected = true;

#if CONFIG_IDF_TARGET_ESP32P4
    bool behind_hub = true;             // unknown counts as behind a hub: full-speed-only mode is kept
#endif
    bool full_speed = false;            // the device runs at full speed (the walk below)
    usb_device_info_t info;
    if (usb_host_device_info(dev, &info) == ESP_OK) {
        char mfg[32];
        str_desc_ascii(info.str_desc_manufacturer, mfg, sizeof(mfg));
        str_desc_ascii(info.str_desc_product, ud->info.product, sizeof(ud->info.product));
        ud->port   = info.parent.dev_hdl ? info.parent.port_num : 0;
        full_speed = info.speed == USB_SPEED_FULL;
#if CONFIG_IDF_TARGET_ESP32P4
        behind_hub = info.parent.dev_hdl != NULL;
        ulog("speed: %s", info.speed == USB_SPEED_HIGH ? "high (480M)" :
                          info.speed == USB_SPEED_FULL ? "full (12M)" : "low (1.5M)");
#else
        ulog("speed: %s", info.speed == USB_SPEED_FULL ? "full (12M)" : "low (1.5M)");
#endif
        if (mfg[0])              ulog("mfg:  %s", mfg);
        if (ud->info.product[0]) ulog("prod: %s", ud->info.product);
    }

    if (usb_host_get_device_descriptor(dev, &ud->dd) == ESP_OK && ud->dd) {
        ud->info.vid = ud->dd->idVendor;
        ud->info.pid = ud->dd->idProduct;
        ulog("VID %04X  PID %04X  dev class %02X",
             ud->dd->idVendor, ud->dd->idProduct, ud->dd->bDeviceClass);
        // Device class 0xEF (Miscellaneous: a composite device with interface
        // associations, as a webcam with a microphone is) names no kind: its
        // first interface does, below, as for class 0.
        if (ud->dd->bDeviceClass && ud->dd->bDeviceClass != USB_CLASS_PER_INTERFACE &&
            ud->dd->bDeviceClass != 0xEF)
            ud->info.kind = class_to_kind(ud->dd->bDeviceClass);
    } else {
        ud->dd = NULL;
    }

    if (ud->info.kind == UKIND_HUB) {
#if CONFIG_USB_HOST_HUBS_SUPPORTED
        ulog(">>> Hub: run by the host library; devices behind it connect on their own.");
#else
        ulog(">>> Hub: no hub support in this build; devices behind it are not reached.");
#endif
        usb_host_device_close(s_client, dev);
        memset(ud, 0, sizeof(*ud));
        return;
    }

#if CONFIG_IDF_TARGET_ESP32P4
    // The first device after full-speed-only mode's devices have gone (see s_fs_only).
    if (s_fs_only && s_fs_idle) {
        s_fs_idle = false;
        if (!behind_hub) {
            s_fs_leave = true;          // the loop reinstalls; the device stays open for host_release
            return;
        }
    }
#endif

    // The device is attached: it leaves the session's switched-off list (it
    // was plugged in again after a switch-off, or after USB_OFF_FILE stopped
    // listing it).
    off_forget(ud);

    err = usb_host_get_active_config_descriptor(dev, &ud->cfg);
    if (err != ESP_OK || !ud->cfg) {
        ulog("config desc failed: %s", esp_err_to_name(err));
        ud->cfg = NULL;
        return;                         // stays open: its DEV_GONE frees the entry
    }

    // Generic interface map (drivers do their own walks in probe); also
    // collect the interface triples the dynamic-driver manifests match on.
    IfTriple triples[DYN_MAX_TRIPLES];
    int ntriples = 0;
    uint8_t  walk_class = 0;                    // class of the interface the walk is in
    uint8_t  walk_sub   = 0, walk_proto = 0;    //   its subclass and protocol
    UsbIface* walk_if   = NULL;                 // its entry in ud->ifs, when it got one
    uint16_t hid_len[USB_DEV_IFACES] = {0};     // length of each kept HID interface's report descriptor
    const usb_standard_desc_t* d = (const usb_standard_desc_t*)ud->cfg;
    int offset = 0;
    while ((d = usb_parse_next_descriptor(d, ud->cfg->wTotalLength, &offset)) != NULL) {
        // A descriptor that does not lie whole inside the configuration ends
        // the walk: the iterator answers for the descriptor's first bytes only.
        if (offset + 2 > (int)ud->cfg->wTotalLength || d->bLength < 2 ||
            offset + d->bLength > (int)ud->cfg->wTotalLength) break;
        if (d->bDescriptorType == USB_B_DESCRIPTOR_TYPE_ENDPOINT && d->bLength >= 7 && walk_class == USB_CLASS_VIDEO) {
            const usb_ep_desc_t* e = (const usb_ep_desc_t*)d;
            if (USB_EP_DESC_GET_XFERTYPE(e) == USB_TRANSFER_TYPE_ISOCHRONOUS && USB_EP_DESC_GET_EP_DIR(e)) {
                const uint32_t bytes = (uint32_t)USB_EP_DESC_GET_MPS(e) * (USB_EP_DESC_GET_MULT(e) + 1);
                if (bytes > ud->video_in_max) ud->video_in_max = bytes;
            }
        }
        // USB Audio 1.0 (4.6.1.1, and 4.6.2.1 for a synch endpoint): at full
        // speed an AudioStreaming interface's isochronous endpoint has
        // bInterval 1, a packet every frame. The Brio 101's full-speed
        // descriptors keep its high-speed value 4, a packet every 8 frames,
        // each with one millisecond of audio. The host library polls as the
        // descriptor says, so the cached copy (host RAM; the device never sees
        // it) gets 1 before any driver claims the interface.
        if (d->bDescriptorType == USB_B_DESCRIPTOR_TYPE_ENDPOINT && d->bLength >= 7 && full_speed &&
            walk_class == USB_CLASS_AUDIO && walk_sub == 0x02 && walk_proto == 0x00) {
            usb_ep_desc_t* e = (usb_ep_desc_t*)d;
            if (USB_EP_DESC_GET_XFERTYPE(e) == USB_TRANSFER_TYPE_ISOCHRONOUS && e->bInterval != 1) {
                ulog("audio ep %02X: bInterval %u -> 1 (USB Audio 1.0 at full speed)",
                     e->bEndpointAddress, e->bInterval);
                e->bInterval = 1;
            }
        }
        // The HID descriptor that follows a HID interface descriptor: its
        // first class descriptor entry, when that is a report descriptor
        // (type 0x22), gives the report descriptor's length.
        if (d->bDescriptorType == 0x21 && walk_class == USB_CLASS_HID && walk_if && d->bLength >= 9) {
            const uint8_t* b = (const uint8_t*)d;
            if (b[6] == 0x22) hid_len[walk_if - ud->ifs] = (uint16_t)(b[7] | (b[8] << 8));
        }
        if (d->bDescriptorType != USB_B_DESCRIPTOR_TYPE_INTERFACE || d->bLength < 9) continue;
        const usb_intf_desc_t* i = (const usb_intf_desc_t*)d;
        walk_class = i->bInterfaceClass;
        walk_sub   = i->bInterfaceSubClass;
        walk_proto = i->bInterfaceProtocol;
        walk_if    = NULL;
        ulog("IF %u alt %u: class %02X/%02X (%s) eps %u",
             i->bInterfaceNumber, i->bAlternateSetting,
             i->bInterfaceClass, i->bInterfaceSubClass,
             class_name(i->bInterfaceClass), i->bNumEndpoints);
        if (ud->info.kind == UKIND_NONE && i->bInterfaceClass != USB_CLASS_PER_INTERFACE)
            ud->info.kind = class_to_kind(i->bInterfaceClass);
        if (ntriples < DYN_MAX_TRIPLES) {
            triples[ntriples].cls   = i->bInterfaceClass;
            triples[ntriples].sub   = i->bInterfaceSubClass;
            triples[ntriples].proto = i->bInterfaceProtocol;
            ntriples++;
        }
        if (i->bAlternateSetting == 0 && ud->nifs < USB_DEV_IFACES) {
            walk_if = &ud->ifs[ud->nifs++];
            walk_if->num   = i->bInterfaceNumber;
            walk_if->cls   = i->bInterfaceClass;
            walk_if->sub   = i->bInterfaceSubClass;
            walk_if->proto = i->bInterfaceProtocol;
        }
    }

    // What kind of HID device each HID interface is: the start of its report
    // descriptor, asked from the device. An interface whose request fails
    // keeps usage 0/0.
    for (int k = 0; k < ud->nifs; k++) {
        if (ud->ifs[k].cls != USB_CLASS_HID || hid_len[k] == 0) continue;
        uint8_t  rep[32];
        const uint16_t n = hid_len[k] < sizeof(rep) ? hid_len[k] : (uint16_t)sizeof(rep);
        if (core_control_dev(ud->dev, 0x81, 0x06 /*GET_DESCRIPTOR*/, 0x2200 /*report*/, ud->ifs[k].num, rep, n))
            hid_top_usage(rep, n, &ud->ifs[k].usage_page, &ud->ifs[k].usage);
    }

    // Load any installed dynamic drivers whose manifest matches this device
    // (into the boot-reserved pool), then probe: dynamics first, built-ins
    // after — a probed dynamic suppresses a built-in of the same name (the
    // dogfood/override rule). Each probe fully resets its driver's state and
    // logs its own findings (audio prints its ">>> Audio device ready" line).
    // A driver that serves another device is not asked: one device per driver.
    dyn_scan_and_load(triples, ntriples);

    const int di = (int)(ud - s_devs);
    bool any = false;
    int  serving = 0;                   // drivers bound to other devices
    for (int i = 0; i < s_ndrv; i++) {
        if (s_drv[i].builtin) continue;
        if (s_drv[i].probed) { serving++; continue; }
        bool ok;
        {
            CallCtx c(i, ud);
            ok = s_drv[i].d->probe && s_drv[i].d->probe(&s_api);
        }
        if (ok) { s_drv[i].probed = true; s_drv[i].dev = (int8_t)di; s_drv[i].running = false; }
        any = any || ok;
    }
    for (int i = 0; i < s_ndrv; i++) {
        if (!s_drv[i].builtin) continue;
        if (s_drv[i].probed) { serving++; continue; }
        int twin = -1;                  // a dynamic of the same name, bound to a device
        for (int j = 0; j < s_ndrv; j++)
            if (!s_drv[j].builtin && s_drv[j].probed &&
                strcmp(s_drv[j].d->name, s_drv[i].d->name) == 0) {
                twin = j;
                break;
            }
        if (twin >= 0) {
            if (s_drv[twin].dev == di) ulog("drv: builtin %s suppressed by module", s_drv[i].d->name);
            continue;
        }
        bool ok;
        {
            CallCtx c(i, ud);
            ok = s_drv[i].d->probe && s_drv[i].d->probe(&s_api);
        }
        if (ok) { s_drv[i].probed = true; s_drv[i].dev = (int8_t)di; s_drv[i].running = false; }
        any = any || ok;
    }

    // Modules that matched by manifest but declined at probe: unload now —
    // nothing stays in the pool for a device it doesn't serve.
    dyn_unload_unprobed();

    // Classification tail — same messages/priority as the monolith.
    if (!drv_bound("audio", ud)) {
        if (drv_bound("msc", ud))
            ulog(">>> Storage detected — mounting.");
        else if (drv_bound("kbd", ud))
            ulog(">>> Keyboard detected — driver starting.");
        else if (!any && serving)
            ulog(">>> Device kind: %s; no free driver (%d serve other devices).",
                 kind_name(ud->info.kind), serving);
        else if (!any)
            ulog(">>> Device kind: %s (no driver yet).", kind_name(ud->info.kind));
    }

#if CONFIG_IDF_TARGET_ESP32S3
    fifo_note(ud, any);
#endif
}

// _usb_rescan(): a driver installed while its device is attached. Every
// installed driver whose manifest matches an attached device and that is not
// loaded yet is loaded and probes that device, as at its attach; the usb_task
// loop then starts the ones that bound. A module named like a built-in
// driver that serves a device is left out: it takes over at the next plug.
static volatile bool s_rescan_req = false;

static void rescan_device(UsbDev* ud) {
    if (!ud->cfg || ud->nifs == 0) return;
    IfTriple triples[USB_DEV_IFACES];
    for (int k = 0; k < ud->nifs; k++) {
        triples[k].cls   = ud->ifs[k].cls;
        triples[k].sub   = ud->ifs[k].sub;
        triples[k].proto = ud->ifs[k].proto;
    }
    dyn_scan_and_load(triples, ud->nifs);

    const int di = (int)(ud - s_devs);
    bool bound = false;
    for (int i = 0; i < s_ndrv; i++) {
        if (s_drv[i].builtin) continue;
        if (s_drv[i].probed) {
            bound = bound || s_drv[i].dev == di;
            continue;
        }
        bool twin = false;              // a built-in of the same name that serves a device
        for (int j = 0; j < s_ndrv && !twin; j++)
            twin = s_drv[j].builtin && s_drv[j].probed && strcmp(s_drv[j].d->name, s_drv[i].d->name) == 0;
        if (twin) continue;
        if (drv_declined(ud, s_drv[i].d->name)) continue;
        bool ok;
        {
            CallCtx c(i, ud);
            ok = s_drv[i].d->probe && s_drv[i].d->probe(&s_api);
        }
        if (!ok) continue;
        s_drv[i].probed  = true;
        s_drv[i].dev     = (int8_t)di;
        s_drv[i].running = false;
        bound = true;
        ulog("drv: %s now serves the device at addr %u", s_drv[i].d->name, ud->addr);
    }
    for (int i = 0; i < s_ndrv; i++)
        bound = bound || (s_drv[i].builtin && s_drv[i].probed && s_drv[i].dev == di);
    dyn_unload_unprobed();
#if CONFIG_IDF_TARGET_ESP32S3
    fifo_note(ud, bound);
#endif
}

// Built-in driver i, unbound by driver_gave_up, is offered to the attached
// devices in table order and serves the first whose probe takes it. None is
// asked while a module of the same name serves a device (the attach rule),
// and a device the driver gave up on is not asked.
static void offer_builtin(int i) {
    for (int j = 0; j < s_ndrv; j++)
        if (!s_drv[j].builtin && s_drv[j].probed && strcmp(s_drv[j].d->name, s_drv[i].d->name) == 0) return;
    for (int k = 0; k < USB_MAX_DEVICES; k++) {
        UsbDev* ud = &s_devs[k];
        if (!ud->dev || ud->gone || !ud->cfg || ud->nifs == 0) continue;
        if (drv_declined(ud, s_drv[i].d->name)) continue;
        bool ok;
        {
            CallCtx c(i, ud);
            ok = s_drv[i].d->probe && s_drv[i].d->probe(&s_api);
        }
        if (!ok) continue;
        s_drv[i].probed  = true;
        s_drv[i].dev     = (int8_t)k;
        s_drv[i].running = false;
        ulog("drv: %s now serves the device at addr %u", s_drv[i].d->name, ud->addr);
#if CONFIG_IDF_TARGET_ESP32S3
        fifo_note(ud, true);
#endif
        return;
    }
}

// Drivers gave[0..n) gave up on their devices in this pass of the usb_task
// loop: a start that failed and left want() false (the driver dropped its
// own profile, the no-retry-spin rule; the storage driver does it for a
// card reader with no card, whose unit never becomes ready). Each is
// unbound, its name kept on that device, and offered to the other attached
// devices: a built-in by offer_builtin, a module by rescan_device on each
// device (which loads the modules a device's interfaces match and unloads
// the ones no device takes). A device whose declined list is full keeps the
// driver bound and unstarted: without its name on the list the device would
// be offered the driver again at once.
static void driver_gave_up(const int8_t* gave, int n) {
    int  freed_builtin[USB_MAX_DRIVERS];
    int  nfreed    = 0;
    bool dyn_freed = false;
    for (int g = 0; g < n; g++) {
        DrvSlot* st = &s_drv[gave[g]];
        UsbDev*  ud = slot_dev(gave[g]);
        if (!ud) continue;
        if (ud->ndeclined >= USB_DEV_DECLINES) {
            ulog("drv: %s gave up on the device at addr %u; it stays bound (%d declines kept already)",
                 st->d->name, ud->addr, USB_DEV_DECLINES);
            continue;
        }
        strncpy(ud->declined[ud->ndeclined], st->d->name, sizeof(ud->declined[0]) - 1);
        ud->declined[ud->ndeclined][sizeof(ud->declined[0]) - 1] = '\0';
        ud->ndeclined++;
        ulog("drv: %s gave up on the device at addr %u; offered to the others", st->d->name, ud->addr);
        st->probed = false;
        st->dev    = -1;
        if (st->builtin) freed_builtin[nfreed++] = gave[g];
        else             dyn_freed = true;
    }
    for (int f = 0; f < nfreed; f++) offer_builtin(freed_builtin[f]);
    if (dyn_freed) {
        for (int k = 0; k < USB_MAX_DEVICES; k++)
            if (s_devs[k].dev && !s_devs[k].gone) rescan_device(&s_devs[k]);
        dyn_unload_unprobed();
    }
}

// The session list's entry of the device (vid, pid) on hub port `port`, or
// NULL.
static UsbOffDev* off_entry(uint16_t vid, uint16_t pid, uint8_t port) {
    for (int k = 0; k < s_noff; k++)
        if (s_off[k].vid == vid && s_off[k].pid == pid && s_off[k].port == port) return &s_off[k];
    return NULL;
}

// Device ud is attached and stays on: its entry leaves the session list (it
// was plugged in again, or USB_OFF_FILE lists it no more).
static void off_forget(const UsbDev* ud) {
    UsbOffDev* o = off_entry(ud->info.vid, ud->info.pid, ud->port);
    if (!o) return;
    const int last = s_noff - 1;
    *o = s_off[last];
    s_noff = last;
}

// Reads USB_OFF_FILE into s_kept (usb_task). No file: the list is empty. A
// line longer than the buffer is read to its end, so its tail is not taken
// for a line; a line that does not start "VVVV:PPPP" is passed over.
static void kept_load(void) {
    s_nkept = 0;
    FILE* f = fopen(USB_OFF_FILE, "r");
    if (!f) return;
    if (!s_kept)
        s_kept = (UsbKept*)heap_caps_malloc(sizeof(UsbKept) * USB_OFF_LINES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_kept) {
        ulog("Kept-off list not read: no memory for its %d entries", USB_OFF_LINES);
        fclose(f);
        return;
    }
    char line[64];
    for (int n = 0; n < USB_OFF_LINES && fgets(line, sizeof(line), f); n++) {
        if (!strchr(line, '\n')) {
            int c;
            while ((c = fgetc(f)) != EOF && c != '\n') {}
        }
        char* end = NULL;
        const unsigned long v = strtoul(line, &end, 16);
        if (end == line || *end != ':') continue;
        char* end2 = NULL;
        const unsigned long p = strtoul(end + 1, &end2, 16);
        if (end2 == end + 1) continue;
        UsbKept* k = &s_kept[s_nkept];
        k->vid = (uint16_t)v;
        k->pid = (uint16_t)p;
        while (*end2 == ' ' || *end2 == '\t') end2++;
        size_t len = strcspn(end2, "\r\n");
        while (len > 0 && end2[len - 1] == ' ') len--;
        if (len > sizeof(k->name) - 1) len = sizeof(k->name) - 1;
        memcpy(k->name, end2, len);
        k->name[len] = 0;
        s_nkept = s_nkept + 1;
    }
    fclose(f);
}

// The entry of the device (vid, pid) in s_kept: the user keeps it off. NULL:
// s_kept does not list it.
static const UsbKept* kept_find(uint16_t vid, uint16_t pid) {
    for (int k = 0; k < s_nkept; k++)
        if (s_kept[k].vid == vid && s_kept[k].pid == pid) return &s_kept[k];
    return NULL;
}

// The host library's enumeration filter (usb_host_config_t.enum_filter_cb),
// called in usb_task, inside the library's processing, for every device
// once its device descriptor is read: false refuses the device. A device
// behind a hub that s_kept lists is refused. The library then ends its
// enumeration, disables its hub port and removes it before it handles the
// hub's next port: the device takes no USB channel and no device entry, and
// no NEW_DEV comes for it. The port stays disabled until the device is
// plugged in again, its hub enumerates again or host mode starts again, and
// each of those asks here again. A device on the board's own port (hub_port
// 0) is never refused. A refused device is entered in the session's
// switched-off list under the name the file has for it (its strings are not
// read by then); with that list full it is refused all the same. cfg_value
// stays the library's default.
static bool kept_filter(const usb_device_desc_t* dd, uint8_t* cfg_value, uint8_t hub_port) {
    (void)cfg_value;
    if (hub_port == 0) return true;
    const UsbKept* k = kept_find(dd->idVendor, dd->idProduct);
    if (!k) return true;
    UsbOffDev* o = off_entry(k->vid, k->pid, hub_port);
    if (!o && s_noff < USB_MAX_OFF) {
        o = &s_off[s_noff];
        o->vid = k->vid;
        o->pid = k->pid;
        memcpy(o->product, k->name, sizeof(o->product));
        o->port = hub_port;
        s_noff = s_noff + 1;
    }
    if (k->name[0]) ulog("Kept off: %s, hub port %u", k->name, hub_port);
    else            ulog("Kept off: device %04X:%04X, hub port %u", k->vid, k->pid, hub_port);
    return false;
}

// Switches off the hub port device ud is on, in usb_task. The host library
// disables the port (hub_port_disable: no more resets of it,
// ClearPortFeature PORT_ENABLE to the hub) and reports the device gone, so
// its DEV_GONE releases it here as an unplug does and its channels go back;
// the device stays plugged in and powered. The port stays disabled until the
// device is plugged in again, its hub enumerates again or host mode starts
// again. A device on the board's own port is refused. kept: USB_OFF_FILE
// lists the device, which the log line says. False: not switched off
// (logged).
static bool port_off_dev(UsbDev* ud, bool kept) {
    usb_device_info_t info;
    esp_err_t err = usb_host_device_info(ud->dev, &info);
    if (err != ESP_OK) {
        ulog("Switch off: addr %u: %s", ud->addr, esp_err_to_name(err));
        return false;
    }
    if (!info.parent.dev_hdl || info.parent.port_num == 0) {
        ulog("Switch off: addr %u is on the board's own port", ud->addr);
        return false;
    }
    UsbOffDev* o = off_entry(ud->info.vid, ud->info.pid, info.parent.port_num);
    if (!o && s_noff >= USB_MAX_OFF) {
        ulog("Switch off: %d devices are switched off already", USB_MAX_OFF);
        return false;
    }
    err = hub_port_disable(info.parent.dev_hdl, info.parent.port_num);
    if (err != ESP_OK) {
        ulog("Switch off: hub port %u: %s", info.parent.port_num, esp_err_to_name(err));
        return false;
    }
    if (!o) {
        o = &s_off[s_noff];
        o->vid = ud->info.vid;
        o->pid = ud->info.pid;
        memcpy(o->product, ud->info.product, sizeof(o->product));
        o->product[sizeof(o->product) - 1] = 0;
        o->port = info.parent.port_num;
        s_noff = s_noff + 1;
    }
    ulog("Switched off: %s, hub port %u (%s)", o->product[0] ? o->product : "device", o->port,
         kept ? "kept off" : "back after a replug or a host restart");
    return true;
}

// _usb_port_off's request: the device at addr.
static void port_off(uint8_t addr) {
    UsbDev* ud = NULL;
    for (int k = 0; k < USB_MAX_DEVICES; k++)
        if (s_devs[k].dev && !s_devs[k].gone && s_devs[k].addr == addr) ud = &s_devs[k];
    if (!ud) {
        ulog("Switch off: no device at addr %u", addr);
        return;
    }
    kept_load();                        // USB Host wrote the file before it asked
    port_off_dev(ud, kept_find(ud->info.vid, ud->info.pid) != NULL);
}

// ── Host task ────────────────────────────────────────────────────────────────

// The host library's report lines (usb_host_config_t.report_cb): each
// enumeration's start, its failed attempts and an end without a device; the
// board port's disconnections, port errors and failed resets; the devices a
// port does not add; a hub port's errors; a hub released or stopped for an
// error. Called in usb_task, inside the library's processing.
static void lib_report(const char* line, void* arg) {
    (void)arg;
    ulog("%s", line);
}

// Installs the host library (the S3: with the split s_split names) and
// registers this core's client. The library asks kept_filter about every
// device it enumerates and reports to lib_report. Runs in usb_task:
// esp_intr_alloc binds the host interrupt to the calling core, core 1.
#if !CONFIG_USB_HOST_ENABLE_ENUM_FILTER_CALLBACK
#error "CONFIG_USB_HOST_ENABLE_ENUM_FILTER_CALLBACK must be y: the host library asks kept_filter about every device"
#endif
static esp_err_t host_install(void) {
    usb_host_config_t host_cfg = {};
    host_cfg.skip_phy_setup = false;
    host_cfg.intr_flags     = 0;
    host_cfg.enum_filter_cb = kept_filter;
    host_cfg.report_cb      = lib_report;
#if CONFIG_IDF_TARGET_ESP32S3
    host_cfg.fifo_settings_custom.rx_fifo_lines = fifo_rx_lines(s_split);
    if (s_split == SPLIT_CAMERA) {
        host_cfg.fifo_settings_custom.nptx_fifo_lines = 16;
        host_cfg.fifo_settings_custom.ptx_fifo_lines  = 32;
    } else {
        host_cfg.fifo_settings_custom.nptx_fifo_lines = 48;
        host_cfg.fifo_settings_custom.ptx_fifo_lines  = 48;
    }
#endif
#if CONFIG_IDF_TARGET_ESP32P4
    host_cfg.fsls_only = s_fs_only;
#endif
    esp_err_t err = usb_host_install(&host_cfg);
    if (err != ESP_OK) {
        ulog("usb_host_install failed: %s", esp_err_to_name(err));
        return err;
    }
    s_installed = true;
#if CONFIG_IDF_TARGET_ESP32S3
    const auto& f = host_cfg.fifo_settings_custom;   // an unnamed struct in usb_host.h
    ulog("FIFO %s: IN <= %u B, OUT <= %u B, periodic OUT <= %u B", split_name(s_split),
         (unsigned)fifo_in_limit(s_split), (unsigned)(f.nptx_fifo_lines * 4),
         (unsigned)(f.ptx_fifo_lines * 4));
#endif
#if CONFIG_IDF_TARGET_ESP32P4
    if (s_fs_only) ulog("Full speed only: every device on the port runs at full or low speed while it lasts");
#endif

    usb_host_client_config_t client_cfg = {};
    client_cfg.is_synchronous              = false;
    client_cfg.max_num_event_msg           = 5;
    client_cfg.async.client_event_callback = client_event_cb;
    client_cfg.async.callback_arg          = NULL;
    err = usb_host_client_register(&client_cfg, &s_client);
    if (err != ESP_OK) {
        ulog("client_register failed: %s", esp_err_to_name(err));
        usb_host_uninstall();
        s_installed = false;
        s_client = NULL;
        return err;
    }
    return ESP_OK;
}

static bool s_wait_logged = false;   // "devices wait" said for the current wait

// Device ud's drivers stopped and unbound, the modules no driver binds any
// more unloaded, the device closed and its entry freed. present: still
// attached (host stop, FIFO change) or gone (DEV_GONE).
static void device_release(UsbDev* ud, bool present) {
    const int di = (int)(ud - s_devs);
    for (int i = 0; i < s_ndrv; i++) {
        if (!s_drv[i].probed || s_drv[i].dev != di) continue;
        if (s_drv[i].running) {
            CallCtx c(i, ud);
            s_drv[i].d->stop(&s_api, present);
            s_drv[i].running = false;
        }
        slot_input_clear(&s_drv[i]);
        slot_screen_release(&s_drv[i]);
        s_drv[i].probed    = false;
        s_drv[i].dev       = -1;
        s_drv[i].chan_wait = false;
    }
    dyn_unload_unprobed();              // stopped above; pool space returns here
    if (ud->dev) {
        ctrl_orphans_drain(ud->dev);
        usb_host_device_close(s_client, ud->dev);
    }
    memset(ud, 0, sizeof(*ud));
    s_wait_logged = false;
}

// Host channels, once a pass of the usb_task loop: the counts for
// _usb_device(), and the drivers that wait for a channel (DrvSlot.chan_wait).
// When fewer channels are allocated than at the latest claim that failed for
// want of one, each waiting driver probes its device again (probe is the
// driver's state reset: a driver that dropped its profile at the failed
// start has it back) and the loop starts it. A driver whose probe now
// refuses the device is unbound; a built-in is then offered to the other
// devices.
static void chan_service(void) {
    int total = 0, in_use = 0;
    if (usb_host_lib_channels(&total, &in_use) != ESP_OK) return;
    s_chan_total  = total;
    s_chan_in_use = in_use;
    if (s_chan_wait_mark < 0 || in_use >= s_chan_wait_mark) return;
    s_chan_wait_mark = -1;
    bool dyn_unbound = false;
    for (int i = 0; i < s_ndrv; i++) {
        DrvSlot* st = &s_drv[i];
        if (!st->chan_wait) continue;
        st->chan_wait = false;
        UsbDev* ud = slot_dev(i);
        if (!st->probed || !ud || ud->gone) continue;
        bool ok;
        {
            CallCtx c(i, ud);
            ok = st->d->probe && st->d->probe(&s_api);
        }
        if (ok) continue;
        ulog("drv: %s takes the device at addr %u no more", st->d->name, ud->addr);
        st->probed = false;
        st->dev    = -1;
        if (st->builtin) offer_builtin(i);
        else             dyn_unbound = true;
    }
    if (dyn_unbound) dyn_unload_unprobed();
}

// A step of host_release that did not finish within its bound: the line goes
// to the USB log, the step and its error to the crash record (abort).
[[noreturn]] static void host_release_fault(const char* step, esp_err_t err) {
    char msg[96];
    snprintf(msg, sizeof(msg), "USB host stop: %s: %s", step, esp_err_to_name(err));
    ulog("%s", msg);
    esp_system_abort(msg);
}

#define HOST_RELEASE_DEREG_PASSES 100   // client deregistration tries, 10 ms apart
#define HOST_RELEASE_FREE_MS      2000  // wait for ALL_FREE after a free-all
#define HOST_RELEASE_ROUNDS       5     // free-all rounds (a device or an event came during the last one)

// Every device released, the client gone and the host library uninstalled,
// in the order usb_host.h requires: the client deregistered, every device
// freed (usb_host_device_free_all(), which also ends an enumeration in
// progress, then ALL_FREE), then the uninstall. A device that attaches or
// leaves meanwhile makes the uninstall refuse (a device object or a pending
// event): the devices are freed again. A step that does not finish within its
// bound ends in host_release_fault.
static void host_release(void) {
    for (int k = 0; k < USB_MAX_DEVICES; k++)
        if (s_devs[k].dev) device_release(&s_devs[k], true);
    dyn_unload_all();
    s_new_count = 0;

    // The client's remaining events (completions, endpoint events) are handled
    // before it deregisters; deregistration refuses while it has any.
    esp_err_t err = ESP_FAIL;
    for (int i = 0; i < HOST_RELEASE_DEREG_PASSES; i++) {
        uint32_t f = 0;
        usb_host_lib_handle_events(0, &f);
        usb_host_client_handle_events(s_client, 0);
        err = usb_host_client_deregister(s_client);
        if (err == ESP_OK) break;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (err != ESP_OK) host_release_fault("client deregistration", err);
    s_client = NULL;
    s_new_count = 0;                    // a NEW_DEV handled in the loop above names no device of the next session

    const char* refused = "";           // why the last round did not end in the uninstall
    for (int round = 0;; round++) {
        if (round >= HOST_RELEASE_ROUNDS) host_release_fault(refused, err);
        err = usb_host_device_free_all();
        if (err == ESP_ERR_NOT_FINISHED) {
            bool all_free = false;
            const TickType_t t0 = xTaskGetTickCount();
            while (!all_free && xTaskGetTickCount() - t0 < pdMS_TO_TICKS(HOST_RELEASE_FREE_MS)) {
                uint32_t f = 0;
                usb_host_lib_handle_events(pdMS_TO_TICKS(50), &f);
                all_free = (f & USB_HOST_LIB_EVENT_FLAGS_ALL_FREE) != 0;
            }
            if (!all_free) host_release_fault("devices not freed", ESP_ERR_TIMEOUT);
        } else if (err != ESP_OK) {
            host_release_fault("free all", err);
        }
        // The library's pending events and flags (NO_CLIENTS from the
        // deregistration) are handled before the uninstall checks them.
        uint32_t f = 0;
        usb_host_lib_handle_events(0, &f);
        // Device objects come only from the library's processing in this
        // task, so none can appear between this count and the uninstall.
        usb_host_lib_info_t info;
        err = usb_host_lib_info(&info);
        if (err != ESP_OK) host_release_fault("library info", err);
        if (info.num_devices > 0) {
            err = ESP_ERR_INVALID_STATE;    // a device attached after this round's free-all
            refused = "devices still attached after the free-all rounds";
            continue;
        }
        err = usb_host_uninstall();
        if (err == ESP_OK) break;
        if (err != ESP_ERR_INVALID_STATE) host_release_fault("uninstall", err);
        refused = "uninstall still refused after the free-all rounds";
    }
    s_installed = false;
}

#if CONFIG_IDF_TARGET_ESP32S3
// The host library installed again with the split `sp`: the attached devices
// enumerate again under it. A failed install ends host mode.
static void host_reinstall(FifoSplit sp) {
    host_release();
    s_split = sp;
    if (host_install() != ESP_OK) {
        ulog("FIFO change: host did not come back, host mode stops");
        s_stop_req = true;
    }
}
#endif

#if CONFIG_IDF_TARGET_ESP32P4
// The host library installed again full/low-speed only, or not (s_fs_only):
// the attached devices enumerate again under it. A failed install ends host
// mode.
static void host_reinstall_fs(bool on) {
    host_release();
    s_fs_only  = on;
    s_fs_idle  = false;
    s_fs_leave = false;
    if (host_install() != ESP_OK) {
        ulog("Full speed only: host did not come back, host mode stops");
        s_stop_req = true;
    }
}
#endif

static void usb_task(void*) {
    s_usb_task_handle = xTaskGetCurrentTaskHandle();   // dual-context wait test
    // Install from THIS task so esp_intr_alloc binds a core-1 interrupt slot.
    if (host_install() != ESP_OK) {
        s_running = false; vTaskDelete(NULL); return;
    }
    kept_load();                        // before the loop's first enumeration asks kept_filter

    // Board port power (power_dev.h): true when the board itself supplies
    // 5 V to an attached device.
    if (power_dev_usb_host_begin())
        ulog("Host running — plug in a device (this port supplies 5 V).");
    else
        ulog("Host running — plug in a powered dongle.");

    while (!s_stop_req) {
        uint32_t flags = 0;
        usb_host_lib_handle_events(0, &flags);
        usb_host_client_handle_events(s_client, pdMS_TO_TICKS(50));
        power_dev_usb_host_tick();

        // DEV_GONE strictly BEFORE NEW_DEV: a fast re-enumeration (e.g. a
        // dongle switching protocol identity, like the 8BitDo D-input <->
        // XInput toggle) delivers BOTH events in one pump pass. Opening the
        // new device while the old one's drivers still held it orphaned the
        // new device inside the host stack — the next enumeration then died
        // in usbh. So gone devices are released first, and a pending address
        // is opened only once a device entry is free; it waits however many
        // passes that takes.
        //
        // The drivers a gone device served are offered to the devices still
        // attached, as driver_gave_up offers a driver that gave up: a second
        // microphone, keyboard or drive, passed over while the driver served
        // the first, gets it now. Built-ins by offer_builtin (their slots are
        // the first in the table: unloading a module does not move them),
        // modules by the rescan below.
        int  freed_builtin[USB_MAX_DRIVERS];
        int  nfreed      = 0;
        bool module_left = false;
        for (int k = 0; k < USB_MAX_DEVICES; k++) {
            if (!s_devs[k].dev || !s_devs[k].gone) continue;
            ulog("Device disconnected, addr %u.", s_devs[k].addr);
            for (int i = 0; i < s_ndrv; i++) {
                if (!s_drv[i].probed || s_drv[i].dev != k) continue;
                if (!s_drv[i].builtin)            module_left = true;
                else if (nfreed < USB_MAX_DRIVERS) freed_builtin[nfreed++] = i;
            }
            device_release(&s_devs[k], false);
#if CONFIG_IDF_TARGET_ESP32S3
            if (dev_count() == 0) s_split_changed = false;   // the next device may change the split
#endif
#if CONFIG_IDF_TARGET_ESP32P4
            if (s_fs_only && dev_count() == 0) s_fs_idle = true;   // full-speed-only mode has no device left
#endif
        }
        if (dev_count() > 0) {
            for (int f = 0; f < nfreed; f++) offer_builtin(freed_builtin[f]);
            if (module_left) s_rescan_req = true;
        }
        while (s_new_count > 0) {
            UsbDev* ud = NULL;
            for (int k = 0; k < USB_MAX_DEVICES && !ud; k++)
                if (!s_devs[k].dev) ud = &s_devs[k];
            if (!ud) {
                if (!s_wait_logged)
                    ulog("%d device(s) wait: all %d device entries in use", s_new_count, USB_MAX_DEVICES);
                s_wait_logged = true;
                break;
            }
            const uint8_t addr = s_new_addrs[0];
            s_new_count--;
            memmove(s_new_addrs, s_new_addrs + 1, (size_t)s_new_count);
            describe_device(ud, addr);
#if CONFIG_IDF_TARGET_ESP32S3
            if (s_split_change) break;
#endif
#if CONFIG_IDF_TARGET_ESP32P4
            if (s_fs_leave) break;
#endif
        }
        if (s_rescan_req) {
            s_rescan_req = false;
            for (int k = 0; k < USB_MAX_DEVICES; k++)
                if (s_devs[k].dev && !s_devs[k].gone) rescan_device(&s_devs[k]);
        }
        if (s_off_req >= 0) {
            const int addr = s_off_req;
            s_off_req = -1;
            port_off((uint8_t)addr);
        }
#if CONFIG_IDF_TARGET_ESP32S3
        // The device just described needs the other FIFO split: reinstall
        // before any driver starts (host_release clears the probes).
        if (s_split_change) {
            s_split_change = false;
            host_reinstall(s_split_next);
            continue;
        }
#endif
#if CONFIG_IDF_TARGET_ESP32P4
        // Full-speed-only mode's devices have gone and the device just
        // described is on the port itself: the host comes back without it
        // before any driver starts (host_release clears the probes).
        if (s_fs_leave) {
            ulog("Full speed only off: its devices are gone and this one is on the port itself; host restarts");
            host_reinstall_fs(false);
            continue;
        }
        // The host library refused a full/low-speed device behind a
        // high-speed hub: the host comes back full/low-speed only.
        if (!s_fs_only && usb_host_lib_fsls_wanted()) {
            ulog("Hub: FS/LS device behind a HS hub; host restarts full speed only");
            host_reinstall_fs(true);
            continue;
        }
#endif

        // Host channels: the counts, and the drivers that wait for one.
        chan_service();

        // Per-driver want/start/stop + tick. want() folds in driver prefs
        // (audio routing) and driver give-up (a start failure that
        // invalidates the driver's own profile drops want to false — the
        // monolith's no-retry-spin semantics). Don't START mid-guard. The
        // drivers that give up are handled after the pass (driver_gave_up
        // can unload modules, which moves the slots). A start that failed
        // at a claim for want of a host channel (chan_short, core_claim) is
        // no give-up: the driver stays on its device and waits (chan_wait)
        // until chan_service has probed it again.
        int8_t gave[USB_MAX_DRIVERS];
        int    ngave = 0;
        for (int i = 0; i < s_ndrv; i++) {
            DrvSlot* st = &s_drv[i];
            const UsbDriverDesc* d = st->d;
            if (!st->probed) continue;
            CallCtx c(i, slot_dev(i));
            bool w = d->want ? d->want() : true;
            if (w && !st->running && !st->chan_wait) {
                st->chan_short = false;
                st->running = d->start(&s_api);
                if (!st->running && st->chan_short) {
                    st->chan_wait = true;
                    const UsbDev* wd = slot_dev(i);
                    ulog("drv: %s waits for a USB channel (addr %u)", d->name, wd ? wd->addr : 0);
                } else if (!st->running && d->want && !d->want()) {
                    gave[ngave++] = (int8_t)i;
                }
            } else if (!w && st->running) {
                d->stop(&s_api, true);
                st->running = false;
                slot_input_clear(st);
                slot_screen_release(st);
            }
            if (st->running && d->tick) d->tick(&s_api);
        }
        if (ngave) driver_gave_up(gave, ngave);

        cam_service();
        mic_service();
    }

    // Teardown in the order usb_host.h requires. The host library is not
    // installed here only after a reinstall whose install failed.
    const bool released = s_installed;
    if (released) host_release();
    s_chan_total  = 0;
    s_chan_in_use = 0;
    s_nkept = 0;
    if (s_kept) {
        heap_caps_free(s_kept);
        s_kept = NULL;
    }
    cam_service();                      // a request still waiting: every driver has stopped
    mic_service();
    restore_serial_jtag_phy();
    power_dev_usb_host_end();
    ulog("Host stopped (%s). USB serial restored", released ? "clean" : "host library was not installed");
    ulog("(replug the PC cable if it doesn't show).");

    s_running = false;
    vTaskDelete(NULL);
}

// ── Lifecycle ────────────────────────────────────────────────────────────────

// The host interrupt's vector descriptor. esp_intr_alloc() keeps one
// descriptor per interrupt line and core for the rest of the boot, made at
// the line's first use (IDF esp_hw_support/intr_alloc.c, get_desc_for_int;
// esp_intr_free leaves it). The host library allocates its interrupt at
// every install and frees it at the uninstall (hcd_install, hcd_uninstall).
// Made at host mode's first start, the descriptor lies above that session's
// blocks and splits the free space they give back.
// usb_manager_boot_residents() allocates and frees the interrupt once at
// boot: on core 1 and with hcd_install's flags (usb_task installs there,
// intr_flags 0), so the allocator picks the line it picks at a host start.
// It takes the lowest free line that fits at each call: when another driver
// holds this line at a host start, the host gets the next one, and that
// line's descriptor is made then.
static void host_intr_resident_isr(void*) {}

static void host_intr_resident_job(void* arg) {
    esp_err_t* err = (esp_err_t*)arg;
    intr_handle_t h = NULL;
    *err = esp_intr_alloc(usb_dwc_info.controllers[0].irq, ESP_INTR_FLAG_INTRDISABLED,
                          host_intr_resident_isr, NULL, &h);
    if (*err == ESP_OK) *err = esp_intr_free(h);
}

void usb_manager_boot_residents(void) {
    esp_err_t err = ESP_FAIL;
    if (!board_run_on_core1(host_intr_resident_job, &err)) {
        SLog.println("[USB] FAIL: the core-1 job did not run: no host interrupt descriptor made");
    } else if (err != ESP_OK) {
        SLog.printf("[USB] FAIL: the host interrupt's boot allocation: %s\n", esp_err_to_name(err));
    }
}

void usb_manager_init(void (*prefs_save_fn)()) {
    s_log = (char (*)[ULOG_LINE_LEN])heap_caps_calloc(ULOG_LINES, ULOG_LINE_LEN, MALLOC_CAP_SPIRAM);
    if (!s_log) SLog.println("[USB] FAIL: no PSRAM for the log ring");
    s_prefs_save = prefs_save_fn;
    s_ctrlx_mutex = xSemaphoreCreateMutex();          // priority inheritance
    s_ctrlx_sem   = xSemaphoreCreateBinary();
    s_cam_done    = xSemaphoreCreateBinary();
    s_cam_user    = xSemaphoreCreateMutex();
    s_mic_done    = xSemaphoreCreateBinary();
    s_mic_user    = xSemaphoreCreateMutex();

    // Built-ins, in lifecycle order (start/stop/DEV_GONE iterate forward).
    usb_registry_add_builtin(usbaud_desc());
    usb_registry_add_builtin(usbkbd_desc());
    usb_registry_add_builtin(usbmsc_desc());
}

bool usb_manager_start() {
    if (s_running) return true;

    // Drive mode and host mode take turns on the OTG controller: drive mode
    // refuses while host runs (usb_msc_dev.cpp), and the reverse here. On
    // the S3 boards the Arduino TinyUSB device stack has no uninstall, so
    // once a drive session has run the controller can't be handed to the
    // host library until a reboot; the T-Display P4's esp_tinyusb stack
    // uninstalls at session end.
    if (usbdrive_active()) {
        ulog("host unavailable: USB drive mode is running (stop it first)");
        return false;
    }
    if (usbdrive_used_this_boot()) {
        ulog("host unavailable: USB drive mode was used (restart required)");
        return false;
    }

    if (!usbaud_session_reset()) {
        ulog("sink alloc failed (no PSRAM)");
        return false;
    }

    ulog("Switching USB port to HOST mode.");
#if CONFIG_IDF_TARGET_ESP32S3
    ulog("(USB serial is OFF until Stop or reboot)");
#endif

    drv_cmd_clear_all();
    s_stop_req = false;
    s_mic_holds_audio = false;              // no microphone stream is open in a new session
    memset(s_devs, 0, sizeof(s_devs));
    s_noff    = 0;                          // the switched-off ports come back with this session
    s_off_req = -1;
    s_chan_total     = 0;
    s_chan_in_use    = 0;
    s_chan_wait_mark = -1;
    s_new_count   = 0;
    s_wait_logged = false;
    s_cur      = NULL;
    s_cur_slot = -1;
#if CONFIG_IDF_TARGET_ESP32S3
    s_split_change  = false;
    s_split_changed = false;
#endif
#if CONFIG_IDF_TARGET_ESP32P4
    s_fs_only  = false;                     // each host session starts at high speed
    s_fs_idle  = false;
    s_fs_leave = false;
    (void)usb_host_lib_fsls_wanted();       // a refusal from the last session is not this one's
#endif
    s_client = NULL; s_running = true;
    for (int i = 0; i < s_ndrv; i++) {
        s_drv[i].probed  = false;
        s_drv[i].running = false;
        s_drv[i].dev     = -1;
        s_drv[i].chan_short = false;
        s_drv[i].chan_wait  = false;
        slot_input_clear(&s_drv[i]);
    }
    // 8KB stack. A 6KB trim caused crashes ("works then dies after a short
    // time") — the USB host library's enumeration/transfer callbacks run on
    // THIS stack and go deeper than 6KB. Driver hooks share it too (<=2KB
    // per call, per the ABI budget).
    if (xTaskCreatePinnedToCore(usb_task, "usb_mgr", HEAP_FIT(8192), NULL, 4, NULL, 1) != pdPASS) {
        ulog("task create failed");
        s_running = false;
        return false;
    }
    return true;
}

void usb_manager_stop() { if (s_running) s_stop_req = true; }
bool usb_manager_running() { return s_running; }

// ── Lua bridge ───────────────────────────────────────────────────────────────

// _usb_device() -> nil when no device is attached and none is switched off;
// else a table: the first attached device's fields below (none of them when
// every device is switched off; kbd/msc/msc_mb/streaming are the keyboard,
// drive and audio drivers' state, whichever device they serve), devices =
// every attached device in entry order: {addr, vid, pid, product, kind,
// rate, bits (the audio adapter's stream; 0 otherwise), drivers =
// "name,name", port = the hub port it is on (0 = the board's own port),
// waiting = true while a driver of its waits for a host channel
// (DrvSlot.chan_wait), ifaces = its interfaces: {num, cls, sub, proto,
// usage_page, usage} (UsbIface)}, off = the devices switched off in this
// host session: {vid, pid, product, port} (UsbOffDev; empty while host mode
// is off), and channels = {total, in_use}: the controller's host channels
// and how many are allocated (chan_service).
static int lua_usb_device(lua_State* L) {
    UsbDeviceInfo infos[USB_MAX_DEVICES];
    uint8_t       addrs[USB_MAX_DEVICES];
    uint8_t       ports[USB_MAX_DEVICES];
    bool          waits[USB_MAX_DEVICES];
    char          drivers[USB_MAX_DEVICES][48];
    UsbIface      ifs[USB_MAX_DEVICES][USB_DEV_IFACES];
    uint8_t       nifs[USB_MAX_DEVICES];
    int           n = 0;
    for (int k = 0; k < USB_MAX_DEVICES; k++) {
        if (!s_devs[k].dev) continue;
        infos[n] = s_devs[k].info;
        infos[n].product[sizeof(infos[n].product) - 1] = 0;
        addrs[n] = s_devs[k].addr;
        ports[n] = s_devs[k].port;
        waits[n] = false;
        nifs[n]  = s_devs[k].nifs <= USB_DEV_IFACES ? s_devs[k].nifs : 0;
        memcpy(ifs[n], s_devs[k].ifs, sizeof(ifs[n]));
        drivers[n][0] = 0;
        portENTER_CRITICAL(&s_reg_mux);
        for (int i = 0; i < s_ndrv; i++) {
            if (!s_drv[i].probed || s_drv[i].dev != k) continue;
            if (s_drv[i].chan_wait) waits[n] = true;
            const size_t used = strlen(drivers[n]);
            snprintf(drivers[n] + used, sizeof(drivers[n]) - used, "%s%s", used ? "," : "", s_drv[i].d->name);
        }
        portEXIT_CRITICAL(&s_reg_mux);
        n++;
    }
    UsbOffDev off[USB_MAX_OFF];
    int noff = s_running ? s_noff : 0;
    if (noff < 0 || noff > USB_MAX_OFF) noff = 0;
    for (int k = 0; k < noff; k++) {
        off[k] = s_off[k];
        off[k].product[sizeof(off[k].product) - 1] = 0;
    }
    if (n == 0 && noff == 0) { lua_pushnil(L); return 1; }
    lua_newtable(L);
    if (n > 0) {
        lua_pushinteger(L, infos[0].vid);             lua_setfield(L, -2, "vid");
        lua_pushinteger(L, infos[0].pid);             lua_setfield(L, -2, "pid");
        lua_pushstring(L, infos[0].product);          lua_setfield(L, -2, "product");
        lua_pushstring(L, kind_name(infos[0].kind));  lua_setfield(L, -2, "kind");
        lua_pushboolean(L, usb_registry_probed("kbd")); lua_setfield(L, -2, "kbd");
        lua_pushboolean(L, usb_fs_mounted());         lua_setfield(L, -2, "msc");
        lua_pushnumber(L, usbmsc_capacity_mb());      lua_setfield(L, -2, "msc_mb");
        lua_pushinteger(L, infos[0].rate);            lua_setfield(L, -2, "rate");
        lua_pushinteger(L, infos[0].bits);            lua_setfield(L, -2, "bits");
        lua_pushboolean(L, usb_audio_active());       lua_setfield(L, -2, "streaming");
    }
    lua_newtable(L);
    for (int k = 0; k < noff; k++) {
        lua_newtable(L);
        lua_pushinteger(L, off[k].vid);     lua_setfield(L, -2, "vid");
        lua_pushinteger(L, off[k].pid);     lua_setfield(L, -2, "pid");
        lua_pushstring(L, off[k].product);  lua_setfield(L, -2, "product");
        lua_pushinteger(L, off[k].port);    lua_setfield(L, -2, "port");
        lua_rawseti(L, -2, k + 1);
    }
    lua_setfield(L, -2, "off");
    lua_newtable(L);
    lua_pushinteger(L, s_chan_total);   lua_setfield(L, -2, "total");
    lua_pushinteger(L, s_chan_in_use);  lua_setfield(L, -2, "in_use");
    lua_setfield(L, -2, "channels");
    lua_newtable(L);
    for (int k = 0; k < n; k++) {
        lua_newtable(L);
        lua_pushinteger(L, addrs[k]);                lua_setfield(L, -2, "addr");
        lua_pushinteger(L, infos[k].vid);            lua_setfield(L, -2, "vid");
        lua_pushinteger(L, infos[k].pid);            lua_setfield(L, -2, "pid");
        lua_pushstring(L, infos[k].product);         lua_setfield(L, -2, "product");
        lua_pushstring(L, kind_name(infos[k].kind)); lua_setfield(L, -2, "kind");
        lua_pushinteger(L, infos[k].rate);           lua_setfield(L, -2, "rate");
        lua_pushinteger(L, infos[k].bits);           lua_setfield(L, -2, "bits");
        lua_pushstring(L, drivers[k]);               lua_setfield(L, -2, "drivers");
        lua_pushinteger(L, ports[k]);                lua_setfield(L, -2, "port");
        lua_pushboolean(L, waits[k]);                lua_setfield(L, -2, "waiting");
        lua_newtable(L);
        for (int j = 0; j < nifs[k]; j++) {
            lua_newtable(L);
            lua_pushinteger(L, ifs[k][j].num);        lua_setfield(L, -2, "num");
            lua_pushinteger(L, ifs[k][j].cls);        lua_setfield(L, -2, "cls");
            lua_pushinteger(L, ifs[k][j].sub);        lua_setfield(L, -2, "sub");
            lua_pushinteger(L, ifs[k][j].proto);      lua_setfield(L, -2, "proto");
            lua_pushinteger(L, ifs[k][j].usage_page); lua_setfield(L, -2, "usage_page");
            lua_pushinteger(L, ifs[k][j].usage);      lua_setfield(L, -2, "usage");
            lua_rawseti(L, -2, j + 1);
        }
        lua_setfield(L, -2, "ifaces");
        lua_rawseti(L, -2, k + 1);
    }
    lua_setfield(L, -2, "devices");
    return 1;
}

void usb_manager_register_lua(lua_State* L) {
    // Boot self-heal: a reset while host mode was active leaves the RTC PHY
    // select on OTG (USB serial dead). Guard so re-registration after an ELF
    // Lua re-init doesn't stomp an active session.
    if (!s_running) restore_serial_jtag_phy();

    lua_register(L, "_usb_start",   [](lua_State* L) -> int { lua_pushboolean(L, usb_manager_start());   return 1; });
    lua_register(L, "_usb_stop",    [](lua_State* L) -> int { usb_manager_stop();                        return 0; });
    lua_register(L, "_usb_running", [](lua_State* L) -> int { lua_pushboolean(L, usb_manager_running()); return 1; });

    lua_register(L, "_usb_device", lua_usb_device);

    // _usb_rescan() -> bool: after a driver was installed, has the usb task
    // load it for the devices that are attached (rescan_device). False when
    // host mode is off.
    lua_register(L, "_usb_rescan", [](lua_State* L) -> int {
        if (s_running) s_rescan_req = true;
        lua_pushboolean(L, s_running);
        return 1;
    });

    // _usb_port_off(addr) -> true | nil, err: has the usb task switch off the
    // hub port the device at addr is on (port_off). The device goes as on an
    // unplug, is listed in _usb_device().off, and comes back when it is
    // plugged in again or host mode starts again, unless USB_OFF_FILE lists
    // it: such a device is refused whenever it enumerates behind a hub
    // (kept_filter). Refused: host mode off, a switch-off still waiting,
    // no device at addr, a device on the board's own port.
    lua_register(L, "_usb_port_off", [](lua_State* L) -> int {
        const lua_Integer addr = luaL_checkinteger(L, 1);
        const char* why = NULL;
        if (!s_running) {
            why = "host mode is off";
        } else if (s_off_req >= 0) {
            why = "a switch-off is still waiting";
        } else {
            const UsbDev* ud = NULL;
            for (int k = 0; k < USB_MAX_DEVICES; k++)
                if (s_devs[k].dev && !s_devs[k].gone && s_devs[k].addr == addr) ud = &s_devs[k];
            if (!ud)                why = "no device at that address";
            else if (ud->port == 0) why = "the device is on the board's own port";
        }
        if (why) {
            lua_pushnil(L);
            lua_pushstring(L, why);
            return 2;
        }
        s_off_req = (int)addr;
        if (s_client) usb_host_client_unblock(s_client);   // wake the usb_task now
        lua_pushboolean(L, 1);
        return 1;
    });

    lua_register(L, "_usb_audio_get", [](lua_State* L) -> int { lua_pushboolean(L, usb_audio_pref_get()); return 1; });
    lua_register(L, "_usb_audio_set", [](lua_State* L) -> int {
        usb_audio_pref_set(lua_toboolean(L, 1));
        if (s_prefs_save) s_prefs_save();
        lua_pushboolean(L, usb_audio_pref_get());
        return 1;
    });
    lua_register(L, "_usb_speaker_get", [](lua_State* L) -> int { lua_pushboolean(L, usb_speaker_pref_get()); return 1; });
    lua_register(L, "_usb_speaker_set", [](lua_State* L) -> int {
        usb_speaker_pref_set(lua_toboolean(L, 1));
        if (s_prefs_save) s_prefs_save();
        lua_pushboolean(L, usb_speaker_pref_get());
        return 1;
    });

    // One log line per call, nil when drained.
    lua_register(L, "_usb_poll", [](lua_State* L) -> int {
        char line[ULOG_LINE_LEN];
        if (ulog_pop(line)) lua_pushstring(L, line);
        else                lua_pushnil(L);
        return 1;
    });

    // Registry snapshot for the Drivers UI: array of {name, builtin, active,
    // running [, status]}, plus the driver pool's free bytes. Everything a
    // dynamic slot needs is COPIED under the registry mux — after it, the
    // module could unload at any moment, so no dynamic pointers escape
    // (status() is only invoked for built-ins, which never unload).
    // NOTE: lua_register is a MACRO — commas inside this lambda must all sit
    // inside parentheses or they split the macro arguments (braces don't
    // protect). Hence the one-per-line member declarations.
    lua_register(L, "_usb_drivers", [](lua_State* L) -> int {
        struct Snap {
            char name[24];
            bool builtin;
            bool probed;
            bool running;
            const UsbDriverDesc* d;   // built-ins only (safe to call later)
        } snap[USB_MAX_DRIVERS];
        portENTER_CRITICAL(&s_reg_mux);
        int n = s_ndrv;
        for (int i = 0; i < n; i++) {
            strncpy(snap[i].name, s_drv[i].d->name, sizeof(snap[i].name) - 1);
            snap[i].name[sizeof(snap[i].name) - 1] = 0;
            snap[i].builtin = s_drv[i].builtin;
            snap[i].probed  = s_drv[i].probed;
            snap[i].running = s_drv[i].running;
            snap[i].d       = s_drv[i].builtin ? s_drv[i].d : NULL;
        }
        portEXIT_CRITICAL(&s_reg_mux);
        lua_newtable(L);
        for (int i = 0; i < n; i++) {
            lua_newtable(L);
            lua_pushstring(L, snap[i].name);     lua_setfield(L, -2, "name");
            lua_pushboolean(L, snap[i].builtin); lua_setfield(L, -2, "builtin");
            lua_pushboolean(L, snap[i].probed);  lua_setfield(L, -2, "active");
            lua_pushboolean(L, snap[i].running); lua_setfield(L, -2, "running");
            if (snap[i].d && snap[i].d->status) {
                char st[24];
                snap[i].d->status(st, sizeof(st));
                lua_pushstring(L, st);
                lua_setfield(L, -2, "status");
            }
            lua_rawseti(L, -2, i + 1);
        }
        lua_pushnumber(L, (lua_Number)usb_pool_free_bytes());
        return 2;
    });

    // Latest published blob from a named dynamic driver: blob, seq — or nil.
    // (The gamepad setup app's learning feed.) Copied under the mux; commas
    // inside this lambda must stay inside parentheses (lua_register macro).
    lua_register(L, "_usb_drv_read", [](lua_State* L) -> int {
        const char* name = luaL_checkstring(L, 1);
        uint8_t buf[64];
        uint8_t len = 0;
        uint32_t seq = 0;
        bool found = false;
        portENTER_CRITICAL(&s_reg_mux);
        for (int i = 0; i < s_ndrv; i++) {
            if (strcmp(s_drv[i].d->name, name) == 0) {
                len = s_drv[i].pub_len;
                seq = s_drv[i].pub_seq;
                memcpy(buf, s_drv[i].pub, len);
                found = true;
                break;
            }
        }
        portEXIT_CRITICAL(&s_reg_mux);
        if (!found || seq == 0) { lua_pushnil(L); return 1; }
        lua_pushlstring(L, (const char*)buf, len);
        lua_pushinteger(L, (lua_Integer)seq);
        return 2;
    });

    // _usb_drv_write(name, blob) -> bool. Hands a blob (at most 256 bytes) to
    // the named dynamic driver, which reads it through api->command. The
    // latest blob is kept per name whether or not that driver is loaded; an
    // empty blob clears it. False: host mode is off, the blob or the name is
    // too long, or four names already hold a blob.
    lua_register(L, "_usb_drv_write", [](lua_State* L) -> int {
        const char* name = luaL_checkstring(L, 1);
        size_t len = 0;
        const char* blob = luaL_checklstring(L, 2, &len);
        lua_pushboolean(L, s_running && drv_cmd_write(name, (const uint8_t*)blob, len));
        return 1;
    });
}
