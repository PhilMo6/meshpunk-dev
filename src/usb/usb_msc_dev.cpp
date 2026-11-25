// USB drive mode — expose the SD card to a PC as a Mass Storage device.
//
// DEVICE-mode counterpart of the host stack in usb_core.cpp: the OTG port
// enumerates as a thumb drive whose sectors are the SD card's. The PC owns
// the FAT volume for the whole session; two filesystems must never write one
// FAT volume concurrently, so a session holds three locks at once:
//   1. sd_mounted = false — every firmware FS path (Lua _fs_*, io.open,
//      meshpunk_open, the _list_dir_sd helpers) already treats an unmounted
//      card as absent; the card itself stays mounted (storage/sd_dev.h) so
//      the sector access keeps working.
//   2. mesh_task_paused = true — punkmesh persists contacts/messages/
//      channels to SD from the mesh task; parking the dispatcher stops
//      those writes at the source (and frees the shared SPI bus).
//      tdeck_link.cpp writes the same flag for GameBoy link sessions; the
//      two writers are mutually exclusive (see meshpunk_sync.h).
//   3. emoji_font_reload(true) — the extended emoji set can hold an SD file
//      open across sessions; close-only release before the PC takes over.
//
// Two transports, one per USB stack:
//   - The S3 boards' Arduino 2 builds (ESP-IDF 4.4): the Arduino USB/USBMSC
//     classes on the full-speed OTG port; sectors move through
//     sd_dev_read_raw/sd_dev_write_raw. This TinyUSB has no device-stack
//     uninstall (tud_disconnect only, no tud_deinit): USB.begin() runs once
//     per boot and later sessions reconnect the resident stack, so after
//     drive mode has run the OTG controller can't be handed to the host
//     library — usb_manager_start() refuses until reboot
//     (usbdrive_used_this_boot).
//   - The ESP-IDF 5 builds: esp_tinyusb (p4/libraries/esp_tinyusb), which
//     uninstalls at session end, so host mode may follow without a reboot.
//     On the T-Display P4 (the OTG high-speed port, USB-C USB1) its MSC class
//     moves the sectors itself through the SDMMC card handle
//     (sd_dev_native_handle). On the S3 boards (the full-speed OTG port) it
//     serves the MESHPUNK application medium, whose reads and writes are
//     sd_dev_read_raw/sd_dev_write_raw as on the Arduino 2 builds.
// On the S3 boards the OTG peripheral owns the USB pads while a session
// runs, so Serial-JTAG (SLog, link cable, flashing) is dead — identical to
// host mode; HWCDC writes drop non-blocking when the pins are gone, so SLog
// is safe to call throughout. The P4's console is the CH343 UART, so SLog
// stays up there.
//
// Watchdog: the Tools/"USB Drive" app pings while it is alive; usbdrive_tick
// (called from loop()) force-stops a session ~3s after pings stop, so no
// teardown path (home chord, app crash) can leave the card latched to a PC
// with the mesh paused.

#include "usb_manager.h"
#include "usb_core_int.h"          // restore_serial_jtag_phy()
#include "meshpunk_sync.h"         // SLog, sd_spi_take/SPI lock, mesh_task_paused
#include "emoji_font.h"            // emoji_font_reload(close_only)
#include "mesh_store.h"            // mstore::wear_flush_all

#include <Arduino.h>
#include "../storage/sd_dev.h"

#include "sdkconfig.h"
#include <esp_idf_version.h>
#if CONFIG_TINYUSB_MSC_ENABLED

#if ESP_IDF_VERSION_MAJOR < 5
#include "USB.h"
#include "USBMSC.h"
#include "esp32-hal-tinyusb.h"     // tud_connect/tud_disconnect/tud_mounted
                                   // (public core header; orders tusb.h +
                                   // tusb_option.h + tusb_config.h correctly)
#include <soc/usb_serial_jtag_struct.h>
#include <soc/rtc_cntl_struct.h>
#else
#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "tinyusb_msc.h"
#include "tusb.h"                  // tud_mounted
#if CONFIG_IDF_TARGET_ESP32P4
#include "sdmmc_cmd.h"             // sdmmc_card_t
#else
#include "../boards/board_pins.h"  // MESHPUNK_BOARD_LABEL (the drive's name)
#endif
#endif

extern bool sd_mounted;            // main.cpp
extern bool meshpunk_sd_mount();   // main.cpp: boot/remount probe
void sd_spi_release();             // main.cpp (take is inline in meshpunk_sync.h)

static volatile bool     s_active     = false;
static volatile bool     s_ejected    = false;
static volatile uint32_t s_reads      = 0;       // sectors
static volatile uint32_t s_writes     = 0;       // sectors
static volatile uint64_t s_bytes      = 0;
static volatile uint32_t s_last_ping  = 0;
static const char*       s_fail       = "";

#define USBDRIVE_PING_TIMEOUT_MS 3000

#if ESP_IDF_VERSION_MAJOR < 5
// ── Transport: Arduino USB/USBMSC (the S3 boards' Arduino 2 builds) ────────

static USBMSC s_msc;
static bool   s_used_boot = false;   // OTG device stack resident

// ── MSC callbacks (TinyUSB device task context) ─────────────────────────────
// The core hands sector-aligned bursts (CONFIG_TINYUSB_MSC_BUFSIZE = 4096 →
// 8 sectors); anything unaligned is refused rather than guessed at. SD access
// shares the TFT/radio SPI bus — same take/release pair as every SD user.

static int32_t on_msc_read(uint32_t lba, uint32_t offset, void* buffer, uint32_t bufsize) {
    if (!s_active || offset != 0 || (bufsize % 512) != 0) return -1;
    uint8_t* p = (uint8_t*)buffer;
    uint32_t sectors = bufsize / 512;
    sd_spi_take();
    for (uint32_t i = 0; i < sectors; i++) {
        if (!sd_dev_read_raw(p + i * 512, lba + i)) { sd_spi_release(); return -1; }
    }
    sd_spi_release();
    s_reads += sectors;
    s_bytes += bufsize;
    return (int32_t)bufsize;
}

static int32_t on_msc_write(uint32_t lba, uint32_t offset, uint8_t* buffer, uint32_t bufsize) {
    if (!s_active || offset != 0 || (bufsize % 512) != 0) return -1;
    uint32_t sectors = bufsize / 512;
    sd_spi_take();
    for (uint32_t i = 0; i < sectors; i++) {
        if (!sd_dev_write_raw(buffer + i * 512, lba + i)) { sd_spi_release(); return -1; }
    }
    sd_spi_release();
    s_writes += sectors;
    s_bytes += bufsize;
    return (int32_t)bufsize;
}

static bool on_msc_start_stop(uint8_t power_condition, bool start, bool load_eject) {
    (void)power_condition;
    if (load_eject && !start) s_ejected = true;   // PC-side "safely remove"
    return true;
}

// ── PHY claim (mirror of restore_serial_jtag_phy in usb_core.cpp) ───────────
// Re-entry path only: USB.begin()'s HAL does this itself on first start. Same
// hand-inlined register pokes, opposite direction — hand the pads to the OTG
// PHY (RTC-domain, survives warm reset).
static void claim_otg_phy() {
    USB_SERIAL_JTAG.conf0.usb_pad_enable = 0;
    RTCCNTL.usb_conf.sw_hw_usb_phy_sel = 1;
    RTCCNTL.usb_conf.sw_usb_phy_sel    = 1;
}

static bool transport_start(uint32_t sectors, uint16_t secsize) {
    if (!s_used_boot) {
        s_msc.vendorID("MeshPnk");
        s_msc.productID("T-Deck SD");
        s_msc.productRevision("1.0");
        s_msc.onRead(on_msc_read);
        s_msc.onWrite(on_msc_write);
        s_msc.onStartStop(on_msc_start_stop);
        s_msc.mediaPresent(true);
        s_msc.begin(sectors, secsize);
        USB.begin();                            // HAL muxes the pads to OTG
        s_used_boot = true;
    } else {
        claim_otg_phy();
        tud_connect();
    }
    return true;
}

static void transport_stop(void) {
    tud_disconnect();
    restore_serial_jtag_phy();                  // pads back to Serial-JTAG
}

static bool transport_connected(void) { return tud_mounted(); }
static bool transport_latched(void)   { return s_used_boot; }
static const char* const k_start_note = " (USB serial off until stop)";

#else
// ── Transport: esp_tinyusb MSC (the ESP-IDF 5 builds) ──────────────────────
// auto_mount_off keeps the component from mounting its own FAT view of the
// card when the PC disconnects: the firmware remounts the card at session
// end.

static tinyusb_msc_storage_handle_t s_storage = NULL;

#if CONFIG_IDF_TARGET_ESP32P4
// The component moves the sectors itself through the SDMMC card handle, so
// the read/write counters above stay at zero on this board.
static esp_err_t transport_new_storage(uint32_t sectors, uint16_t secsize) {
    (void)sectors; (void)secsize;               // the component reads the card's geometry
    tinyusb_msc_storage_config_t scfg = {};
    scfg.medium.card = (sdmmc_card_t*)sd_dev_native_handle();
    scfg.mount_point = TINYUSB_MSC_STORAGE_MOUNT_USB;
    return tinyusb_msc_new_storage_sdmmc(&scfg, &s_storage);
}
static const char* const k_new_storage_call = "tinyusb_msc_new_storage_sdmmc";
#else
// S3 boards: the application medium (p4/libraries/esp_tinyusb/MESHPUNK.md).
// The TinyUSB task calls these with sector-aligned bursts
// (CONFIG_TINYUSB_MSC_BUFSIZE = 4096 → up to 8 sectors); anything unaligned
// is refused rather than guessed at. SD access shares the SPI bus — same
// take/release pair as every SD user.
static esp_err_t app_read(uint32_t lba, uint32_t offset, size_t size, void* dest) {
    if (!s_active || offset != 0 || (size % 512) != 0) return ESP_ERR_INVALID_ARG;
    uint8_t* p = (uint8_t*)dest;
    uint32_t sectors = size / 512;
    sd_spi_take();
    for (uint32_t i = 0; i < sectors; i++) {
        if (!sd_dev_read_raw(p + i * 512, lba + i)) { sd_spi_release(); return ESP_FAIL; }
    }
    sd_spi_release();
    s_reads += sectors;
    s_bytes += size;
    return ESP_OK;
}

static esp_err_t app_write(uint32_t lba, uint32_t offset, size_t size, const void* src) {
    if (!s_active || offset != 0 || (size % 512) != 0) return ESP_ERR_INVALID_ARG;
    const uint8_t* p = (const uint8_t*)src;
    uint32_t sectors = size / 512;
    sd_spi_take();
    for (uint32_t i = 0; i < sectors; i++) {
        if (!sd_dev_write_raw(p + i * 512, lba + i)) { sd_spi_release(); return ESP_FAIL; }
    }
    sd_spi_release();
    s_writes += sectors;
    s_bytes += size;
    return ESP_OK;
}

static void app_eject(void) { s_ejected = true; }   // PC-side "safely remove"

static esp_err_t transport_new_storage(uint32_t sectors, uint16_t secsize) {
    tinyusb_msc_app_medium_t app = {};
    app.sector_count = sectors;
    app.sector_size  = secsize;
    app.read         = app_read;
    app.write        = app_write;
    app.on_eject     = app_eject;
    app.vendor_id    = "MeshPnk";
    app.product_id   = MESHPUNK_BOARD_LABEL " SD";
    app.product_rev  = "1.0";
    tinyusb_msc_storage_config_t scfg = {};
    scfg.mount_point = TINYUSB_MSC_STORAGE_MOUNT_USB;
    return tinyusb_msc_new_storage_app(&scfg, &app, &s_storage);
}
static const char* const k_new_storage_call = "tinyusb_msc_new_storage_app";
#endif

static bool transport_start(uint32_t sectors, uint16_t secsize) {
#if CONFIG_IDF_TARGET_ESP32P4
    if (!sd_dev_native_handle()) { s_fail = "no card handle"; return false; }
#endif
    // On the S3 the install moves the shared PHY from Serial-JTAG to the OTG
    // controller; every failure below hands it back.
    tinyusb_config_t cfg = TINYUSB_DEFAULT_CONFIG();   // the chip's default port, default descriptors
    esp_err_t err = tinyusb_driver_install(&cfg);
    if (err != ESP_OK) {
        SLog.printf("[usbdrive] FAIL: tinyusb_driver_install: %s\n", esp_err_to_name(err));
#if CONFIG_IDF_TARGET_ESP32S3
        restore_serial_jtag_phy();
#endif
        s_fail = "device stack install failed";
        return false;
    }
    tinyusb_msc_driver_config_t dcfg = {};
    dcfg.user_flags.auto_mount_off = 1;
    err = tinyusb_msc_install_driver(&dcfg);
    if (err != ESP_OK) {
        SLog.printf("[usbdrive] FAIL: tinyusb_msc_install_driver: %s\n", esp_err_to_name(err));
        tinyusb_driver_uninstall();
#if CONFIG_IDF_TARGET_ESP32S3
        restore_serial_jtag_phy();
#endif
        s_fail = "MSC class install failed";
        return false;
    }
    err = transport_new_storage(sectors, secsize);
    if (err != ESP_OK) {
        SLog.printf("[usbdrive] FAIL: %s: %s\n", k_new_storage_call, esp_err_to_name(err));
        s_storage = NULL;
        tinyusb_msc_uninstall_driver();
        tinyusb_driver_uninstall();
#if CONFIG_IDF_TARGET_ESP32S3
        restore_serial_jtag_phy();
#endif
        s_fail = "card storage create failed";
        return false;
    }
    return true;
}

static void transport_stop(void) {
    if (s_storage) {
        tinyusb_msc_delete_storage(s_storage);
        s_storage = NULL;
    }
    tinyusb_msc_uninstall_driver();
    tinyusb_driver_uninstall();
#if CONFIG_IDF_TARGET_ESP32S3
    restore_serial_jtag_phy();                  // pads back to Serial-JTAG
#endif
}

static bool transport_connected(void) { return tud_mounted(); }
static bool transport_latched(void)   { return false; }
#if CONFIG_IDF_TARGET_ESP32S3
static const char* const k_start_note = " (USB serial off until stop)";
#else
static const char* const k_start_note = "";
#endif

#endif

// ── Session lifecycle (Lua-binding context, Core 0) ─────────────────────────

bool usbdrive_start(void) {
    if (s_active) return true;
    if (usb_manager_running()) { s_fail = "USB host mode is running"; return false; }
    if (!sd_mounted)           { s_fail = "no SD card";               return false; }

    uint32_t sectors = 0;
    uint16_t secsize = 0;
    sd_spi_take();
    sectors = sd_dev_num_sectors();
    secsize = (uint16_t)sd_dev_sector_size();
    sd_spi_release();
    if (!sectors || !secsize) { s_fail = "card geometry read failed"; return false; }

    SLog.printf("[usbdrive] start: %lu sectors x %u%s\n",
                (unsigned long)sectors, (unsigned)secsize, k_start_note);

    // Order matters: stop the SD writers before hiding the card, hide the
    // card before the PC can touch it.
    emoji_font_reload(true);                    // close-only: drop the SD blob handle
    mesh_task_paused = true;
    vTaskDelay(pdMS_TO_TICKS(100));             // let an in-flight dispatcher pass finish
    mstore::wear_flush_all();                   // messages waiting in RAM reach the card
    sd_mounted = false;

    s_ejected = false;
    s_reads = 0;
    s_writes = 0;
    s_bytes = 0;
    s_fail  = "";
    s_last_ping = millis();
    s_active = true;

    if (!transport_start(sectors, secsize)) {   // the card goes back to the firmware
        s_active = false;
        sd_mounted = true;
        mesh_task_paused = false;
        SLog.printf("[usbdrive] start FAILED: %s\n", s_fail);
        return false;
    }
    return true;
}

void usbdrive_stop(void) {
    if (!s_active) return;
    s_active = false;                           // callbacks refuse from here on

    transport_stop();

    // Remount: drop every FAT structure the PC's writes invalidated.
    sd_spi_take();
    sd_dev_unmount();
    sd_spi_release();
    meshpunk_sd_mount();

    mesh_task_paused = false;
    SLog.printf("[usbdrive] stop: %lu reads / %lu writes, remount %s\n",
                (unsigned long)s_reads, (unsigned long)s_writes,
                sd_mounted ? "ok" : "FAILED");
}

bool usbdrive_active(void)         { return s_active; }
bool usbdrive_used_this_boot(void) { return transport_latched(); }
void usbdrive_ping(void)           { s_last_ping = millis(); }

void usbdrive_tick(void) {
    if (s_active && millis() - s_last_ping > USBDRIVE_PING_TIMEOUT_MS) {
        SLog.println("[usbdrive] watchdog: app stopped pinging - forcing stop");
        usbdrive_stop();
    }
}

void usbdrive_status(UsbDriveStatus* out) {
    out->active       = s_active;
    out->connected    = s_active && transport_connected();
    out->ejected      = s_ejected;
    out->host_latched = transport_latched();
    out->reads        = s_reads;
    out->writes       = s_writes;
    out->bytes        = s_bytes;
    out->fail         = s_fail;
}

#else  // !CONFIG_TINYUSB_MSC_ENABLED

bool usbdrive_start(void)          { return false; }
void usbdrive_stop(void)           {}
bool usbdrive_active(void)         { return false; }
bool usbdrive_used_this_boot(void) { return false; }
void usbdrive_ping(void)           {}
void usbdrive_tick(void)           {}
void usbdrive_status(UsbDriveStatus* out) {
    *out = UsbDriveStatus{};
    out->fail = "MSC not built in";
}

#endif  // CONFIG_TINYUSB_MSC_ENABLED
