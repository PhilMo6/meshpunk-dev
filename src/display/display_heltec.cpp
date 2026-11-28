// display_heltec.cpp — Heltec V4 Expansion Kit display backend
// (contract: display_dev.h).
//
// ST7789 240x320 over HSPI (SCK 16 / MOSI 15, the panel's MISO not wired),
// rotation 1 -> 320x240 landscape — the same logical geometry as the T-Deck,
// so the Lua UI and the 320x240 module video contract carry over unchanged.
// The driver: on the ESP-IDF 5 build (s3/), the LovyanGFX device of
// boards/heltec_lgfx.h; on the Arduino 2 env, TFT_eSPI configured by the
// env's USER_SETUP_LOADED build flags (platformio.ini), not a vendored
// TFT_eSPI Setup file. The panel_* helpers below are the only code that
// differs.
//
// Differences from the T-Deck backend:
//  - NO scanline tear-sync: the panel's MISO line is not connected to the
//    ESP32 as a readback path, so readcommand8() is impossible. Flush is a
//    plain push.
//  - The panel SHARES its HSPI bus with the microSD slot (SCK 16 / MOSI 15
//    / MISO 45, SD CS 3), so every panel access takes SPI_LOCK — the same
//    global bus mutex the SD helpers (sd_spi_take) already use everywhere.
//    The radio has FSPI to itself; its wrapper's use of the same mutex just
//    costs a little needless cross-bus serialization.
//
// Backlight: plain LEDC PWM (no pulse-counted chip here), mapped from the
// same persisted 0-16 brightness scale the prefs use.

#if defined(BOARD_HELTEC_V4)

#include <Arduino.h>
#include <SPI.h>
#include <esp_idf_version.h>
#if ESP_IDF_VERSION_MAJOR >= 5
#include "../boards/heltec_lgfx.h"
#include "../boards/core1_job.h"
#else
#include <TFT_eSPI.h>
#endif

#include "display_dev.h"
#include "splash_logo.h"       // generated boot logo bitmap
#include "../boards/board_pins.h"
#include "../meshpunk_sync.h"  // SPI_LOCK/SPI_UNLOCK, SLog

// The SD slot's bus: HSPI (SPI3), shared with the panel. On the ESP-IDF 5
// build this SPIClass is the only one that starts it: panel_begin() hands it
// to LovyanGFX (lgfx::spi::setArduinoSPI), whose init begins it with the
// same pins and uses its bus, and setup() starts the panel before it mounts
// the card. begin() returns at once on a begun SPIClass. On the Arduino 2
// build TFT_eSPI (USE_HSPI_PORT, platformio.ini) starts HSPI with an
// SPIClass of its own.
static SPIClass s_sd_hspi(HSPI);

SPIClass& board_sd_spi(void) {
  s_sd_hspi.begin(16, 45, 15, -1);
  return s_sd_hspi;
}

// R8-EX kit: backlight (LCD_LEDK) = GPIO44, NOT the base-V4 kit's GPIO21 —
// on this board 21 is the shared LCD+touch RESET line (TFT_RST).
#define HELTEC_TFT_BL_PIN   44
#define HELTEC_BL_LEDC_CH   1        // LEDC channel (0 is unused too, but keep clear of libs)
// 44kHz: above the ~20kHz band where backlight switching noise couples into
// the capacitive touch sensor. The fundamental and its odd harmonics are the
// interfering components, so a 5kHz carrier puts 15/25/35kHz into that band.
// wadamesh drives this same GPIO44 backlight at 44kHz. At 8-bit resolution
// this uses 11.3MHz of the LEDC's 80MHz budget.
#define HELTEC_BL_FREQ      44000
#define HELTEC_BL_RES_BITS  8

#if ESP_IDF_VERSION_MAJOR >= 5
static HeltecLgfx lcd;

static void lcd_init_job(void* ok) { *(bool*)ok = lcd.init(); }

// lcd.init() registers the SPI3 bus with the ESP-IDF SPI driver, which
// allocates the bus interrupt on the calling core, so it runs on core 1
// (board_run_on_core1, boards/core1_job.h).
static bool panel_begin(void) {
  bool ok = false;
  lgfx::spi::setArduinoSPI(SPI3_HOST, &s_sd_hspi);   // the card's SPIClass
  board_run_on_core1(lcd_init_job, &ok);
  return ok;
}
static void panel_rotate(uint8_t r) { lcd.setRotation(r); }
static void panel_fill_black(void)  { lcd.fillScreen(0); }
// LV_COLOR_16_SWAP=1: LVGL buffers and the splash bitmap are byte-swapped
// RGB565, pushed as lgfx::swap565_t, which LovyanGFX sends unconverted.
static void panel_push(int x, int y, int w, int h, const uint16_t* px) {
  lcd.pushImage(x, y, w, h, (const lgfx::swap565_t*)px);
}
static void panel_sleep(bool sleep) { lcd.getPanel()->setSleep(sleep); }
#else
static TFT_eSPI tft;

static bool panel_begin(void)       { tft.begin(); return true; }
static void panel_rotate(uint8_t r) { tft.setRotation(r); }
static void panel_fill_black(void)  { tft.fillScreen(TFT_BLACK); }
static void panel_push(int x, int y, int w, int h, const uint16_t* px) {
  tft.startWrite();
  tft.setAddrWindow(x, y, w, h);
  tft.pushColors((uint16_t*)px, w * h, false);
  tft.endWrite();
}
static void panel_sleep(bool sleep) { tft.writecommand(sleep ? 0x10 : 0x11); }
#endif

// Orientation state (contract: display_dev.h). This panel's native
// landscape is rotation 1, same as the T-Deck, so the quarter-turn count
// maps to rotation (1 + o) & 3. Portrait 0/2 is the ST7789's native 240x320
// scan order.
static uint8_t s_orient = 0;
static bool    s_module_video = false;

static uint8_t eff_orient(void) { return s_module_video ? 0 : s_orient; }

static void apply_rotation(void) {
  SPI_LOCK();
  panel_rotate((1 + eff_orient()) & 3);
  panel_fill_black();
  SPI_UNLOCK();
}

void display_dev_set_orientation(uint8_t o) {
  s_orient = o & 3;
  if (!s_module_video) apply_rotation();
}

uint8_t display_dev_orientation(void) { return eff_orient(); }

void display_dev_module_video(bool active) {
  if (active == s_module_video) return;
  s_module_video = active;
  apply_rotation();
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

void display_dev_init(void) {
#if ESP_IDF_VERSION_MAJOR >= 5
  SPI_LOCK();
  bool ok = panel_begin();
  panel_rotate(1);
  panel_fill_black();
  SPI_UNLOCK();
  if (ok) SLog.println("[DISPLAY] ST7789 up (SPI3, 40 MHz write)");
  else    SLog.println("[DISPLAY] FAIL: LovyanGFX init() returned false for the ST7789");
#else
  panel_begin();
  panel_rotate(1);
  panel_fill_black();
#endif
}

// The logo bitmap (splash_logo.h, generated from meshpunk-logo.svg) is
// stored in the flush path's word order, so it goes out exactly like an
// LVGL buffer.
void display_dev_splash(void) {
  SPI_LOCK();
  panel_fill_black();
  panel_push((320 - SPLASH_LOGO_W) / 2, (240 - SPLASH_LOGO_H) / 2,
             SPLASH_LOGO_W, SPLASH_LOGO_H, kSplashLogo);
  SPI_UNLOCK();
}

// Landscape orientations report 320x240, portraits 240x320. Literals on
// purpose — never size anything off TFT_WIDTH/TFT_HEIGHT macros in a
// backend (see display_tdeck.cpp for the collision this avoids).
int display_dev_width(void)  { return (eff_orient() & 1) ? 240 : 320; }
int display_dev_height(void) { return (eff_orient() & 1) ? 320 : 240; }

void display_dev_flush_rect(int x, int y, int w, int h, const uint16_t* px) {
  SPI_LOCK();
  panel_push(x, y, w, h, px);
  SPI_UNLOCK();
}

void display_dev_blit(int x, int y, int w, int h, const uint16_t* px) {
  SPI_LOCK();
  panel_push(x, y, w, h, px);
  SPI_UNLOCK();
}

void display_dev_fill_black(void) {
  SPI_LOCK();
#if ESP_IDF_VERSION_MAJOR >= 5
  panel_fill_black();
#else
  tft.startWrite();
  tft.fillScreen(TFT_BLACK);
  tft.endWrite();
#endif
  SPI_UNLOCK();
}

// Arduino 3 (the ESP-IDF 5 build) attaches LEDC by pin and picks the channel
// and a timer of its own (esp32-hal-ledc.c: a timer already running this
// frequency and resolution, else a free one), so the backlight's 44 kHz
// timer is not the buzzer's (audio_heltec.cpp). Its ledcAttach() refuses a
// pin that is already attached, and setup() calls this more than once
// (main.cpp), so the pin is attached by the first call; nothing detaches it.
// Arduino 2 takes the channel number; channel 1's timer is not channel 2's,
// the buzzer's, and ledcSetup + ledcAttachPin may run again.
#if ESP_IDF_VERSION_MAJOR >= 5
static bool s_bl_attached = false;
#endif

void display_dev_backlight_init(void) {
#if ESP_IDF_VERSION_MAJOR >= 5
  if (s_bl_attached) return;
  s_bl_attached = ledcAttach(HELTEC_TFT_BL_PIN, HELTEC_BL_FREQ, HELTEC_BL_RES_BITS);
  if (!s_bl_attached)
    SLog.println("[DISPLAY] FAIL: LEDC attach for the backlight (GPIO44)");
#else
  ledcSetup(HELTEC_BL_LEDC_CH, HELTEC_BL_FREQ, HELTEC_BL_RES_BITS);
  ledcAttachPin(HELTEC_TFT_BL_PIN, HELTEC_BL_LEDC_CH);
#endif
}

// LEDC PWM has no chip-side state to desync — a plain set is a full reset.
void display_dev_backlight_reset(uint8_t value) {
  display_dev_brightness(value);
}

// SLPIN/SLPOUT. The panel needs 120ms after SLPOUT before it accepts
// further commands (ST7789 datasheet minimum).
void display_dev_sleep(bool sleep) {
  SPI_LOCK();
  panel_sleep(sleep);
  SPI_UNLOCK();
  delay(sleep ? 5 : 120);
}

// value 0-16 (same persisted scale as the T-Deck's 16-level chip): 0 = off,
// 16 = full. Linear duty mapping.
void display_dev_brightness(uint8_t value) {
  if (value > 16) value = 16;
  uint32_t duty = ((uint32_t)value * 255u) / 16u;
#if ESP_IDF_VERSION_MAJOR >= 5
  ledcWrite(HELTEC_TFT_BL_PIN, duty);
#else
  ledcWrite(HELTEC_BL_LEDC_CH, duty);
#endif
}

#endif // BOARD_HELTEC_V4
