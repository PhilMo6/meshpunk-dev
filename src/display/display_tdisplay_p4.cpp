// display_tdisplay_p4.cpp — LilyGo T-Display P4 display backend (contract:
// display_dev.h).
//
// One panel per version of the board (tdp4_panel(), the board layer's panel
// check), both portrait-native over MIPI-DSI (2 lanes, 1000 Mbps) with a DPI
// video stream (60 MHz pixel clock) out of one RGB565 frame buffer in PSRAM
// that the DSI peripheral scans continuously.
//
// AMOLED version: RM69A10, 568x1232. Bring-up sequence (rung 2 of the
// ladder, p4/main/rung2_display.c — the wadamesh variants/tdisplay_p4
// order, hardware-tested on this board; the PHY voltage is LilyGo's): DSI PHY
// LDO channel 3 at 2500 mV, panel reset through the expander with
// 200 ms phases, DSI bus + DBI command channel, the DPI panel with a
// blanked frame buffer streaming BEFORE the init commands, LilyGo's vendor
// init table (it parks brightness at 0), then brightness through DCS 0x51.
//
// TFT version: HI8561 IPS, 540x1168. Bring-up sequence of LilyGo's
// lilygo_device_driver (t_display_p4 InitPower, InitScreen) and
// cpp_bus_driver (Hi8561::Init, HardwareMipi): DSI PHY LDO channel 3 at
// 2500 mV, panel reset LOW 10 ms then 120 ms, DSI bus + DBI command channel
// + DPI panel, the panel id read over DBI, LilyGo's init table, THEN the
// stream starts. Brightness = PWM on the PT4103 backlight converter's EN
// pin (GPIO51).
//
// Geometry (plan D3, D4): the UI renders at a logical native landscape of
// half the panel in each axis, 616x284 on the AMOLED and 584x270 on the TFT
// (the two swapped in the portrait orientations); each logical pixel is a
// 2x2 panel block, which fills the panel exactly. Native landscape <-> panel
// is tdp4_ui_to_panel() (tdisplay_p4_board.h); the user orientation (quarter
// turns from native landscape, display_dev.h) is applied on top. The flush
// path does the rotation and the doubling in software, writing the frame
// buffer panel-row by panel-row, then writes the touched rows back from
// cache with esp_cache_msync — the call the DPI driver's own draw_bitmap
// makes (esp_lcd_panel_dpi.c). The PPA engine is the planned step if
// measured flush times call for it (plan §4, §9).
//
// Pixels: LV_COLOR_16_SWAP=1 — LVGL byte-swaps its buffers at flush
// (lv_refr.c) and the splash bitmap is stored in that order; the frame
// buffer is native little-endian RGB565, so every pixel is swapped back on
// the way in.
//
// Module video (320x240 blits, display_dev.h): written at the given
// native-landscape position, unscaled; how modules fill this panel is
// decided with the RV32 modules (plan Phase 6).

#if defined(BOARD_TDISPLAY_P4)

#include <Arduino.h>
#include <SPI.h>
#include <string.h>

#include "driver/gpio.h"
#include "esp_ldo_regulator.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_cache.h"

#include "display_dev.h"
#include "screen_out.h"                    // the screen copy: every panel write feeds it
#include "splash_logo.h"                   // generated boot logo bitmap, 320x100
#include "../boards/board_pins.h"          // board_sd_spi() declaration
#include "../boards/tdisplay_p4_board.h"   // expander lines, panel geometry
#include "../meshpunk_sync.h"              // SLog

// Declared by board_pins.h for the SPI SD backends and defined by display
// backends. This board's card is SDMMC (sd_tdisplay_p4.cpp), so nothing
// calls this; it returns the default SPI instance, the T-Deck backend's
// shape.
SPIClass& board_sd_spi(void) { return SPI; }

#define DSI_LANES          2
#define DSI_LANE_MBPS      1000
#define DPI_CLOCK_MHZ      60
#define PHY_LDO_CHANNEL    3
#define RM69A10_PHY_LDO_MV 2500
#define HI8561_PHY_LDO_MV  2500

// DPI sync widths and porches per panel (LilyGo lilygo_device_driver
// t_display_p4 config.h): horizontal pulse, back, front; vertical pulse,
// back, front.
typedef struct {
  uint32_t hpw, hbp, hfp, vpw, vbp, vfp;
} dpi_timing_t;

static const dpi_timing_t k_rm69a10_timing = { 50, 150, 50, 40, 120, 80 };
static const dpi_timing_t k_hi8561_timing  = { 28, 26, 20, 2, 22, 200 };

static esp_ldo_channel_handle_t  s_phy_ldo = NULL;
static esp_lcd_dsi_bus_handle_t  s_dsi_bus = NULL;
static esp_lcd_panel_io_handle_t s_dbi     = NULL;
static esp_lcd_panel_handle_t    s_panel   = NULL;
static const dpi_timing_t*       s_timing  = NULL;   // the detected panel's, set by display_dev_init
static uint16_t*                 s_fb      = NULL;   // tdp4_panel_w() x tdp4_panel_h(), little-endian RGB565
static bool                      s_up      = false;
static bool                      s_slept   = false;  // display_dev_sleep(true) took the pipeline down
static bool                      s_tft     = false;  // the HI8561 came up (TFT version)

typedef struct {
  uint8_t  cmd;
  uint8_t  len;
  uint8_t  data[4];
  uint16_t delay_ms;
} dcs_cmd_t;

// LilyGo's vendor init table (cpp_bus_driver rm69a10.h), verbatim:
// manufacturer pages, CASET 0-567, RASET 0-1231, the 0x31/0x30 windows,
// 0x12, TE on, brightness 0, SLPOUT + 120 ms, DISPON.
static const dcs_cmd_t k_rm69a10_init[] = {
  { 0xFE, 1, {0xFD}, 0 },
  { 0x80, 1, {0xFC}, 0 },
  { 0xFE, 1, {0x00}, 0 },
  { 0x2A, 4, {0x00, 0x00, 0x02, 0x37}, 0 },
  { 0x2B, 4, {0x00, 0x00, 0x04, 0xCF}, 0 },
  { 0x31, 4, {0x00, 0x03, 0x02, 0x34}, 0 },
  { 0x30, 4, {0x00, 0x00, 0x04, 0xCF}, 0 },
  { 0x12, 1, {0x00}, 0 },
  { 0x35, 1, {0x00}, 0 },
  { 0x51, 1, {0x00}, 0 },
  { 0x11, 0, {0}, 120 },
  { 0x29, 0, {0}, 20 },
};

// LilyGo's HI8561 init table (cpp_bus_driver hi8561.h kInitSequence),
// verbatim except its last three commands, which hi8561_up() sends with
// their delays: TE on 0x35 + 30 ms, SLPOUT 0x11 + 120 ms, DISPON 0x29.
// Entries are [command, parameter count, parameters...]: the manufacturer
// command pages (0xDE), 2-lane mode (0xCC 0x31) and the vendor's register
// values.
static const uint8_t k_hi8561_init[] = {
  0xDF, 3, 0x90, 0x69, 0xF9,
  0xDE, 1, 0x00,
  0xBB, 7, 0x0F, 0x10, 0x43, 0x50, 0x32, 0x44, 0x44,
  0xBF, 2, 0x46, 0x32,
  0xC0, 4, 0x01, 0xAD, 0x01, 0xAD,
  0xBD, 2, 0x00, 0xB4,
  0xC6, 23, 0x00, 0x7D, 0x00, 0xC8, 0x00, 0x17, 0x1A, 0x82, 0x00, 0x00, 0x00, 0x01,
      0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x01,
  0xC8, 3, 0x23, 0x48, 0x87,
  0xCC, 1, 0x31,
  0xBC, 3, 0x2E, 0x80, 0x84,
  0xC3, 25, 0x3B, 0x01, 0x02, 0x05, 0x0C, 0x0C, 0x75, 0x0A, 0x79, 0x0A, 0x79, 0x02,
      0x6E, 0x02, 0x6E, 0x02, 0x6E, 0x0A, 0x0D, 0x0A, 0x0F, 0x0A, 0x0F, 0x0A, 0x0F,
  0xC4, 24, 0x01, 0x02, 0x05, 0x0C, 0x0C, 0x75, 0x0A, 0x79, 0x0A, 0x79, 0x02, 0x6E,
      0x02, 0x6E, 0x02, 0x6E, 0x0A, 0x0D, 0x0A, 0x0F, 0x0A, 0x0F, 0x0A, 0x0F,
  0xC5, 23, 0x03, 0x05, 0x0C, 0x0C, 0x75, 0x0A, 0x79, 0x0A, 0x79, 0x02, 0x6E, 0x02,
      0x6E, 0x02, 0x6E, 0x0A, 0x0D, 0x0A, 0x0F, 0x0A, 0x0F, 0x0A, 0x0F,
  0xD7, 17, 0x00, 0x0A, 0x63, 0x0A, 0x63, 0x0A, 0x63, 0x0A, 0x63, 0x0A, 0x63, 0x0A,
      0x63, 0x0A, 0x63, 0x0A, 0x63,
  0xCB, 43, 0x7F, 0x78, 0x71, 0x64, 0x5A, 0x58, 0x4B, 0x51, 0x3A, 0x53, 0x51, 0x4F,
      0x6A, 0x54, 0x57, 0x46, 0x3F, 0x2F, 0x1B, 0x0F, 0x08, 0x7F, 0x78, 0x71, 0x64, 0x5A,
      0x58, 0x4B, 0x51, 0x3A, 0x53, 0x51, 0x4F, 0x6A, 0x54, 0x57, 0x46, 0x3F, 0x2F, 0x1B,
      0x0F, 0x08, 0x00,
  0xCE, 23, 0x00, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C,
      0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C,
  0xCF, 45, 0x00, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30,
      0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00,
  0xD0, 29, 0x00, 0x1F, 0x1F, 0x11, 0x1E, 0x1F, 0x0F, 0x0F, 0x0D, 0x0D, 0x0B, 0x0B,
      0x09, 0x09, 0x07, 0x07, 0x05, 0x05, 0x01, 0x1F, 0x1F, 0x1F, 0x1F, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00,
  0xD1, 29, 0x00, 0x1F, 0x1F, 0x10, 0x1E, 0x1F, 0x0E, 0x0E, 0x0C, 0x0C, 0x0A, 0x0A,
      0x08, 0x08, 0x06, 0x06, 0x04, 0x04, 0x00, 0x1F, 0x1F, 0x1F, 0x1F, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00,
  0xD2, 29, 0x00, 0x5F, 0x1F, 0x10, 0x1F, 0x1E, 0x08, 0x08, 0x4A, 0x0A, 0x0C, 0x0C,
      0x0E, 0x0E, 0x04, 0x04, 0x06, 0x06, 0x00, 0x1F, 0x1F, 0x1F, 0x1F, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00,
  0xD3, 29, 0x00, 0x1F, 0x1F, 0x11, 0x1F, 0x1E, 0x09, 0x09, 0x0B, 0x0B, 0x0D, 0x0D,
      0x0F, 0x0F, 0x05, 0x05, 0x07, 0x07, 0x01, 0x1F, 0x1F, 0x1F, 0x1F, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00,
  0xD4, 87, 0x00, 0x20, 0x0B, 0x00, 0x0D, 0x00, 0x0F, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x03, 0x03, 0x00, 0x81, 0x04, 0xAE, 0x04, 0xB0,
      0x04, 0xB2, 0x04, 0xB4, 0x04, 0xB6, 0x04, 0xB8, 0x00, 0x00, 0x00, 0x03, 0x03, 0x03,
      0x03, 0x03, 0x03, 0x00, 0x06, 0x44, 0x06, 0x46, 0x03, 0x03, 0x00, 0x00, 0x07, 0x00,
      0x06, 0x04, 0xA7, 0x04, 0xA8, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x40, 0x00, 0x00,
      0x01, 0x00, 0x00, 0x20, 0x00,
  0xD5, 61, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xE0, 0x00, 0x00,
      0x00, 0x07, 0x32, 0x5A, 0x00, 0x00, 0x3C, 0x00, 0x1E, 0x00, 0x1E, 0xB3, 0x00, 0x0F,
      0x06, 0x0C, 0x00, 0x71, 0x20, 0x04, 0x10, 0x04, 0x06, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x1F, 0xFF, 0x00, 0x00, 0x00, 0x1F, 0xFF,
      0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
  0xCD, 2, 0x00, 0x00,
  0xDE, 1, 0x01,
  0xB9, 4, 0x00, 0xFF, 0xFF, 0x04,
  0xC7, 3, 0x1F, 0x14, 0x0E,
  0xDE, 1, 0x02,
  0xE5, 24, 0x00, 0x60, 0x60, 0x02, 0x18, 0x60, 0x18, 0x60, 0x09, 0x04, 0x00, 0xC5,
      0x01, 0x2C, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x04,
  0xE6, 3, 0x10, 0x10, 0x82,
  0xC4, 7, 0x00, 0x11, 0x07, 0x00, 0x11, 0x01, 0x08,
  0xC3, 2, 0x20, 0xFF,
  0xBD, 1, 0x1B,
  0xC6, 2, 0x4A, 0x00,
  0xCD, 4, 0x14, 0x64, 0x11, 0x40,
  0xC1, 10, 0x00, 0x40, 0x00, 0x02, 0x02, 0x02, 0x02, 0x7F, 0x00, 0x00,
  0xB3, 2, 0x00, 0xA8,
  0xBB, 11, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x41, 0x40, 0x43, 0x04,
  0xC2, 10, 0x02, 0x42, 0x50, 0x00, 0x02, 0xE4, 0x61, 0x73, 0xF9, 0x08,
  0xEC, 14, 0x07, 0x07, 0x40, 0x00, 0x22, 0x02, 0x00, 0xFF, 0x08, 0x7C, 0x00, 0x00,
      0x00, 0x00,
  0xDE, 1, 0x03,
  0xD1, 5, 0x00, 0x00, 0x21, 0xFF, 0x00,
  0xDE, 1, 0x00,
};

// HI8561 panel id: DCS reads 0xDA and 0xDB (cpp_bus_driver Hi8561::GetChipId).
#define HI8561_ID_HI   0x85
#define HI8561_ID_LO   0x61

static bool dcs(uint8_t cmd, const uint8_t* param, size_t len) {
  if (!s_dbi) return false;
  return esp_lcd_panel_io_tx_param(s_dbi, cmd, len ? param : NULL, len) == ESP_OK;
}

// ── Orientation (contract: display_dev.h) ───────────────────────────────────
static uint8_t s_orient = 0;
static bool    s_module_video = false;

static uint8_t eff_orient(void) { return s_module_video ? 0 : s_orient; }

// Logical screen size at orientation k.
static int ui_w(uint8_t k) { return (k & 1) ? tdp4_ui_h() : tdp4_ui_w(); }
static int ui_h(uint8_t k) { return (k & 1) ? tdp4_ui_w() : tdp4_ui_h(); }

// Native landscape -> orientation k: one quarter-turn step maps (x, y) in a
// WxH space to (y, W-1-x), applied k times from the native landscape space
// (the Heltec and Wio L2 algebra).
static void native_to_eff(uint8_t k, int x, int y, int* ex, int* ey) {
  int w = tdp4_ui_w(), h = tdp4_ui_h();
  for (; k > 0; k--) {
    int nx = y;
    int ny = w - 1 - x;
    x = nx; y = ny;
    int t = w; w = h; h = t;
  }
  *ex = x; *ey = y;
}

// Orientation k -> native landscape: the inverse step maps (x, y) in a WxH
// space to (H-1-y, x), applied k times from the k-oriented space.
static void eff_to_native(uint8_t k, int x, int y, int* nx, int* ny) {
  int w = ui_w(k), h = ui_h(k);
  for (; k > 0; k--) {
    int tx = h - 1 - y;
    int ty = x;
    x = tx; y = ty;
    int t = w; w = h; h = t;
  }
  *nx = x; *ny = y;
}

void display_dev_orient_point(int16_t* x, int16_t* y) {
  int ex, ey;
  native_to_eff(eff_orient(), *x, *y, &ex, &ey);
  *x = (int16_t)ex;
  *y = (int16_t)ey;
}

// Landscape orientations report the native landscape size (616x284 on the
// AMOLED, 584x270 on the TFT), portraits the two swapped.
int display_dev_width(void)  { return ui_w(eff_orient()); }
int display_dev_height(void) { return ui_h(eff_orient()); }

// ── Frame buffer writes ─────────────────────────────────────────────────────

// Write panel rows py0..py1 back from cache to PSRAM, where the DSI
// peripheral reads them. Row starts are not cache-line aligned (a row is
// 1136 bytes on the AMOLED, 1080 on the TFT), hence the UNALIGNED flag; the
// neighbouring bytes of a partial line are frame buffer too.
static void fb_writeback(int py0, int py1) {
  const int pw = tdp4_panel_w();
  uint8_t* start = (uint8_t*)(s_fb + (size_t)py0 * pw);
  size_t   size  = (size_t)(py1 - py0 + 1) * pw * sizeof(uint16_t);
  esp_cache_msync(start, size, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
}

static void fb_fill_black(void) {
  if (!s_fb) return;
  memset(s_fb, 0, (size_t)tdp4_panel_w() * tdp4_panel_h() * sizeof(uint16_t));
  fb_writeback(0, tdp4_panel_h() - 1);
}

// Index, into a w-wide source whose origin is logical (x0, y0) in
// orientation k, of the pixel whose 2x2 panel block has its even corner at
// (px, py).
static int src_index(uint8_t k, int px, int py, int x0, int y0, int w) {
  int nx = (tdp4_panel_h() - 2 - py) >> 1;
  int ny = px >> 1;
  int ex, ey;
  native_to_eff(k, nx, ny, &ex, &ey);
  return (ex - x0) + (ey - y0) * w;
}

// Write a w x h rectangle of byte-swapped RGB565 at logical (x, y) in
// orientation k. Panel-row-major: each pair of panel rows holds one column of
// logical pixels, and along a panel row the source index moves by a constant
// step (the orientation mapping is affine), so the inner loop is a
// sequential two-pixels-per-source write; the second row of each pair is a
// copy of the first.
static void write_rect(uint8_t k, int x, int y, int w, int h, const uint16_t* px) {
  if (!s_up || !px || w <= 0 || h <= 0) return;
  const int pw = tdp4_panel_w(), ph = tdp4_panel_h();

  // Panel rectangle covered by the logical one, from its four corners.
  int px0 = pw, py0 = ph, px1 = -1, py1 = -1;
  const int cx[4] = { x, x + w - 1, x,         x + w - 1 };
  const int cy[4] = { y, y,         y + h - 1, y + h - 1 };
  for (int i = 0; i < 4; i++) {
    int nx, ny, bx, by;
    eff_to_native(k, cx[i], cy[i], &nx, &ny);
    tdp4_ui_to_panel(nx, ny, &bx, &by);
    if (bx < px0)     px0 = bx;
    if (by < py0)     py0 = by;
    if (bx + 1 > px1) px1 = bx + 1;
    if (by + 1 > py1) py1 = by + 1;
  }
  if (px0 < 0) px0 = 0;
  if (py0 < 0) py0 = 0;
  if (px1 > pw - 1) px1 = pw - 1;
  if (py1 > ph - 1) py1 = ph - 1;
  if (px0 > px1 || py0 > py1) return;

  const size_t row_bytes = (size_t)(px1 - px0 + 1) * sizeof(uint16_t);
  for (int py = py0; py <= py1; py += 2) {
    int       sidx = src_index(k, px0, py, x, y, w);
    const int step = src_index(k, px0 + 2, py, x, y, w) - sidx;
    uint16_t* row  = s_fb + (size_t)py * pw;
    for (int cpx = px0; cpx <= px1; cpx += 2) {
      uint16_t c = px[sidx];
      c = (uint16_t)((c >> 8) | (c << 8));   // LV_COLOR_16_SWAP order -> little-endian
      row[cpx]     = c;
      row[cpx + 1] = c;
      sidx += step;
    }
    memcpy(row + pw + px0, row + px0, row_bytes);
  }
  fb_writeback(py0, py1);
}

// ── Contract ────────────────────────────────────────────────────────────────

void display_dev_set_orientation(uint8_t o) {
  s_orient = o & 3;
  if (!s_module_video) {
    fb_fill_black();
    screen_out_reset();
  }
}

uint8_t display_dev_orientation(void) { return eff_orient(); }

void display_dev_module_video(bool active) {
  if (active == s_module_video) return;
  s_module_video = active;
  fb_fill_black();
  screen_out_reset();
}

// The DSI link: bus, DBI command channel and the DPI video panel, created
// but not streaming. Needs the PHY LDO up and s_timing set.
static bool link_create(void) {
  esp_lcd_dsi_bus_config_t bus_cfg = {};
  bus_cfg.bus_id = 0;
  bus_cfg.num_data_lanes = DSI_LANES;
  bus_cfg.phy_clk_src = MIPI_DSI_PHY_CLK_SRC_DEFAULT;
  bus_cfg.lane_bit_rate_mbps = DSI_LANE_MBPS;
  if (esp_lcd_new_dsi_bus(&bus_cfg, &s_dsi_bus) != ESP_OK) {
    SLog.println("[DISPLAY] FAIL: DSI bus");
    return false;
  }

  esp_lcd_dbi_io_config_t dbi_cfg = {};
  dbi_cfg.virtual_channel = 0;
  dbi_cfg.lcd_cmd_bits = 8;
  dbi_cfg.lcd_param_bits = 8;
  if (esp_lcd_new_panel_io_dbi(s_dsi_bus, &dbi_cfg, &s_dbi) != ESP_OK) {
    SLog.println("[DISPLAY] FAIL: DBI command channel");
    return false;
  }

  esp_lcd_dpi_panel_config_t dpi_cfg = {};
  dpi_cfg.virtual_channel = 0;
  dpi_cfg.dpi_clk_src = MIPI_DSI_DPI_CLK_SRC_DEFAULT;
  dpi_cfg.dpi_clock_freq_mhz = DPI_CLOCK_MHZ;
  dpi_cfg.in_color_format = LCD_COLOR_FMT_RGB565;
  dpi_cfg.num_fbs = 1;
  dpi_cfg.video_timing.h_size = tdp4_panel_w();
  dpi_cfg.video_timing.v_size = tdp4_panel_h();
  dpi_cfg.video_timing.hsync_pulse_width = s_timing->hpw;
  dpi_cfg.video_timing.hsync_back_porch = s_timing->hbp;
  dpi_cfg.video_timing.hsync_front_porch = s_timing->hfp;
  dpi_cfg.video_timing.vsync_pulse_width = s_timing->vpw;
  dpi_cfg.video_timing.vsync_back_porch = s_timing->vbp;
  dpi_cfg.video_timing.vsync_front_porch = s_timing->vfp;
  dpi_cfg.flags.use_dma2d = true;
  if (esp_lcd_new_panel_dpi(s_dsi_bus, &dpi_cfg, &s_panel) != ESP_OK) {
    SLog.println("[DISPLAY] FAIL: DPI panel create");
    return false;
  }
  return true;
}

// The DPI stream starts (esp_lcd_panel_init) out of the frame buffer, which
// is then blanked.
static bool stream_start(void) {
  if (esp_lcd_panel_init(s_panel) != ESP_OK) {
    SLog.println("[DISPLAY] FAIL: DPI panel init");
    return false;
  }
  void* fb = NULL;
  if (esp_lcd_dpi_panel_get_frame_buffer(s_panel, 1, &fb) != ESP_OK || !fb) {
    SLog.println("[DISPLAY] FAIL: frame buffer");
    return false;
  }
  s_fb = (uint16_t*)fb;
  s_up = true;              // the write paths are live from here
  fb_fill_black();
  return true;
}

// The DSI link streaming its frame buffer blanked, so the stream carries
// clean pixels before the panel turns on.
static bool link_up(void) {
  return link_create() && stream_start();
}

// The link back down: the DPI panel (its frame buffer and DMA2D channel),
// the DBI channel, the DSI bus. Each handle is deleted only if it exists, so
// this also clears what a failed link_create() or stream_start() left
// behind.
static void link_down(void) {
  s_up = false;
  if (s_panel)   { esp_lcd_panel_del(s_panel);     s_panel   = NULL; }
  s_fb = NULL;
  if (s_dbi)     { esp_lcd_panel_io_del(s_dbi);    s_dbi     = NULL; }
  if (s_dsi_bus) { esp_lcd_del_dsi_bus(s_dsi_bus); s_dsi_bus = NULL; }
}

static bool rm69a10_up(void) {
  // DSI PHY power: channel 3 at 2500 mV (LilyGo t_display_p4 v1 InitPower; the P4's VDD_MIPI_DPHY range is 2.25-2.75 V), then 100 ms.
  esp_ldo_channel_config_t ldo = {};
  ldo.chan_id = PHY_LDO_CHANNEL;
  ldo.voltage_mv = RM69A10_PHY_LDO_MV;
  if (esp_ldo_acquire_channel(&ldo, &s_phy_ldo) != ESP_OK) {
    SLog.println("[DISPLAY] FAIL: DSI PHY LDO channel 3");
    return false;
  }
  delay(100);

  // Panel reset: HIGH -> LOW -> HIGH, 200 ms per phase.
  bool ok = tdp4_exp_set(TDP4_IO_SCREEN_RST, true);
  delay(200);
  ok = ok && tdp4_exp_set(TDP4_IO_SCREEN_RST, false);
  delay(200);
  ok = ok && tdp4_exp_set(TDP4_IO_SCREEN_RST, true);
  delay(200);
  if (!ok) {
    SLog.println("[DISPLAY] FAIL: expander write for the panel reset");
    return false;
  }

  if (!link_up()) return false;

  for (size_t i = 0; i < sizeof(k_rm69a10_init) / sizeof(k_rm69a10_init[0]); i++) {
    const dcs_cmd_t* c = &k_rm69a10_init[i];
    if (!dcs(c->cmd, c->data, c->len)) {
      SLog.printf("[DISPLAY] FAIL: init command 0x%02X (index %u)\n", c->cmd, (unsigned)i);
      s_up = false;
      return false;
    }
    if (c->delay_ms) delay(c->delay_ms);
  }
  return true;
}

static_assert(sizeof(k_hi8561_init) == 707, "k_hi8561_init: 43 commands, 707 bytes");

static bool hi8561_up(void) {
  // DSI PHY power: channel 3 at 2500 mV (LilyGo t_display_p4 v1
  // InitPower), then 100 ms.
  esp_ldo_channel_config_t ldo = {};
  ldo.chan_id = PHY_LDO_CHANNEL;
  ldo.voltage_mv = HI8561_PHY_LDO_MV;
  if (esp_ldo_acquire_channel(&ldo, &s_phy_ldo) != ESP_OK) {
    SLog.println("[DISPLAY] FAIL: DSI PHY LDO channel 3");
    return false;
  }
  delay(100);

  // Panel reset: LOW 10 ms, then HIGH and 120 ms (LilyGo t_display_p4
  // InitScreen).
  bool ok = tdp4_exp_set(TDP4_IO_SCREEN_RST, false);
  delay(10);
  ok = ok && tdp4_exp_set(TDP4_IO_SCREEN_RST, true);
  delay(120);
  if (!ok) {
    SLog.println("[DISPLAY] FAIL: expander write for the panel reset");
    return false;
  }

  if (!link_create()) {
    link_down();
    return false;
  }

  // The panel id, before anything is written to the panel.
  uint8_t id_hi = 0, id_lo = 0;
  if (esp_lcd_panel_io_rx_param(s_dbi, 0xDA, &id_hi, 1) != ESP_OK ||
      esp_lcd_panel_io_rx_param(s_dbi, 0xDB, &id_lo, 1) != ESP_OK) {
    SLog.println("[DISPLAY] FAIL: panel id read (DCS 0xDA, 0xDB)");
    link_down();
    return false;
  }
  if (id_hi != HI8561_ID_HI || id_lo != HI8561_ID_LO) {
    SLog.printf("[DISPLAY] FAIL: panel id %02X %02X, not the HI8561 (%02X %02X)\n",
                id_hi, id_lo, HI8561_ID_HI, HI8561_ID_LO);
    link_down();
    return false;
  }

  for (size_t i = 0; i + 1 < sizeof(k_hi8561_init); i += 2 + k_hi8561_init[i + 1]) {
    if (!dcs(k_hi8561_init[i], &k_hi8561_init[i + 2], k_hi8561_init[i + 1])) {
      SLog.printf("[DISPLAY] FAIL: init command 0x%02X (offset %u)\n", k_hi8561_init[i], (unsigned)i);
      link_down();
      return false;
    }
  }
  // TE on + 30 ms, SLPOUT + 120 ms, DISPON.
  static const uint8_t k_tail[3][2] = { { 0x35, 30 }, { 0x11, 120 }, { 0x29, 0 } };
  for (int i = 0; i < 3; i++) {
    if (!dcs(k_tail[i][0], NULL, 0)) {
      SLog.printf("[DISPLAY] FAIL: init command 0x%02X\n", k_tail[i][0]);
      link_down();
      return false;
    }
    if (k_tail[i][1]) delay(k_tail[i][1]);
  }

  if (!stream_start()) {
    link_down();
    return false;
  }
  return true;
}

void display_dev_init(void) {
  if (!tdp4_board_init()) {
    SLog.println("[DISPLAY] no panel: board layer not up");
    return;
  }
  switch (tdp4_panel()) {
    case TDP4_PANEL_AMOLED:
      s_timing = &k_rm69a10_timing;
      if (rm69a10_up()) {
        SLog.printf("[DISPLAY] RM69A10 up: DSI %d lanes %d Mbps, PHY LDO %d mV, DPI %d MHz, %dx%d frame buffer @%p, UI %dx%d x2\n",
                    DSI_LANES, DSI_LANE_MBPS, RM69A10_PHY_LDO_MV, DPI_CLOCK_MHZ, tdp4_panel_w(), tdp4_panel_h(),
                    (void*)s_fb, tdp4_ui_w(), tdp4_ui_h());
      }
      break;
    case TDP4_PANEL_TFT:
      s_timing = &k_hi8561_timing;
      if (hi8561_up()) {
        s_tft = true;
        SLog.printf("[DISPLAY] HI8561 up (id %02X %02X): DSI %d lanes %d Mbps, PHY LDO %d mV, DPI %d MHz, %dx%d frame buffer @%p, UI %dx%d x2\n",
                    HI8561_ID_HI, HI8561_ID_LO, DSI_LANES, DSI_LANE_MBPS, HI8561_PHY_LDO_MV,
                    DPI_CLOCK_MHZ, tdp4_panel_w(), tdp4_panel_h(), (void*)s_fb,
                    tdp4_ui_w(), tdp4_ui_h());
      }
      break;
    default:
      SLog.println("[DISPLAY] no panel: the board's panel check found none (its FAIL line is above)");
      break;
  }
}

// The logo bitmap (splash_logo.h, generated from meshpunk-logo.svg) is
// stored in the flush path's word order, so it goes through the same write
// as an LVGL buffer: centered on the native landscape, doubled like the UI.
void display_dev_splash(void) {
  if (!s_up) return;
  fb_fill_black();
  write_rect(0, (tdp4_ui_w() - SPLASH_LOGO_W) / 2, (tdp4_ui_h() - SPLASH_LOGO_H) / 2,
             SPLASH_LOGO_W, SPLASH_LOGO_H, kSplashLogo);
}

void display_dev_flush_rect(int x, int y, int w, int h, const uint16_t* px) {
  screen_out_rect(x, y, w, h, px);
  write_rect(eff_orient(), x, y, w, h, px);
}

// Native-landscape coordinates by contract: module sessions run at
// orientation 0, and this path never applies the user orientation.
void display_dev_blit(int x, int y, int w, int h, const uint16_t* px) {
  screen_out_rect(x, y, w, h, px);
  write_rect(0, x, y, w, h, px);
}

void display_dev_fill_black(void) {
  screen_out_fill_black();
  fb_fill_black();
}

// Brightness: value 0-16 (the persisted scale every board shares) maps
// linearly onto 0-255, 0 = dark: the panel's own DCS 0x51 on the AMOLED,
// the PT4103's PWM duty on the TFT.
static uint8_t level_to_255(uint8_t value) {
  if (value > 16) value = 16;
  return (uint8_t)(((uint32_t)value * 255u) / 16u);
}

// The board carries a PT4103 LED boost converter (schematic T-Display-P4
// V1.0 H0410S001AMT001-V0, page 3: EN = GPIO51, outputs LEDA/LEDK to the
// panel connector); EN high = on. AMOLED: no backlight; EN is driven low so
// the converter stays off. TFT: it is the panel's backlight, dimmed by LEDC
// PWM on EN at 1 kHz (LilyGo lilygo_device_driver t_display_p4 v1 config:
// the EN pin's soft start limits direct PWM dimming to 1 kHz), 8-bit duty.
// EN is driven low too when the HI8561 did not come up.
#define PT4103_EN_GPIO   51
#define PT4103_PWM_HZ    1000
#define PT4103_PWM_BITS  8

static bool s_bl_pwm = false;   // TFT: LEDC drives EN

static void bl_en_low(void) {
  pinMode(PT4103_EN_GPIO, OUTPUT);
  digitalWrite(PT4103_EN_GPIO, LOW);
}

void display_dev_backlight_init(void) {
  if (!s_tft) {
    bl_en_low();
    SLog.println("[DISPLAY] PT4103 backlight boost EN (GPIO51) driven low");
    return;
  }
  if (s_bl_pwm) return;
  s_bl_pwm = ledcAttach(PT4103_EN_GPIO, PT4103_PWM_HZ, PT4103_PWM_BITS);
  if (!s_bl_pwm) {
    SLog.println("[DISPLAY] FAIL: backlight PWM attach (GPIO51)");
    return;
  }
  ledcWrite(PT4103_EN_GPIO, 0);
  SLog.printf("[DISPLAY] PT4103 backlight: PWM on GPIO51, %d Hz, %d-bit\n",
              PT4103_PWM_HZ, PT4103_PWM_BITS);
}

void display_dev_brightness(uint8_t value) {
  if (s_tft) {
    if (s_bl_pwm) ledcWrite(PT4103_EN_GPIO, level_to_255(value));
    return;
  }
  if (!s_up) return;
  uint8_t v = level_to_255(value);
  if (!dcs(0x51, &v, 1)) SLog.println("[DISPLAY] FAIL: brightness write (DCS 0x51)");
}

// AMOLED: no backlight chip to resynchronize, the level write is the whole
// re-init. TFT: EN back on LEDC after display_dev_sleep(true) parked it,
// then the level.
void display_dev_backlight_reset(uint8_t value) {
  if (s_tft) display_dev_backlight_init();
  display_dev_brightness(value);
}

// TFT: EN off LEDC and held LOW as a plain output whose pad configuration
// stays in force through light sleep (standby, power off), as the standby
// code does for its wake pins. display_dev_backlight_reset() puts it back
// on LEDC.
static void bl_park(void) {
  if (s_bl_pwm) {
    ledcDetach(PT4103_EN_GPIO);
    s_bl_pwm = false;
  }
  bl_en_low();
  gpio_sleep_sel_dis((gpio_num_t)PT4103_EN_GPIO);
}

// The DSI link does not stay up through light sleep: IDF's DSI bus holds an
// ESP_PM_NO_LIGHT_SLEEP lock ("dsi_phy", esp_lcd_mipi_dsi_bus.c) for as long
// as it exists. Sleep-in parks the panel (DISPOFF 0x28, SLPIN 0x10, 120 ms)
// and takes the link down; on the TFT the backlight's EN pin is parked LOW
// (bl_park). The panel stays powered and out of reset and the PHY LDO stays
// on, so sleep-out rebuilds the link (a new frame buffer, streaming black)
// and sends SLPOUT 0x11 + 120 ms + DISPON 0x29, the same sequence on both
// panels. Callers repaint and set the brightness after waking
// (display_dev.h; the standby wake through display_dev_backlight_reset).
void display_dev_sleep(bool sleep) {
  if (sleep) {
    if (!s_up) return;
    dcs(0x28, NULL, 0);
    dcs(0x10, NULL, 0);
    delay(120);
    link_down();
    s_slept = true;
    if (s_tft) bl_park();
  } else {
    if (!s_slept) return;
    s_slept = false;
    if (!link_up()) {
      link_down();
      SLog.println("[DISPLAY] FAIL: DSI link after sleep (its FAIL line is above)");
      return;
    }
    if (!dcs(0x11, NULL, 0)) SLog.println("[DISPLAY] FAIL: SLPOUT after sleep");
    delay(120);
    dcs(0x29, NULL, 0);
    SLog.printf("[DISPLAY] DSI link back up after sleep, frame buffer @%p\n", (void*)s_fb);
  }
}

#endif // BOARD_TDISPLAY_P4
