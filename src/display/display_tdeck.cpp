// display_tdeck.cpp — T-Deck display backend (contract: display_dev.h).
//
// ST7789 320x240 over the shared SPI bus, driven through LovyanGFX (panel
// definition in src/boards/tdeck_lgfx.h), scanline tear-sync on flush, and
// the pulse-counted 16-level backlight chip on BOARD_BL_PIN.
//
// Bus arbitration lives HERE: the T-Deck shares one SPI bus between the TFT,
// the SX1262 radio, and the SD card, so every panel access is bracketed by
// SPI_LOCK/SPI_UNLOCK (meshpunk_sync.h).
//
// Pixels: LV_COLOR_16_SWAP=1, so LVGL buffers (and the splash bitmap, stored
// in the flush path's word order) are byte-swapped RGB565 — pushed as
// lgfx::swap565_t, which LovyanGFX sends unconverted.

#if defined(BOARD_TDECK)

#include <Arduino.h>
#include <SPI.h>

#include "display_dev.h"
#include "screen_out.h"        // the screen copy: every panel write feeds it
#include "splash_logo.h"       // generated boot logo bitmap
#include "../boards/board_pins.h"
#include "../boards/core1_job.h"
#include "../boards/tdeck_lgfx.h"
#include "../utilities.h"      // BOARD_BL_PIN
#include "../meshpunk_sync.h"  // SPI_LOCK/SPI_UNLOCK, SLog

static TDeckLgfx lcd;

// The T-Deck's SD slot lives on the same shared FSPI bus as the panel and
// radio — the global SPI object main.cpp begins at boot.
SPIClass& board_sd_spi(void) { return SPI; }

// Orientation state (contract: display_dev.h). The panel's native landscape
// is rotation 1, so the user's quarter-turn count maps to rotation
// (1 + o) & 3. Module video sessions force the native landscape the 320x240
// module contract requires.
static uint8_t s_orient = 0;
static bool    s_module_video = false;

static uint8_t eff_orient(void) { return s_module_video ? 0 : s_orient; }

static void apply_rotation(void) {
  SPI_LOCK();
  lcd.setRotation((1 + eff_orient()) & 3);
  lcd.fillScreen(0);
  SPI_UNLOCK();
}

void display_dev_set_orientation(uint8_t o) {
  s_orient = o & 3;
  if (!s_module_video) {
    apply_rotation();
    screen_out_reset();
  }
}

uint8_t display_dev_orientation(void) { return eff_orient(); }

void display_dev_module_video(bool active) {
  if (active == s_module_video) return;
  s_module_video = active;
  apply_rotation();
  screen_out_reset();
}

void display_dev_orient_point(int16_t* x, int16_t* y) {
  // Same quarter-turn algebra the panel rotation applies: one step maps
  // (x, y) in a WxH space to (y, W-1-x). Applied k times from the native
  // landscape 320x240 space.
  int w = 320, h = 240;
  for (uint8_t k = eff_orient(); k > 0; k--) {
    int16_t nx = *y;
    int16_t ny = (int16_t)(w - 1 - *x);
    *x = nx; *y = ny;
    int t = w; w = h; h = t;
  }
}

static void lcd_init_job(void* ok) { *(bool*)ok = lcd.init(); }

// lcd.init() registers the SPI2 bus with the ESP-IDF SPI driver, which
// allocates the bus interrupt on the calling core, so it runs on core 1
// (board_run_on_core1, boards/core1_job.h).
void display_dev_init(void) {
  bool ok = false;
  SPI_LOCK();
  board_run_on_core1(lcd_init_job, &ok);
  lcd.setRotation(1);
  lcd.fillScreen(0);
  SPI_UNLOCK();
  if (ok) SLog.println("[DISPLAY] ST7789 up (SPI2, 80 MHz write)");
  else    SLog.println("[DISPLAY] FAIL: LovyanGFX init() returned false for the ST7789");
}

// The logo bitmap (splash_logo.h, generated from meshpunk-logo.svg) is
// stored in the flush path's word order, so it goes out exactly like an
// LVGL buffer.
void display_dev_splash(void) {
  SPI_LOCK();
  lcd.fillScreen(0);
  lcd.pushImage((320 - SPLASH_LOGO_W) / 2, (240 - SPLASH_LOGO_H) / 2,
                SPLASH_LOGO_W, SPLASH_LOGO_H,
                (const lgfx::swap565_t*)kSplashLogo);
  SPI_UNLOCK();
}

// Landscape orientations report 320x240, portraits 240x320. Stated as
// literals on purpose: TFT_WIDTH/TFT_HEIGHT are defined with OPPOSITE values
// by utilities.h (320x240, landscape) and TFT_eSPI's Setup210 (240x320,
// panel-native; the updater's panel setup) — whichever include comes last
// silently wins, and that ordering trap already shipped one 240-wide UI.
// Never size anything off those macros.
int display_dev_width(void)  { return (eff_orient() & 1) ? 240 : 320; }
int display_dev_height(void) { return (eff_orient() & 1) ? 320 : 240; }

// Scanline-tracking flush.
//
// The ST7789 scans its gate lines 0→319 whatever the MADCTL rotation; the
// panel reports the line it is refreshing through command 0x45 (LovyanGFX's
// getScanLine()). In rotation 1 (MADCTL MV|MX) that gate scan maps to the
// y-axis of the flush area.
//
// Strategy: before writing pixels, read the current scanline. If it is
// inside (or just ahead of) the flush area, busy-wait for it to pass.
// This makes our SPI writes trail behind the panel's read pointer,
// preventing the display from showing a mix of old and new data.
//
// The SCANLINE_MARGIN adds a safety buffer — we wait until the scanline
// is at least this many lines past the end of our flush area before
// writing, to account for SPI transaction setup time.

#define SCANLINE_MARGIN 8

void display_dev_flush_rect(int x, int y, int w, int h, const uint16_t* px) {
  screen_out_rect(x, y, w, h, px);
  SPI_LOCK();

  // Scanline tear-sync. The gate-window math below is rotation 1's mapping;
  // the other orientations push without the wait.
  if (eff_orient() == 0) {
    int32_t scanline = lcd.getScanLine();
    int32_t flush_start = y;
    int32_t flush_end   = y + h - 1 + SCANLINE_MARGIN;

    // Busy-wait if the scanline is inside (or about to enter) the flush
    // area. Timeout after ~8 ms to avoid blocking the system forever if the
    // read returns garbage.
    int wait_us = 0;
    while (scanline >= flush_start && scanline <= flush_end && wait_us < 8000) {
      delayMicroseconds(10);
      wait_us += 10;
      scanline = lcd.getScanLine();
    }
  }
  lcd.pushImage(x, y, w, h, (const lgfx::swap565_t*)px);

  SPI_UNLOCK();
}

void display_dev_blit(int x, int y, int w, int h, const uint16_t* px) {
  screen_out_rect(x, y, w, h, px);
  SPI_LOCK();
  lcd.pushImage(x, y, w, h, (const lgfx::swap565_t*)px);
  SPI_UNLOCK();
}

void display_dev_fill_black(void) {
  screen_out_fill_black();
  SPI_LOCK();
  lcd.fillScreen(0);
  SPI_UNLOCK();
}

void display_dev_backlight_init(void) {
  pinMode(BOARD_BL_PIN, OUTPUT);
}

// SLPIN/SLPOUT. The panel needs 120ms after SLPOUT before it accepts
// further commands (ST7789 datasheet minimum).
void display_dev_sleep(bool sleep) {
  SPI_LOCK();
  lcd.getPanel()->setSleep(sleep);
  SPI_UNLOCK();
  delay(sleep ? 5 : 120);
}

// LilyGo T-Deck control backlight chip has 16 levels of adjustment range
// The adjustable range is 0~15, 0 is the minimum brightness, 15 is the maximum
// brightness
static uint8_t s_bl_level = 0;
static const uint8_t s_bl_steps = 16;
static portMUX_TYPE s_bl_mux = portMUX_INITIALIZER_UNLOCKED;

void display_dev_brightness(uint8_t value) {
  if (value == 0) {
    digitalWrite(BOARD_BL_PIN, 0);
    delay(3);
    s_bl_level = 0;
    return;
  }
  // The pulse-counter chip shuts down (and zeroes its counter) if the line
  // sits LOW for more than a few milliseconds. A preemption or ISR landing
  // between a pulse's LOW and HIGH writes stretches it past that threshold:
  // the chip goes dark while the level tracking still says lit, and every
  // later call with the same target computes zero pulses — a stuck-black
  // backlight. The whole train is <150us, so run it with interrupts off.
  taskENTER_CRITICAL(&s_bl_mux);
  if (s_bl_level == 0) {
    digitalWrite(BOARD_BL_PIN, 1);
    s_bl_level = s_bl_steps;
    delayMicroseconds(100);   // turn-on settle from shutdown before pulsing
  }
  int from = s_bl_steps - s_bl_level;
  int to = s_bl_steps - value;
  int num = (s_bl_steps + to - from) % s_bl_steps;
  for (int i = 0; i < num; i++) {
    digitalWrite(BOARD_BL_PIN, 0);
    digitalWrite(BOARD_BL_PIN, 1);
  }
  s_bl_level = value;
  taskEXIT_CRITICAL(&s_bl_mux);
}

// Guaranteed shutdown (>=3ms LOW clears the chip's counter whatever state it
// was in), then a fresh turn-on with a generous settle, then pulse down to
// the target — chip and driver state agree afterward no matter what happened
// before. See display_dev.h.
void display_dev_backlight_reset(uint8_t value) {
  // Re-latch the pad configuration first: a pad coming out of a hold or a
  // sleep state can silently ignore writes until reconfigured, which would
  // swallow the whole train below.
  pinMode(BOARD_BL_PIN, OUTPUT);
  digitalWrite(BOARD_BL_PIN, 0);
  delay(4);
  s_bl_level = 0;
  if (value == 0) return;
  taskENTER_CRITICAL(&s_bl_mux);
  digitalWrite(BOARD_BL_PIN, 1);
  delayMicroseconds(100);
  for (int i = 0; i < (int)(s_bl_steps - value); i++) {
    digitalWrite(BOARD_BL_PIN, 0);
    digitalWrite(BOARD_BL_PIN, 1);
  }
  s_bl_level = value;
  taskEXIT_CRITICAL(&s_bl_mux);
}

#endif // BOARD_TDECK
