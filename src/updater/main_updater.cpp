// main_updater.cpp — MeshPunk updater firmware. Lives in the `updater`
// factory partition of meshpunk_custom_16Mb.csv (envs meshpunk_updater,
// meshpunk_heltec_updater and meshpunk_wio_l2_updater: Arduino 2 in the root
// platformio.ini, ESP-IDF 5 in s3/updater/platformio.ini) and of
// p4/partitions_meshpunk_p4.csv (env meshpunk_p4_updater in
// p4/updater/platformio.ini), and writes a staged app image into the `main`
// (ota_0) partition, then boots it.
//
// Handoff from the main firmware (src/ota_update.cpp): it stages the image on
// the SD card or LittleFS, writes L:/.ota_job and calls
// esp_ota_set_boot_partition() on this partition, which erases otadata; a
// blank otadata boots the factory partition, i.e. this program. Job file:
// text, one key=value per line:
//   path=<S:/... or L:/...>   staged image
//   size=<bytes>
//   sha256=<64 hex>           the image's appended SHA-256
//   tag=<release tag or "file">
//
// Exit paths, each printed to serial and drawn on the panel:
//   job verified  -> image written, otadata -> main, job + file deleted, restart
//   job rejected  -> nothing written, job deleted, main booted if it holds an image
//   no job        -> S:/meshpunk/ota/ scanned for a release -firmware.bin of
//                    this board (SD recovery), else main booted
//   main empty, or rolled back by the bootloader (ESP_OTA_IMG_ABORTED) -> halt
//   write failure -> halt with the job kept: the next boot lands here and retries
//
// Each env extends its board's main env and compiles, besides this file, the
// main build's SD backend (storage/sd_spi.cpp or storage/sd_wio_l2.cpp,
// contract storage/sd_dev.h) and SLog (meshpunk_sync.cpp), plus the board
// layer on the Wio L2 (boards/wio_l2_board.cpp). The panel runs the main
// build's configuration: TFT_eSPI on the T-Deck and Heltec, the LovyanGFX
// device of boards/wio_l2_lgfx.h on the Wio L2. Nothing else comes up: no
// WiFi, no BLE, no input. The S3 boards' ESP-IDF 5 builds are the envs of
// s3/updater/, a project of its own (s3/updater/main/CMakeLists.txt), with
// the same sources per board; there the T-Deck's panel is the LovyanGFX
// device of boards/tdeck_lgfx.h and the Heltec's that of
// boards/heltec_lgfx.h.
//
// The T-Display P4's env builds this file in an ESP-IDF project of its own,
// p4/updater/ (p4/updater/main/CMakeLists.txt), with the board layer
// (boards/tdisplay_p4_board.cpp), the panel backend
// (display/display_tdisplay_p4.cpp), the SDMMC backend
// (storage/sd_tdisplay_p4.cpp) and SLog. Its panel text is drawn here, as
// RGB565 rectangles through display_dev_blit(), from TFT_eSPI's font 2 glyph
// table (lib/TFT_eSPI/Fonts/Font16.c).

#include <Arduino.h>
#include <SPI.h>
#include <FS.h>
#include <LittleFS.h>
#include <Update.h>
#include "driver/gpio.h"
#include "driver/rtc_io.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "mbedtls/sha256.h"
#include <esp_idf_version.h>
#include "boards/board_pins.h"
#include "storage/sd_dev.h"
#include "ota_tag.h"
#if defined(BOARD_WIO_L2)
#include "boards/wio_l2_board.h"
#include "boards/wio_l2_lgfx.h"
#elif defined(BOARD_TDISPLAY_P4)
#include "boards/tdisplay_p4_board.h"
#include "display/display_dev.h"
#include <Fonts/Font16.h>   // widtbl_f16, chrtbl_f16 (the header includes Font16.c)
#elif defined(BOARD_TDECK) && ESP_IDF_VERSION_MAJOR >= 5
#include "boards/tdeck_lgfx.h"
#elif defined(BOARD_HELTEC_V4) && ESP_IDF_VERSION_MAJOR >= 5
#include "boards/heltec_lgfx.h"
#else
#include <TFT_eSPI.h>
#endif

// The chip id in an app image's header (esp_image_header_t.chip_id) for the
// chip this program is built for.
#if CONFIG_IDF_TARGET_ESP32P4
static const uint16_t kChipId     = 0x0012;
static const char*    kChipReason = "not an ESP32-P4 image (chip id)";
#else
static const uint16_t kChipId     = 0x0009;
static const char*    kChipReason = "not an ESP32-S3 image (chip id)";
#endif

static const char*  kJobPath     = "/.ota_job";      // on the assets LittleFS
static const char*  kRecoveryDir = "/meshpunk/ota";  // on the SD card
static const size_t kChunk       = 16384;

// This program's board tag; the main firmware finds it in the updater
// partition and refuses to hand off to an updater built for another board.
static const char kUpdaterTag[] = "MESHPUNK-UPDATER:" MESHPUNK_BOARD_NAME;

static uint8_t  s_buf[kChunk];
static bool     s_sd_mounted = false;

// The main build's panel driver, and its rotation number for the 320 x 240
// landscape the main firmware uses (rotation 0 on the Wio L2: the
// offset_rotation in boards/wio_l2_lgfx.h). The T-Deck's and the Heltec's
// ESP-IDF 5 builds use the LovyanGFX devices of boards/tdeck_lgfx.h and
// boards/heltec_lgfx.h, as those boards' IDF 5 firmware does
// (display/display_tdeck.cpp, display/display_heltec.cpp, rotation 1). The
// T-Display P4 has no driver object: its panel backend is
// display/display_dev.h.
#if defined(BOARD_WIO_L2)
static WioL2Lgfx     tft;
static const uint8_t kLandscape = 0;
#elif defined(BOARD_TDECK) && ESP_IDF_VERSION_MAJOR >= 5
static TDeckLgfx     tft;
static const uint8_t kLandscape = 1;
#elif defined(BOARD_HELTEC_V4) && ESP_IDF_VERSION_MAJOR >= 5
static HeltecLgfx    tft;
static const uint8_t kLandscape = 1;
#elif !defined(BOARD_TDISPLAY_P4)
static TFT_eSPI      tft;
static const uint8_t kLandscape = 1;
#endif

// ── Board bring-up ───────────────────────────────────────────────────────────

#if defined(BOARD_TDECK)

// The SD slot shares the FSPI bus with the panel and the radio; the SD
// backend (storage/sd_spi.cpp) mounts the card on the bus returned here.
SPIClass& board_sd_spi(void) { return SPI; }

static void board_init(void) {
  if (esp_reset_reason() == ESP_RST_DEEPSLEEP) {
    // The main firmware's power-off holds this pad through deep sleep.
    rtc_gpio_hold_dis((gpio_num_t)BOARD_POWERON);
    rtc_gpio_deinit((gpio_num_t)BOARD_POWERON);
  }
  // V3V peripheral rail (panel + SD): cycled off and on so both start from
  // power-on rather than from the state the main firmware left them in at
  // the software reset.
  pinMode(BOARD_POWERON, OUTPUT);
  digitalWrite(BOARD_POWERON, LOW);
  delay(150);
  digitalWrite(BOARD_POWERON, HIGH);
  pinMode(PIN_LORA_CS, OUTPUT);
  digitalWrite(PIN_LORA_CS, HIGH);
  pinMode(PIN_SD_CS, OUTPUT);
  digitalWrite(PIN_SD_CS, HIGH);
  pinMode(PIN_TFT_CS, OUTPUT);
  digitalWrite(PIN_TFT_CS, HIGH);
  pinMode(PIN_SPI_MISO, INPUT_PULLUP);
  SPI.begin(PIN_SPI_SCK, PIN_SPI_MISO, PIN_SPI_MOSI);
  delay(300);   // rail settle before the first peripheral access
}

// Pulse-counted backlight chip on BOARD_BL_PIN: a LOW of 3 ms or more clears
// it, the following HIGH lights it at full brightness.
static void board_backlight_on(void) {
  pinMode(BOARD_BL_PIN, OUTPUT);
  digitalWrite(BOARD_BL_PIN, LOW);
  delay(4);
  digitalWrite(BOARD_BL_PIN, HIGH);
}

#elif defined(BOARD_HELTEC_V4)

#define HELTEC_VEXT_CTRL  40   // P-FET gate: LOW = Vext rail (panel + SD) on
#define HELTEC_TFT_BL_PIN 44
#define HELTEC_BL_LEDC_CH 1

// The SD slot shares the panel's HSPI bus (SCK 16 / MISO 45 / MOSI 15); the
// SD backend (storage/sd_spi.cpp) mounts the card on the bus returned here,
// and on the ESP-IDF 5 build the panel uses it too (ui_init()).
SPIClass& board_sd_spi(void) {
  static SPIClass hspi(HSPI);
  static bool begun = false;
  if (!begun) {
    hspi.begin(16, 45, 15, -1);
    begun = true;
  }
  return hspi;
}

static void board_init(void) {
  if (esp_reset_reason() == ESP_RST_DEEPSLEEP) {
    // The main firmware's power-off holds this pad through deep sleep.
    gpio_hold_dis((gpio_num_t)HELTEC_VEXT_CTRL);
  }
  // Vext rail (panel + SD): cycled off and on so both start from power-on
  // rather than from the state the main firmware left them in at the
  // software reset.
  pinMode(HELTEC_VEXT_CTRL, OUTPUT);
  digitalWrite(HELTEC_VEXT_CTRL, HIGH);
  delay(150);
  digitalWrite(HELTEC_VEXT_CTRL, LOW);
  pinMode(PIN_LORA_CS, OUTPUT);
  digitalWrite(PIN_LORA_CS, HIGH);
  pinMode(PIN_SD_CS, OUTPUT);
  digitalWrite(PIN_SD_CS, HIGH);
  delay(300);   // rail settle before the first peripheral access
  board_sd_spi();
}

// Arduino 3 (ESP-IDF 5 builds) attaches LEDC by pin and picks the channel
// itself; Arduino 2 takes the channel number.
static void board_backlight_on(void) {
#if ESP_IDF_VERSION_MAJOR >= 5
  ledcAttach(HELTEC_TFT_BL_PIN, 44000, 8);
  ledcWrite(HELTEC_TFT_BL_PIN, 255);
#else
  ledcSetup(HELTEC_BL_LEDC_CH, 44000, 8);
  ledcAttachPin(HELTEC_TFT_BL_PIN, HELTEC_BL_LEDC_CH);
  ledcWrite(HELTEC_BL_LEDC_CH, 255);
#endif
}

#elif defined(BOARD_WIO_L2)

// Every switched rail and reset line is a PCA9555 expander output. The main
// firmware's bring-up (wio_l2_board_init, boards/wio_l2_board.h) sets the
// direction and level of all 16 expander lines, pulses the panel's LCD_RST
// and parks SD power off; the SD backend (storage/sd_wio_l2.cpp) switches
// it on to mount. Power-off (power_wio_l2.cpp) holds no pad this program
// uses: its rails are expander outputs and its GPIO0 wake routing is never
// read here.
static void board_init(void) {
  wio_l2_board_init();   // logs its own FAIL line
}

// LP5814 over I2C: register setup, all four channels at full duty.
static void board_backlight_on(void) {
  wio_l2_backlight_init(255);
}

#elif defined(BOARD_TDISPLAY_P4)

// The board layer (boards/tdisplay_p4_board.h) creates the I2C bus, sets the
// XL9535 expander's lines and cycles the rails. It runs once: the panel
// backend's display_dev_init() and the SDMMC backend call it again and get
// the first result.
static void board_init(void) {
  tdp4_board_init();   // logs its own FAIL line
}

// display_dev_brightness() takes 0..16 on both versions of the board. AMOLED:
// the level is a panel register and display_dev_backlight_init() parks the
// unused boost converter. TFT: display_dev_backlight_init() puts the PT4103
// backlight's EN pin on PWM.
static void board_backlight_on(void) {
  display_dev_backlight_init();
  display_dev_brightness(16);
}

#endif

// ── Panel text ───────────────────────────────────────────────────────────────

#if defined(BOARD_TDISPLAY_P4)

// The S3 boards' 320 x 240 layout, centred on the panel backend's native
// landscape (616 x 284 on the AMOLED version, 584 x 270 on the TFT version,
// boards/tdisplay_p4_board.h); ui_init() sets the origin. Everything is drawn
// as RGB565 rectangles through display_dev_blit(), from s_strip: up to
// 320 x 32 pixels.
static int            s_ui_x = 0;
static int            s_ui_y = 0;
static const int      kStripRows = 32;
static const uint16_t kBlack = 0x0000;
static const uint16_t kWhite = 0xFFFF;
static const uint16_t kGreen = 0x07E0;
static uint16_t       s_strip[320 * kStripRows];

// A filled rectangle of the layout, at most 320 pixels wide.
static void ui_fill(int x, int y, int w, int h, uint16_t color) {
  if (w <= 0 || h <= 0 || w > 320) return;
  int rows = h < kStripRows ? h : kStripRows;
  for (int i = 0; i < w * rows; i++) s_strip[i] = color;
  for (int done = 0; done < h; done += kStripRows) {
    int n = (h - done) < kStripRows ? (h - done) : kStripRows;
    display_dev_blit(s_ui_x + x, s_ui_y + y + done, w, n, s_strip);
  }
}

// Text in TFT_eSPI's font 2 (Fonts/Font16.c): 16 rows a glyph, (width + 6) / 8
// bytes a row, the most significant bit left; the width table's value is the
// advance. Each font pixel is scale x scale screen pixels, scale 1 or 2. The
// line is white on black, rendered into s_strip and blitted once; what does
// not fit the 320-pixel layout is cut.
static void ui_text(int x, int y, const char* text, int scale) {
  const int h = chr_hgt_f16 * scale;
  int w = 0;
  for (const char* p = text; *p; p++) {
    uint8_t c = (uint8_t)*p;
    if (c < 32 || c > 127) c = '?';
    w += widtbl_f16[c - 32] * scale;
  }
  if (w > 320 - x) w = 320 - x;
  if (w <= 0 || h > kStripRows) return;
  for (int i = 0; i < w * h; i++) s_strip[i] = kBlack;
  int cx = 0;
  for (const char* p = text; *p && cx < w; p++) {
    uint8_t c = (uint8_t)*p;
    if (c < 32 || c > 127) c = '?';
    const unsigned char* glyph = chrtbl_f16[c - 32];
    const int advance = widtbl_f16[c - 32];
    const int bytes   = (advance + 6) / 8;
    const int cols    = bytes * 8 < advance ? bytes * 8 : advance;
    for (int row = 0; row < chr_hgt_f16; row++) {
      for (int col = 0; col < cols; col++) {
        if (!(glyph[row * bytes + col / 8] & (0x80 >> (col % 8)))) continue;
        for (int sy = 0; sy < scale; sy++) {
          for (int sx = 0; sx < scale; sx++) {
            int px = cx + col * scale + sx;
            if (px < w) s_strip[(row * scale + sy) * w + px] = kWhite;
          }
        }
      }
    }
    cx += advance * scale;
  }
  display_dev_blit(s_ui_x + x, s_ui_y + y, w, h, s_strip);
}

static void ui_init(void) {
  display_dev_init();   // logs its own FAIL line
  s_ui_x = (tdp4_ui_w() - 320) / 2;
  s_ui_y = (tdp4_ui_h() - 240) / 2;
  display_dev_fill_black();
  ui_text(10, 8, "MeshPunk updater", 2);
}

// Six 20 px text rows under the title (rows 0..5).
static void ui_row(int row, const char* text) {
  int y = 48 + row * 20;
  ui_fill(0, y, 320, 20, kBlack);
  ui_text(10, y, text, 1);
}

#else

static void ui_init(void) {
#if defined(BOARD_HELTEC_V4) && ESP_IDF_VERSION_MAJOR >= 5
  // The panel's SPI3 is the card's bus, begun in board_init(): LovyanGFX
  // uses that SPIClass's bus instead of starting SPI3 a second time.
  lgfx::spi::setArduinoSPI(SPI3_HOST, &board_sd_spi());
#endif
  tft.begin();
  tft.setRotation(kLandscape);
  tft.fillScreen(TFT_BLACK);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.setTextDatum(TL_DATUM);
  tft.setTextFont(4);
  tft.drawString("MeshPunk updater", 10, 8);
  tft.setTextFont(2);
}

// Six 20 px text rows under the title (rows 0..5).
static void ui_row(int row, const char* text) {
  int y = 48 + row * 20;
  tft.fillRect(0, y, 320, 20, TFT_BLACK);
  tft.setTextFont(2);
  tft.drawString(text, 10, y);
}

#endif

static void say(int row, const char* text) {
  Serial.printf("[UPD] %s\n", text);
  ui_row(row, text);
}

static void ui_progress(uint32_t done, uint32_t total) {
  const int x = 10, y = 176, w = 300, h = 18;
  int fill = total ? (int)((uint64_t)(w - 2) * done / total) : 0;
#if defined(BOARD_TDISPLAY_P4)
  ui_fill(x, y, w, 1, kWhite);
  ui_fill(x, y + h - 1, w, 1, kWhite);
  ui_fill(x, y, 1, h, kWhite);
  ui_fill(x + w - 1, y, 1, h, kWhite);
  ui_fill(x + 1, y + 1, fill, h - 2, kGreen);
#else
  tft.drawRect(x, y, w, h, TFT_WHITE);
  tft.fillRect(x + 1, y + 1, fill, h - 2, TFT_GREEN);
#endif
  char line[48];
  snprintf(line, sizeof line, "%u / %u KB", (unsigned)(done / 1024), (unsigned)(total / 1024));
  ui_row(5, line);
}

// Loud stop: the three lines stay on the panel and repeat on serial.
static void halt(const char* l1, const char* l2, const char* l3) {
  say(3, l1);
  say(4, l2);
  say(5, l3);
  for (;;) {
    delay(10000);
    Serial.printf("[UPD] halted: %s | %s | %s\n", l1, l2, l3);
  }
}

// ── Files ────────────────────────────────────────────────────────────────────

// Up to four rounds of the SD backend's mount (sd_dev.h: its own clock
// ladder, each attempt logged), 250 ms apart.
static bool sd_mount(void) {
  if (s_sd_mounted) return true;
  for (int attempt = 1; attempt <= 4; attempt++) {
    if (sd_dev_mount()) {
      s_sd_mounted = true;
      Serial.printf("[UPD] SD mounted (attempt %d)\n", attempt);
      return true;
    }
    Serial.printf("[UPD] SD mount attempt %d failed\n", attempt);
    delay(250);
  }
  Serial.println("[UPD] SD mount failed");
  return false;
}

static bool is_sd_path(const String& p)  { return p.startsWith("S:/"); }
static bool is_lfs_path(const String& p) { return p.startsWith("L:/"); }

// "S:/x" and "L:/x" carry the same drive prefixes as the main firmware's
// paths; the bare path starts at the '/'.
static fs::File open_image(const String& path) {
  if (is_sd_path(path)) {
    if (!sd_mount()) return fs::File();
    return sd_dev_fs().open(path.c_str() + 2, FILE_READ);
  }
  if (is_lfs_path(path)) return LittleFS.open(path.c_str() + 2, "r");
  return fs::File();
}

static void remove_image(const String& path) {
  if (is_sd_path(path)) {
    if (sd_mount()) sd_dev_fs().remove(path.c_str() + 2);
  } else if (is_lfs_path(path)) {
    LittleFS.remove(path.c_str() + 2);
  }
}

struct Job {
  bool     present = false;
  String   path;
  uint32_t size = 0;
  String   sha256;
  String   tag;
};

static Job read_job(void) {
  Job j;
  fs::File f = LittleFS.open(kJobPath, "r");
  if (!f) return j;
  while (f.available()) {
    String line = f.readStringUntil('\n');
    line.trim();
    int eq = line.indexOf('=');
    if (eq <= 0) continue;
    String key = line.substring(0, eq);
    String val = line.substring(eq + 1);
    if (key == "path")        j.path = val;
    else if (key == "size")   j.size = (uint32_t)strtoul(val.c_str(), nullptr, 10);
    else if (key == "sha256") j.sha256 = val;
    else if (key == "tag")    j.tag = val;
  }
  f.close();
  j.present = j.path.length() > 0;
  return j;
}

// No job: a release -firmware.bin for this board dropped into S:/meshpunk/ota/
// is installed as a recovery. The first matching name wins.
static String sd_recovery_file(void) {
  if (!sd_mount()) return String();
  fs::File dir = sd_dev_fs().open(kRecoveryDir);
  if (!dir || !dir.isDirectory()) return String();
  String prefix = String("meshpunk-") + MESHPUNK_BOARD_NAME + "-";
  String found;
  for (fs::File e = dir.openNextFile(); e; e = dir.openNextFile()) {
    String name = e.name();
    bool is_dir = e.isDirectory();
    e.close();
    if (!is_dir && name.startsWith(prefix) && name.endsWith("-firmware.bin")) {
      found = String("S:") + kRecoveryDir + "/" + name;
      break;
    }
  }
  dir.close();
  return found;
}

// ── Image checks and the write ───────────────────────────────────────────────

static void to_hex(const uint8_t* in, size_t n, char* out) {
  static const char* digits = "0123456789abcdef";
  for (size_t i = 0; i < n; i++) {
    out[2 * i]     = digits[in[i] >> 4];
    out[2 * i + 1] = digits[in[i] & 15];
  }
  out[2 * n] = 0;
}

// nullptr when the file is an app image for this chip (kChipId) whose appended
// SHA-256 (the last 32 bytes, covering every byte before them) matches, else
// the reason.
// expect_size 0 and an empty expect_sha skip the job cross-checks.
static const char* verify_image(fs::File& f, uint32_t expect_size, const String& expect_sha,
                                uint32_t slot_size) {
  uint32_t size = f.size();
  if (size < 24 + 32) return "file too small for an app image";
  if (expect_size && size != expect_size) return "file size differs from the job";
  if (size > slot_size) return "image larger than the main partition";

  uint8_t hdr[24];
  if (!f.seek(0) || f.read(hdr, sizeof hdr) != sizeof hdr) return "header read failed";
  if (hdr[0] != 0xE9) return "not an ESP32 app image (magic byte)";
  uint16_t chip = (uint16_t)hdr[12] | ((uint16_t)hdr[13] << 8);
  if (chip != kChipId) return kChipReason;
  if (hdr[23] != 1) return "image carries no appended hash";

  mbedtls_sha256_context ctx;
  mbedtls_sha256_init(&ctx);
  mbedtls_sha256_starts(&ctx, 0);
  if (!f.seek(0)) {
    mbedtls_sha256_free(&ctx);
    return "seek failed";
  }
  OtaTagScan tag;
  ota_tag_scan_init(tag, false);
  uint32_t left = size - 32;
  while (left) {
    size_t want = left < kChunk ? left : kChunk;
    if (f.read(s_buf, want) != want) {
      mbedtls_sha256_free(&ctx);
      return "read failed while hashing";
    }
    mbedtls_sha256_update(&ctx, s_buf, want);
    ota_tag_scan_feed(tag, s_buf, want);
    left -= want;
  }
  uint8_t calc[32];
  mbedtls_sha256_finish(&ctx, calc);
  mbedtls_sha256_free(&ctx);
  ota_tag_scan_finish(tag);

  uint8_t tail[32];
  if (f.read(tail, sizeof tail) != sizeof tail) return "digest read failed";
  if (memcmp(calc, tail, sizeof tail) != 0) return "appended SHA-256 mismatch (file corrupt)";

  if (expect_sha.length() == 64) {
    char hex[65];
    to_hex(calc, 32, hex);
    if (!expect_sha.equalsIgnoreCase(hex)) return "SHA-256 differs from the job";
  }

  // Board tag (ota_tag.h): the T-Deck, the Heltec and the Wio L2 are all
  // ESP32-S3 boards, so the tag is the only thing that tells their images
  // apart.
  if (!tag.found) return "image carries no board tag (built before the on-device updater)";
  if (strcmp(tag.slug, MESHPUNK_BOARD_NAME) != 0) {
    static char reason[96];
    snprintf(reason, sizeof reason, "image is for board %s, this is %s", tag.slug, MESHPUNK_BOARD_NAME);
    return reason;
  }
  return nullptr;
}

// Streams the file into the main partition through the Update library, which
// targets the first OTA slot when running from a factory partition, stashes
// the header until the end, and switches otadata to the slot in end().
static const char* write_image(fs::File& f, uint32_t size) {
  const esp_partition_t* target = esp_ota_get_next_update_partition(NULL);
  if (!target || target->subtype != ESP_PARTITION_SUBTYPE_APP_OTA_0)
    return "update target is not the main (ota_0) partition";
  Serial.printf("[UPD] writing %u bytes to %s @0x%06x\n", (unsigned)size, target->label,
                (unsigned)target->address);
  if (!Update.begin(size, U_FLASH)) return Update.errorString();
  if (!f.seek(0)) {
    Update.abort();
    return "seek failed";
  }
  uint32_t done = 0, shown = 0;
  ui_progress(0, size);
  while (done < size) {
    size_t want = (size - done) < kChunk ? (size - done) : kChunk;
    if (f.read(s_buf, want) != want) {
      Update.abort();
      return "read failed while writing";
    }
    if (Update.write(s_buf, want) != want) {
      const char* err = Update.errorString();
      Update.abort();
      return err;
    }
    done += want;
    if (done - shown >= 65536 || done == size) {
      ui_progress(done, size);
      shown = done;
    }
  }
  if (!Update.end()) return Update.errorString();
  return nullptr;
}

// ── Boot the main firmware, or say exactly why not ───────────────────────────

static void boot_main(void) {
  const esp_partition_t* m =
      esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL);
  uint8_t magic = 0;
  if (!m || esp_partition_read(m, 0, &magic, 1) != ESP_OK || magic != 0xE9)
    halt("No firmware in the main partition.",
         "Flash the -merged.bin by USB, or put a release",
         "-firmware.bin in S:/meshpunk/ota/ and restart.");
  esp_ota_img_states_t state;
  if (esp_ota_get_state_partition(m, &state) == ESP_OK && state == ESP_OTA_IMG_ABORTED)
    halt("Main firmware crashed on its first start and",
         "was rolled back by the bootloader.",
         "USB flash, or SD recovery (S:/meshpunk/ota/).");
  esp_err_t err = esp_ota_set_boot_partition(m);
  if (err != ESP_OK)
    halt("Main firmware image failed verification:",
         esp_err_to_name(err),
         "USB flash, or SD recovery (S:/meshpunk/ota/).");
  say(3, "Starting main firmware");
  delay(800);
  esp_restart();
}

// ── Program ──────────────────────────────────────────────────────────────────

void setup() {
  Serial.begin(115200);
  board_init();
  ui_init();
  board_backlight_on();
  Serial.printf("[UPD] MeshPunk updater, board %s (%s)\n", MESHPUNK_BOARD_NAME, kUpdaterTag);
  const esp_partition_t* running = esp_ota_get_running_partition();
  Serial.printf("[UPD] running from %s @0x%06x\n", running ? running->label : "?",
                running ? (unsigned)running->address : 0u);

  bool lfs = LittleFS.begin(false, "/littlefs", 4, "assets");
  if (!lfs) say(0, "LittleFS (assets) mount failed");

  Job job = lfs ? read_job() : Job();
  String path, sha, tag;
  uint32_t size = 0;
  if (job.present) {
    path = job.path;
    size = job.size;
    sha  = job.sha256;
    tag  = job.tag;
    say(0, (String("Update job: ") + tag).c_str());
    say(1, path.c_str());
  } else {
    String rec = sd_recovery_file();
    if (rec.length()) {
      path = rec;
      tag  = "SD recovery";
      say(0, "SD recovery file found");
      say(1, path.c_str());
    }
  }
  if (path.length() == 0) {
    say(0, "No update pending");
    boot_main();
  }

  const esp_partition_t* main_part =
      esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL);
  if (!main_part)
    halt("Partition table has no main (ota_0) slot.", "", "Flash the -merged.bin by USB.");

  fs::File img = open_image(path);
  const char* why = img ? nullptr : "staged file not found";
  if (!why) {
    say(2, "Verifying image...");
    why = verify_image(img, size, sha, main_part->size);
  }
  if (why) {
    if (img) img.close();
    say(2, why);
    say(3, "Nothing was written.");
    if (job.present && lfs) LittleFS.remove(kJobPath);
    delay(3000);
    boot_main();
  }

  say(2, "Image verified, writing main partition");
  uint32_t img_size = img.size();
  why = write_image(img, img_size);
  img.close();
  if (why) {
    say(2, why);
    halt("Write failed, the main partition is incomplete.",
         "Restart to retry this update.",
         "A power cycle is safe: the job is kept.");
  }

  if (job.present && lfs) LittleFS.remove(kJobPath);
  remove_image(path);
  say(3, "Update complete, restarting");
  delay(2000);
  esp_restart();
}

void loop() {
  delay(1000);
}
