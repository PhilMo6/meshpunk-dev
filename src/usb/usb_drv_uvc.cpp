// USB class driver: UVC cameras (webcams). Built-in, T-Display P4 builds.
//
// The UVC protocol side (descriptor parsing, format negotiation, isochronous
// and bulk payload reassembly into frames) is Espressif's usb_host_uvc
// component, version 2.5.2, a managed component of the P4 project. It
// registers its own client with the USB host library and runs one task,
// "USB-UVC". This file fits it into the host core: the registry entry
// (probe/want/start/stop), the flash-guard hooks, and the frame source the
// rest of the firmware reads (../usb_cam.h).
//
// Contexts:
//  - probe/start/stop/busy/park/resume run in usb_task. No control request
//    is issued from usb_task: the component waits for an EP0 completion on a
//    semaphore, and EP0 completions are dispatched by
//    usb_host_lib_handle_events, which only usb_task calls. start() installs
//    the component and reads the cached configuration descriptor. stop()
//    closes an open stream from a helper task and pumps (api->pump) until
//    that task is done. park()/resume() use the component's pause/unpause
//    (esp_private/uvc_stream.h), which issue no control request.
//  - usbcam_open/read/close run in the caller's task.
//  - frame_cb and stream_cb run in the "USB-UVC" task.
//
// s_mux serializes stream open/close and the frame hand-over. usb_task
// never blocks on it without pumping.
//
// Frames: three buffers per stream in PSRAM (sizes: usb_cam.h, usbcam_open).
// The newest complete frame is kept until usbcam_read copies it out or the
// next one replaces it. usbcam_read copies under s_mux, so a stream that
// closes because the camera was unplugged never frees a buffer a consumer
// is reading.

#include <sdkconfig.h>

#if CONFIG_IDF_TARGET_ESP32P4

#include "usb_core_int.h"
#include "../usb_cam.h"

#include <Arduino.h>
#include <esp_heap_caps.h>
#include <usb/uvc_host.h>
#include <esp_private/uvc_stream.h>     // uvc_host_stream_pause / _unpause
#include <esp_private/uvc_esp_video.h>  // uvc_host_buf_info_get

#define ulog usbcore_log

#define UVC_SC_VIDEOSTREAMING 0x02  // bInterfaceSubClass of a streaming interface
#define UVC_FRAME_BUFFERS     3
#define UVC_URBS              3
#define UVC_OPEN_TIMEOUT_MS   2000
#define UVC_PARK_DRAIN_MS     5     // in-flight URBs end within this after a pause:
                                    // 3 URBs of 4 packets, one packet per 125 us microframe

// ── State ────────────────────────────────────────────────────────────────────

static bool              s_give_up = false;   // start failed for the attached device
static volatile bool     s_ready   = false;   // component installed, mode list read
static uint8_t           s_addr    = 0;
static uint16_t          s_vid     = 0;
static uint16_t          s_pid     = 0;
static UsbCamMode*       s_modes   = NULL;    // PSRAM, s_nmodes entries
static int               s_nmodes  = 0;

static SemaphoreHandle_t     s_mux       = NULL;
static uvc_host_stream_hdl_t s_stream    = NULL;
static volatile bool         s_streaming = false;   // started, not closed, camera present
static volatile bool         s_gone      = false;   // the component reported the device gone
static volatile bool         s_parked    = false;
static volatile uint32_t     s_park_ms   = 0;
static UsbCamMode            s_mode;                 // the open stream's mode
static size_t                s_frame_max = 0;        // size of the open stream's frame buffers

static portMUX_TYPE          s_fmux   = portMUX_INITIALIZER_UNLOCKED;
static uvc_host_frame_t*     s_latest = NULL;        // newest complete frame, not yet read
static volatile bool         s_reading = false;      // usbcam_read holds a frame of the component's
static volatile bool         s_closing = false;      // stream_close_locked runs: no new read
static volatile uint32_t     s_seq       = 0;
static volatile uint32_t     s_overflow  = 0;
static volatile uint32_t     s_underflow = 0;
static volatile uint32_t     s_xfer_err  = 0;

static volatile bool         s_close_done = false;   // stop()'s helper task has finished

static const char* fmt_name(uint8_t f) {
    return f == USBCAM_FMT_YUY2 ? "YUY2" : "MJPEG";
}

// ── Component callbacks ("USB-UVC" task) ─────────────────────────────────────

static bool frame_cb(const uvc_host_frame_t* frame, void* ctx) {
    (void)ctx;
    uvc_host_frame_t* prev;
    portENTER_CRITICAL(&s_fmux);
    prev     = s_latest;
    s_latest = (uvc_host_frame_t*)frame;
    s_seq    = s_seq + 1;
    portEXIT_CRITICAL(&s_fmux);
    if (prev) uvc_host_frame_return(s_stream, prev);
    return false;                   // this frame stays here until grabbed or replaced
}

static void stream_cb(const uvc_host_stream_event_data_t* ev, void* ctx) {
    (void)ctx;
    switch (ev->type) {
        case UVC_HOST_DEVICE_DISCONNECTED:
            s_gone      = true;
            s_streaming = false;
            break;
        case UVC_HOST_TRANSFER_ERROR:         s_xfer_err  = s_xfer_err + 1;  break;
        case UVC_HOST_FRAME_BUFFER_OVERFLOW:  s_overflow  = s_overflow + 1;  break;
        case UVC_HOST_FRAME_BUFFER_UNDERFLOW: s_underflow = s_underflow + 1; break;
        default: break;
    }
}

// ── Stream open / close (caller's task, s_mux held) ──────────────────────────

static void stream_close_locked(const char* why) {
    if (!s_stream) return;
    s_streaming = false;
    s_parked    = false;
    // No new read from here on; one that holds a frame gives it back first
    // (a copy of one frame).
    uvc_host_frame_t* a;
    portENTER_CRITICAL(&s_fmux);
    s_closing = true;
    a = s_latest; s_latest = NULL;
    portEXIT_CRITICAL(&s_fmux);
    while (s_reading) vTaskDelay(pdMS_TO_TICKS(1));
    // Pauses, waits 100 ms for the URBs in flight, then sets alternate
    // setting 0 (or clears the bulk endpoint).
    esp_err_t err = uvc_host_stream_stop(s_stream);
    if (err != ESP_OK && !s_gone) ulog("uvc: stream stop: %s", esp_err_to_name(err));

    if (a) uvc_host_frame_return(s_stream, a);
    portENTER_CRITICAL(&s_fmux);
    a = s_latest; s_latest = NULL;      // a frame that completed before the stop
    portEXIT_CRITICAL(&s_fmux);
    if (a) uvc_host_frame_return(s_stream, a);

    err = uvc_host_stream_close(s_stream);
    if (err != ESP_OK) ulog("uvc: FAIL: stream close: %s", esp_err_to_name(err));
    ulog("uvc: stream closed (%s): %lu frames", why, (unsigned long)s_seq);
    if (s_overflow || s_underflow || s_xfer_err)
        ulog("uvc: %lu overflow, %lu underflow, %lu transfer errors",
             (unsigned long)s_overflow, (unsigned long)s_underflow, (unsigned long)s_xfer_err);
    portENTER_CRITICAL(&s_fmux);
    s_stream  = NULL;
    s_closing = false;
    portEXIT_CRITICAL(&s_fmux);
    s_frame_max = 0;
}

// ── Frame source (../usb_cam.h) ──────────────────────────────────────────────

bool usbcam_present(void) { return s_ready; }

int usbcam_modes(UsbCamMode* out, int max) {
    if (!out || max <= 0 || !s_mux) return 0;
    int n = 0;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    if (s_ready && s_modes) {
        n = s_nmodes < max ? s_nmodes : max;
        memcpy(out, s_modes, (size_t)n * sizeof(UsbCamMode));
    }
    xSemaphoreGive(s_mux);
    return n;
}

bool usbcam_open(const UsbCamMode* mode) {
    if (!mode || !s_mux) return false;
    bool ok = false;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    if (!s_ready) {
        ulog("uvc: open refused: no camera");
    } else if (s_stream) {
        ulog("uvc: open refused: a stream is open");
    } else {
        uvc_host_stream_config_t cfg = {};
        cfg.event_cb = stream_cb;
        cfg.frame_cb = frame_cb;
        cfg.user_ctx = NULL;
        cfg.usb.dev_addr         = s_addr;
        cfg.usb.vid              = s_vid;
        cfg.usb.pid              = s_pid;
        cfg.usb.uvc_stream_index = 0;
        cfg.vs_format.h_res  = mode->w;
        cfg.vs_format.v_res  = mode->h;
        cfg.vs_format.fps    = 0;       // the mode's default rate
        cfg.vs_format.format = mode->format == USBCAM_FMT_YUY2 ? UVC_VS_FORMAT_YUY2
                                                               : UVC_VS_FORMAT_MJPEG;
        cfg.advanced.number_of_frame_buffers = UVC_FRAME_BUFFERS;
        // 0 = the size the camera reports for the mode (dwMaxVideoFrameSize).
        cfg.advanced.frame_size              = mode->format == USBCAM_FMT_YUY2
                                                   ? 0 : (size_t)mode->w * mode->h / 2;
        cfg.advanced.frame_heap_caps         = MALLOC_CAP_SPIRAM;
        cfg.advanced.number_of_urbs          = UVC_URBS;
        cfg.advanced.urb_size                = 0;   // 4 packets
        cfg.advanced.user_frame_buffers      = NULL;

        s_gone = false;
        s_seq = 0; s_overflow = 0; s_underflow = 0; s_xfer_err = 0;
        uvc_host_stream_hdl_t h = NULL;
        esp_err_t err = uvc_host_stream_open(&cfg, pdMS_TO_TICKS(UVC_OPEN_TIMEOUT_MS), &h);
        if (err != ESP_OK) {
            ulog("uvc: FAIL: open %s %ux%u: %s", fmt_name(mode->format),
                 mode->w, mode->h, esp_err_to_name(err));
        } else {
            s_stream = h;
            s_mode   = *mode;
            s_frame_max = cfg.advanced.frame_size;
            if (s_frame_max == 0) {
                uvc_host_buf_info_t bi = {};
                if (uvc_host_buf_info_get(h, &bi) == ESP_OK) s_frame_max = bi.dwMaxVideoFrameSize;
            }
            err = uvc_host_stream_start(h);
            if (err != ESP_OK) {
                ulog("uvc: FAIL: start %s %ux%u: %s", fmt_name(mode->format),
                     mode->w, mode->h, esp_err_to_name(err));
                stream_close_locked("start failed");
            } else {
                s_streaming = true;
                ok = true;
                ulog("uvc: streaming %s %ux%u", fmt_name(mode->format), mode->w, mode->h);
            }
        }
    }
    xSemaphoreGive(s_mux);
    return ok;
}

size_t usbcam_frame_max(void) { return s_frame_max; }

uint32_t usbcam_dropped(void) { return s_overflow + s_underflow + s_xfer_err; }

// The frame is taken out of s_latest and copied without s_mux (usb_task's
// park must find s_mux free); s_reading keeps stream_close_locked from
// stopping the stream until the frame is back with the component.
bool usbcam_read(uint32_t timeout_ms, uint8_t* buf, size_t cap, UsbCamFrame* out) {
    if (!buf || !out || !s_mux) return false;
    const uint32_t t0 = millis();
    for (;;) {
        uvc_host_frame_t*     f  = NULL;
        uvc_host_stream_hdl_t st = NULL;
        uint32_t seq  = 0;
        bool     dead = false;
        portENTER_CRITICAL(&s_fmux);
        if (!s_stream || s_gone || s_closing) {
            dead = true;
        } else if (s_latest) {
            f  = s_latest;
            s_latest  = NULL;
            s_reading = true;
            st  = s_stream;
            seq = s_seq;
        }
        portEXIT_CRITICAL(&s_fmux);
        if (f) {
            const size_t len = f->data_len;
            const bool fits = len <= cap;
            if (fits) {
                memcpy(buf, f->data, len);
                out->data   = buf;
                out->len    = len;
                out->format = s_mode.format;
                out->w      = (uint16_t)f->vs_format.h_res;
                out->h      = (uint16_t)f->vs_format.v_res;
                out->seq    = seq;
            }
            uvc_host_frame_return(st, f);
            s_reading = false;
            if (!fits) ulog("uvc: FAIL: a frame of %u bytes for a %u-byte buffer", (unsigned)len, (unsigned)cap);
            return fits;
        }
        if (dead) return false;
        if (millis() - t0 >= timeout_ms) return false;
        vTaskDelay(pdMS_TO_TICKS(5));
    }
}

void usbcam_close(void) {
    if (!s_mux) return;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    stream_close_locked("closed");
    xSemaphoreGive(s_mux);
}

// ── Registry hooks (usb_task) ────────────────────────────────────────────────

static bool uvc_probe(const UsbHostApi* api) {
    s_give_up = false;
    s_ready   = false;
    s_addr = 0; s_vid = 0; s_pid = 0;

    const usb_device_desc_t* dd  = (const usb_device_desc_t*)api->device_desc();
    const usb_config_desc_t* cfg = (const usb_config_desc_t*)api->config_desc();
    if (!dd || !cfg) return false;

    bool streaming_if = false;
    const usb_standard_desc_t* d = (const usb_standard_desc_t*)cfg;
    int offset = 0;
    while ((d = usb_parse_next_descriptor(d, cfg->wTotalLength, &offset)) != NULL) {
        if (d->bDescriptorType != USB_B_DESCRIPTOR_TYPE_INTERFACE) continue;
        const usb_intf_desc_t* i = (const usb_intf_desc_t*)d;
        if (i->bInterfaceClass == USB_CLASS_VIDEO && i->bInterfaceSubClass == UVC_SC_VIDEOSTREAMING) {
            streaming_if = true;
            break;
        }
    }
    if (!streaming_if) return false;

    usb_device_info_t info;
    if (usb_host_device_info(usbcore_dev(), &info) != ESP_OK) {
        api->log("uvc: FAIL: device info");
        return false;
    }
    s_addr = info.dev_addr;
    s_vid  = dd->idVendor;
    s_pid  = dd->idProduct;
    api->log(">>> Camera detected (UVC) - driver starting.");
    return true;
}

static bool uvc_want(void) { return !s_give_up; }

// One log line per format with the modes found, at most 90 characters each.
static void log_modes(const UsbHostApi* api, uint8_t format) {
    char line[92];
    int len = snprintf(line, sizeof(line), "uvc: %s", fmt_name(format));
    int listed = 0;
    for (int i = 0; i < s_nmodes; i++) {
        if (s_modes[i].format != format) continue;
        char item[24];
        const int il = snprintf(item, sizeof(item), " %ux%u@%u", s_modes[i].w, s_modes[i].h, s_modes[i].fps);
        if (len + il >= (int)sizeof(line)) {
            api->log("%s", line);
            len = snprintf(line, sizeof(line), "uvc: %s", fmt_name(format));
        }
        memcpy(line + len, item, (size_t)il + 1);
        len += il;
        listed++;
    }
    if (listed) api->log("%s", line);
}

static bool uvc_start(const UsbHostApi* api) {
    uvc_host_driver_config_t drv = {};
    drv.driver_task_stack_size = 6 * 1024;
    drv.driver_task_priority   = 5;
    drv.xCoreID                = 1;
    drv.create_background_task = true;
    drv.event_cb               = NULL;
    drv.user_ctx               = NULL;
    esp_err_t err = uvc_host_install(&drv);
    if (err != ESP_OK) {
        api->log("uvc: FAIL: driver install: %s", esp_err_to_name(err));
        s_give_up = true;
        return false;
    }

    // The camera's frame descriptors, read from the cached configuration
    // descriptor: the entry count first, then the entries.
    size_t count = 0;
    err = uvc_host_get_frame_list(s_addr, 0, NULL, &count);
    uvc_host_frame_info_t* list = NULL;
    if (err == ESP_OK && count > 0) {
        list = (uvc_host_frame_info_t*)heap_caps_malloc(count * sizeof(uvc_host_frame_info_t), MALLOC_CAP_SPIRAM);
        if (list) {
            size_t got = count;
            err = uvc_host_get_frame_list(s_addr, 0, reinterpret_cast<uvc_host_frame_info_t (*)[]>(list), &got);
            if (got < count) count = got;
        } else {
            err = ESP_ERR_NO_MEM;
        }
    }
    UsbCamMode* modes = NULL;
    int nmodes = 0;
    if (err == ESP_OK && list) {
        modes = (UsbCamMode*)heap_caps_malloc(count * sizeof(UsbCamMode), MALLOC_CAP_SPIRAM);
        if (modes) {
            for (size_t i = 0; i < count; i++) {
                uint8_t f = 0;
                if (list[i].format == UVC_VS_FORMAT_MJPEG)     f = USBCAM_FMT_MJPEG;
                else if (list[i].format == UVC_VS_FORMAT_YUY2) f = USBCAM_FMT_YUY2;
                else continue;
                modes[nmodes].format = f;
                modes[nmodes].w      = (uint16_t)list[i].h_res;
                modes[nmodes].h      = (uint16_t)list[i].v_res;
                const uint32_t iv    = list[i].default_interval;      // 100 ns units
                modes[nmodes].fps    = iv ? (uint16_t)((10000000u + iv / 2) / iv) : 0;
                nmodes++;
            }
        } else {
            err = ESP_ERR_NO_MEM;
        }
    }
    if (list) heap_caps_free(list);

    if (nmodes == 0) {
        api->log("uvc: FAIL: no MJPEG or YUY2 mode (frame list: %s, %u entries)",
                 esp_err_to_name(err), (unsigned)count);
        if (modes) heap_caps_free(modes);
        err = uvc_host_uninstall();
        if (err != ESP_OK) api->log("uvc: FAIL: driver uninstall: %s", esp_err_to_name(err));
        s_give_up = true;
        return false;
    }

    s_modes  = modes;
    s_nmodes = nmodes;
    api->log("uvc: VID %04X PID %04X addr %u, %d modes", s_vid, s_pid, s_addr, nmodes);
    log_modes(api, USBCAM_FMT_MJPEG);
    log_modes(api, USBCAM_FMT_YUY2);
    s_ready = true;
    return true;
}

// stop()'s helper: closes an open stream and frees the mode list.
static void close_task(void* arg) {
    (void)arg;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    stream_close_locked("driver stop");
    if (s_modes) { heap_caps_free(s_modes); s_modes = NULL; }
    s_nmodes = 0;
    xSemaphoreGive(s_mux);
    s_close_done = true;
    vTaskDelete(NULL);
}

static void uvc_stop(const UsbHostApi* api, bool dev_present) {
    (void)dev_present;
    s_ready = false;
    s_close_done = false;
    if (xTaskCreatePinnedToCore(close_task, "uvc_close", 4096, NULL, 4, NULL, 1) != pdPASS) {
        api->log("uvc: FAIL: close task not created");
    } else {
        while (!s_close_done) api->pump(10);
    }
    const esp_err_t err = uvc_host_uninstall();
    if (err != ESP_OK) api->log("uvc: FAIL: driver uninstall: %s", esp_err_to_name(err));
}

static int uvc_busy(void) {
    if (s_streaming && !s_parked) return 1;
    if (s_parked && (millis() - s_park_ms) < UVC_PARK_DRAIN_MS) return 1;
    return 0;
}

// A stream that is being opened or closed in another task at this moment
// (s_mux taken) is not paused.
static void uvc_park(void) {
    if (xSemaphoreTake(s_mux, 0) != pdTRUE) return;
    if (s_stream && s_streaming && !s_parked) {
        uvc_host_stream_pause(s_stream);
        s_parked  = true;
        s_park_ms = millis();
    }
    xSemaphoreGive(s_mux);
}

static void uvc_resume(void) {
    if (!s_parked) return;
    while (xSemaphoreTake(s_mux, 0) != pdTRUE) usbcore_api()->pump(5);
    if (s_parked) {
        s_parked = false;
        if (s_stream && s_streaming) {
            const esp_err_t err = uvc_host_stream_unpause(s_stream);
            if (err != ESP_OK) ulog("uvc: FAIL: resume after a flash write: %s", esp_err_to_name(err));
        }
    }
    xSemaphoreGive(s_mux);
}

static void uvc_status(char* out, uint32_t n) {
    if (s_streaming) snprintf(out, n, "%s %ux%u", fmt_name(s_mode.format), s_mode.w, s_mode.h);
    else             snprintf(out, n, "camera");
}

static const UsbDriverDesc s_uvc_desc = {
    USB_DRIVER_ABI_VERSION,
    "uvc",
    &uvc_probe,
    &uvc_want,
    &uvc_start,
    &uvc_stop,
    &uvc_busy,
    &uvc_park,
    &uvc_resume,
    NULL,           // tick
    &uvc_status,
};

const UsbDriverDesc* usbuvc_desc(void) {
    if (!s_mux) s_mux = xSemaphoreCreateMutex();
    return &s_uvc_desc;
}

#endif // CONFIG_IDF_TARGET_ESP32P4
