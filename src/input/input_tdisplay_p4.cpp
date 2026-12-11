// input_tdisplay_p4.cpp — LilyGo T-Display P4 input backend (contract:
// input_dev.h).
//
// Touch-first board, like the Heltec and the Wio L2: a capacitive touch
// controller (10 points) on the shared I2C bus (tdisplay_p4_board.h), the
// GT9895 on the AMOLED version and the HI8561 panel driver's own on the TFT
// version (tdp4_panel(), the HI8561 section below), and the BOOT button on
// GPIO35, the board's only button, as the input-mode (aux) button that
// cycles the shared touch mode; touch selects. No trackball.
// LilyGo's keyboard expansion (a TCA8418 scanner on its own I2C bus, the
// keyboard section below) is probed at init: attached, it is the keyboard;
// absent, the on-screen keyboard and the touch pads carry text and games.
//
// GT9895 protocol (rung 3 of the bring-up ladder, p4/main/rung3_touch.c —
// LilyGo's cpp_bus_driver gt9895 driver cross-checked against the mainline
// Linux goodix_berlin driver, hardware-tested on this board):
//  - address 0x5D at 400 kHz; registers are 32-bit addresses sent
//    big-endian.
//  - firmware info block at 0x00010014, 28 bytes, 16-bit byte-sum checksum
//    little-endian in its last 2 bytes, carrying the ASCII product id "9895"
//    (its offset differs by one byte between the two sources, so the block
//    is scanned for it).
//  - runtime info block at 0x00010070, variable length (read_runtime_info),
//    carries the touch-data, command and firmware-buffer addresses. On this
//    unit: touch data 0x10308, command 0x10174, firmware buffer 0x13D80.
//  - touch frame at the touch-data address: 8-byte head (checksum in bytes
//    6-7; byte 0 bit 7 = touch event; byte 2 low nibble = contact count) + 8
//    bytes per contact + a 2-byte checksum over the contact block. Per
//    contact: byte 0 high nibble = id, low nibble = type; bytes 2-3 = x LE,
//    4-5 = y LE, 6-7 = w (Linux goodix_berlin reports it as touch major). A
//    one-byte 0x00 write to the frame's first byte acknowledges the frame.
//  - real-time commands (gt_command) go to the command address; the stored
//    configuration moves through the firmware buffer (gt_cfg_read /
//    gt_cfg_write). Its packages 0x64 and 0x65 are grip-rejection zones over
//    the UI's left corners; touch_corner_zones_off clears them after every
//    controller reset.
//  - raw coordinate space 1080x2400 (the controller's runtime info misc
//    section and its configuration package 0x08); this
//    backend takes x across the panel's short axis from its left edge and y
//    along the long axis from its top. Tools/Touch Test shows the raw frame
//    next to the mapped point.
//  - reset: TOUCH_RST (expander IO3) low 30 ms, high 100 ms. INT (expander
//    IO4) is unused — reads are polled from LVGL's indev timer.

#if defined(BOARD_TDISPLAY_P4)

#include <Arduino.h>
#include <string.h>
#include "driver/i2c_master.h"

#include "input_dev.h"
#include "../boards/board_pins.h"          // PIN_BOOT_BTN
#include "../boards/tdisplay_p4_board.h"   // bus, expander lines, panel geometry
#include "../display/display_dev.h"        // display_dev_orient_point
#include "../meshpunk_sync.h"              // SLog

#define GT9895_ADDR        0x5D
#define GT_REG_FW_INFO     0x00010014u
#define GT_REG_RUNTIME     0x00010070u
#define GT_MAX_CONTACTS    10
#define GT_HEAD_LEN        8
#define GT_CONTACT_LEN     8
#define GT_FRAME_MAX       (GT_HEAD_LEN + GT_MAX_CONTACTS * GT_CONTACT_LEN + 2)
// First read of a frame: the header, two contacts and the checksum that
// follows them when the frame has at most two contacts (LilyGo's
// cpp_bus_driver gt9895 kInitialReportSize). Larger frames read the rest
// separately.
#define GT_FIRST_READ      (GT_HEAD_LEN + 2 * GT_CONTACT_LEN + 2)
#define GT_READ_ATTEMPTS   2
#define GT_RI_MIN          (2 + 16 + 10 + 4 + 5 + 52 + 2)
#define GT_RI_MAX          1024
#define GT_CMD_DATA_MAX    16
// Raw coordinate range: the controller's runtime info misc section and its
// configuration package 0x08 both carry 1080 x 2400.
#define GT_RAW_W           1080
#define GT_RAW_H           2400
// One I2C transfer, the 4 address bytes included (Linux goodix_brl_i2c.c
// I2C_MAX_TRANSFER_SIZE).
#define GT_I2C_CHUNK       256
// Stored configuration (gt_cfg_read / gt_cfg_write): a 64-byte head and a
// body of at most 4096 bytes, moved through the controller's firmware
// buffer.
#define GT_CFG_HEAD_LEN        64
#define GT_CFG_BODY_MAX        4096
#define GT_CFG_CMD_WRITE_START 0x04
#define GT_CFG_CMD_WRITE       0x05
#define GT_CFG_CMD_WRITE_EXIT  0x06
#define GT_CFG_CMD_READ_START  0x07
#define GT_CFG_CMD_READ_EXIT   0x08
#define GT_CFG_STATE_POLLS     20
#define GT_CFG_STATE_POLL_MS   20
#define GT_CFG_PKG_TOP_LEFT    0x64
#define GT_CFG_PKG_BOTTOM_LEFT 0x65

// ── BOOT button ─────────────────────────────────────────────────────────────
// The input-mode button: a press is consumed by input_dev_aux_btn_take
// (loop()'s mode dispatcher, and the ELF input task during a module run).
// ISR-per-edge with a debounce window, as on the Heltec and the Wio L2.
#define BTN_DEBOUNCE_MS 180

static volatile bool s_aux_pending = false;

static void IRAM_ATTR ISR_boot_btn() {
  static uint32_t last_ms = 0;
  uint32_t now = millis();
  if (now - last_ms < BTN_DEBOUNCE_MS) return;
  last_ms = now;
  s_aux_pending = true;
}

// ── Capabilities ───────────────────────────────────────────────────────────
// The keyboard expansion is probed in input_dev_init (kbd_init below) and,
// while none was found, once a second by the keyboard poll. s_kbd_present:
// its bus and device handles exist. s_kbd_gone: its scanner stopped
// answering (unplugged, switched off); the poll sets it up again when it
// answers. A keyboard is attached while the first is true and the second
// false.
static bool s_kbd_present = false;
static bool s_kbd_gone    = false;

bool input_dev_has_keyboard(void)      { return s_kbd_present && !s_kbd_gone; }
bool input_dev_has_trackball(void)     { return false; }
bool input_dev_has_touch(void)         { return true; }
bool input_dev_has_kbd_backlight(void) { return s_kbd_present && !s_kbd_gone; }

// ── GT9895 ─────────────────────────────────────────────────────────────────
static i2c_master_dev_handle_t s_gt = NULL;
static uint32_t s_touch_addr   = 0;
static uint32_t s_cmd_addr     = 0;
static uint16_t s_cmd_max_len  = 0;
static uint32_t s_fw_buf_addr  = 0;   // the controller's firmware buffer (configuration transfers)
static uint16_t s_fw_buf_max   = 0;
static bool     s_touch_ready  = false;
static bool     s_read_failing = false;

static bool gt_read(uint32_t reg, uint8_t* buf, size_t len) {
  uint8_t addr[4] = { (uint8_t)(reg >> 24), (uint8_t)(reg >> 16),
                      (uint8_t)(reg >> 8),  (uint8_t)reg };
  return i2c_master_transmit_receive(s_gt, addr, sizeof(addr), buf, len, 100) == ESP_OK;
}

static bool gt_write_byte(uint32_t reg, uint8_t val) {
  uint8_t buf[5] = { (uint8_t)(reg >> 24), (uint8_t)(reg >> 16),
                     (uint8_t)(reg >> 8),  (uint8_t)reg, val };
  return i2c_master_transmit(s_gt, buf, sizeof(buf), 100) == ESP_OK;
}

// Multi-byte write in transfers of at most GT_I2C_CHUNK bytes; the register
// address advances with the data.
static bool gt_write(uint32_t reg, const uint8_t* data, size_t len) {
  uint8_t buf[GT_I2C_CHUNK];
  size_t off = 0;
  while (off < len) {
    size_t n = len - off;
    if (n > sizeof(buf) - 4) n = sizeof(buf) - 4;
    const uint32_t a = reg + off;
    buf[0] = (uint8_t)(a >> 24);
    buf[1] = (uint8_t)(a >> 16);
    buf[2] = (uint8_t)(a >> 8);
    buf[3] = (uint8_t)a;
    memcpy(buf + 4, data + off, n);
    if (i2c_master_transmit(s_gt, buf, n + 4, 100) != ESP_OK) return false;
    off += n;
  }
  return true;
}

// 16-bit little-endian byte-sum checksum over a block whose last 2 bytes
// hold the stored sum.
static bool sum16_ok(const uint8_t* b, size_t len) {
  uint16_t sum = 0;
  for (size_t i = 0; i < len - 2; i++) sum += b[i];
  return sum == (uint16_t)(b[len - 2] | (b[len - 1] << 8));
}

static uint16_t rd_le16(const uint8_t* p) {
  return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t rd_le32(const uint8_t* p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// Runtime info block at GT_REG_RUNTIME, parsed the way LilyGo's
// cpp_bus_driver gt9895 driver and the mainline Linux goodix_berlin driver
// do: u16 length (of the whole block), a 16-byte version section (config id
// u32 at +4, config version at +8), a 10-byte feature section (u16 words:
// frequency hopping, calibration, gesture, side touch, stylus), 4 bytes
// (drive, sense, button and force channel counts), five arrays (a count
// byte, then that many u16 elements: active scan rates, mutual frequencies,
// self TX frequencies, self RX frequencies, stylus frequencies), the misc
// section (command address u32 at +0, command max length u16 at +4, touch
// data address u32 at +44, touch head length u16 at +48, contact length u16
// at +50), and a u16 checksum over everything before it. The raw block and
// the fields are logged.
static bool read_runtime_info(void) {
  uint8_t lb[2];
  if (!gt_read(GT_REG_RUNTIME, lb, sizeof(lb))) {
    SLog.println("[TOUCH] FAIL: runtime info length read");
    return false;
  }
  const size_t len = rd_le16(lb);
  if (len < GT_RI_MIN || len > GT_RI_MAX) {
    SLog.printf("[TOUCH] FAIL: runtime info length %u\n", (unsigned)len);
    return false;
  }
  static uint8_t ri[GT_RI_MAX];
  if (!gt_read(GT_REG_RUNTIME, ri, len)) {
    SLog.println("[TOUCH] FAIL: runtime info read");
    return false;
  }
  SLog.printf("[TOUCH] runtime info raw (%u):", (unsigned)len);
  for (size_t i = 0; i < len; i++) SLog.printf(" %02X", ri[i]);
  SLog.println();
  if (!sum16_ok(ri, len)) {
    SLog.println("[TOUCH] FAIL: runtime info checksum");
    return false;
  }
  static const char* const k_arrays[5] = {
    "active scan rates", "mutual frequencies", "self TX frequencies",
    "self RX frequencies", "stylus frequencies"
  };
  const size_t end = len - 2;
  size_t off = 2;
  SLog.printf("[TOUCH] config id 0x%08lX version %u\n",
              (unsigned long)rd_le32(ri + off + 4), ri[off + 8]);
  off += 16;
  SLog.printf("[TOUCH] features: hopping 0x%04X calibration 0x%04X gesture 0x%04X side touch 0x%04X stylus 0x%04X\n",
              rd_le16(ri + off), rd_le16(ri + off + 2), rd_le16(ri + off + 4),
              rd_le16(ri + off + 6), rd_le16(ri + off + 8));
  off += 10;
  SLog.printf("[TOUCH] channels: drive %u sense %u button %u force %u\n",
              ri[off], ri[off + 1], ri[off + 2], ri[off + 3]);
  off += 4;
  for (int a = 0; a < 5; a++) {
    if (off + 1 > end) {
      SLog.printf("[TOUCH] FAIL: runtime info ends inside array %d\n", a);
      return false;
    }
    const uint8_t n = ri[off++];
    if (off + (size_t)n * 2 > end) {
      SLog.printf("[TOUCH] FAIL: runtime info ends inside array %d\n", a);
      return false;
    }
    SLog.printf("[TOUCH] %s (%u):", k_arrays[a], n);
    for (uint8_t k = 0; k < n; k++) SLog.printf(" %u", rd_le16(ri + off + k * 2));
    SLog.println();
    off += (size_t)n * 2;
  }
  if (off + 52 > end) {
    SLog.printf("[TOUCH] FAIL: runtime info misc section at +%u does not fit\n", (unsigned)off);
    return false;
  }
  const uint16_t head_len    = rd_le16(ri + off + 48);
  const uint16_t contact_len = rd_le16(ri + off + 50);
  s_cmd_addr    = rd_le32(ri + off);
  s_cmd_max_len = rd_le16(ri + off + 4);
  s_fw_buf_addr = rd_le32(ri + off + 18);
  s_fw_buf_max  = rd_le16(ri + off + 22);
  s_touch_addr  = rd_le32(ri + off + 44);
  SLog.printf("[TOUCH] misc at +%u: command 0x%05lX (max %u), fw buffer 0x%05lX (max %u), touch data 0x%05lX (head %u, contact %u)\n",
              (unsigned)off, (unsigned long)s_cmd_addr, s_cmd_max_len,
              (unsigned long)s_fw_buf_addr, s_fw_buf_max,
              (unsigned long)s_touch_addr, head_len, contact_len);
  if (head_len != GT_HEAD_LEN || contact_len != GT_CONTACT_LEN ||
      s_cmd_addr == 0 || s_cmd_max_len < 6 || s_fw_buf_addr == 0 ||
      s_fw_buf_max < GT_CFG_HEAD_LEN + 6 || s_touch_addr == 0) {
    SLog.println("[TOUCH] FAIL: runtime info misc section values");
    return false;
  }
  return true;
}

// GT9895 real-time command, sent the way LilyGo's cpp_bus_driver gt9895
// driver sends one: the packet 00 00 <len> <cmd> <data...> <sum16 LE>
// (len = 4 + data length; the sum covers len, cmd and data) written to the
// command address, then the 2 bytes there polled every 1 ms with byte 1 as
// the reply: 0x80 accepted (followed by a 40 ms wait), 0x00 or 0x02 busy
// (poll again), 0x03 buffer overflow (10 ms, then send again), anything else
// sends again. Up to 6 sends of up to 6 polls each.
#define GT_CMD_SENDS  6
#define GT_CMD_POLLS  6

static bool gt_command(uint8_t cmd, const uint8_t* data, int n) {
  uint8_t last = 0xFF;
  if (!s_gt || s_cmd_addr == 0 || n < 0 || n > GT_CMD_DATA_MAX || (n > 0 && !data) ||
      6 + n > (int)s_cmd_max_len) {
    SLog.printf("[TOUCH] cmd 0x%02X refused: %d data bytes, command max %u\n",
                cmd, n, s_cmd_max_len);
    return false;
  }
  uint8_t pkt[4 + 6 + GT_CMD_DATA_MAX];
  pkt[0] = (uint8_t)(s_cmd_addr >> 24);
  pkt[1] = (uint8_t)(s_cmd_addr >> 16);
  pkt[2] = (uint8_t)(s_cmd_addr >> 8);
  pkt[3] = (uint8_t)s_cmd_addr;
  pkt[4] = 0x00;
  pkt[5] = 0x00;
  pkt[6] = (uint8_t)(4 + n);
  pkt[7] = cmd;
  if (n > 0) memcpy(pkt + 8, data, n);
  uint16_t sum = 0;
  for (int i = 6; i < 8 + n; i++) sum += pkt[i];
  pkt[8 + n] = (uint8_t)sum;
  pkt[9 + n] = (uint8_t)(sum >> 8);

  for (int send = 1; send <= GT_CMD_SENDS; send++) {
    if (i2c_master_transmit(s_gt, pkt, 10 + n, 100) != ESP_OK) {
      SLog.printf("[TOUCH] cmd 0x%02X: i2c write failed (send %d)\n", cmd, send);
      return false;
    }
    for (int poll = 1; poll <= GT_CMD_POLLS; poll++) {
      delay(1);
      uint8_t r[2];
      if (!gt_read(s_cmd_addr, r, sizeof(r))) {
        SLog.printf("[TOUCH] cmd 0x%02X: i2c read failed (send %d, poll %d)\n", cmd, send, poll);
        return false;
      }
      last = r[1];
      if (last == 0x80) {
        delay(40);
        return true;
      }
      if (last == 0x00 || last == 0x02) continue;
      if (last == 0x03) delay(10);
      break;
    }
  }
  SLog.printf("[TOUCH] cmd 0x%02X NOT accepted, last reply 0x%02X\n", cmd, last);
  return false;
}

// ── Stored configuration ───────────────────────────────────────────────────
// The sequences of the Linux goodix_berlin driver (brl_read_config /
// brl_send_config). Read: command 0x07, then the controller copies its
// configuration into the firmware buffer — a 64-byte head (u8-sum checksum
// in its last 2 bytes; body length u16 at +59) and the body: packages
// [length][id][data...], the length counting its own 2 header bytes, closed
// by a u32 LE checksum that is the sum of the body's u16 LE words; command
// 0x08 ends the read. Write: command 0x04, the bytes into the buffer, a read
// back, command 0x05 to apply, command 0x06 to end. After each command the
// state byte (command address byte 0) turns 0x80. The write goes to RAM: a
// controller reset reloads the flash configuration.
static uint8_t s_cfg[GT_CFG_HEAD_LEN + GT_CFG_BODY_MAX];

static bool gt_cfg_state_ok(void) {
  for (int i = 0; i < GT_CFG_STATE_POLLS; i++) {
    uint8_t st[2];
    if (gt_read(s_cmd_addr, st, sizeof(st)) && st[0] == 0x80) return true;
    delay(GT_CFG_STATE_POLL_MS);
  }
  return false;
}

static uint32_t cfg_body_sum(const uint8_t* body, size_t len) {
  uint32_t s = 0;
  for (size_t i = 0; i + 1 < len - 4; i += 2) s += rd_le16(body + i);
  return s;
}

// Reads the configuration into s_cfg. Returns NULL and sets *total (head +
// body length) on success, else the stage that failed. The read is always
// ended.
static const char* gt_cfg_read(size_t* total) {
  if (!gt_command(GT_CFG_CMD_READ_START, NULL, 0)) return "read start command";
  const char* fail = gt_cfg_state_ok() ? NULL : "read start state";
  if (!fail) {
    fail = "head";
    for (int a = 0; a < 5 && fail; a++) {
      if (gt_read(s_fw_buf_addr, s_cfg, GT_CFG_HEAD_LEN) && sum16_ok(s_cfg, GT_CFG_HEAD_LEN)) fail = NULL;
      else delay(GT_CFG_STATE_POLL_MS);
    }
  }
  size_t body_len = 0;
  if (!fail) {
    body_len = rd_le16(s_cfg + 59);
    if (body_len < 6 || body_len > GT_CFG_BODY_MAX ||
        GT_CFG_HEAD_LEN + body_len > s_fw_buf_max) fail = "body length";
  }
  for (size_t off = 0; !fail && off < body_len; off += GT_I2C_CHUNK) {
    size_t n = body_len - off;
    if (n > GT_I2C_CHUNK) n = GT_I2C_CHUNK;
    if (!gt_read(s_fw_buf_addr + GT_CFG_HEAD_LEN + off, s_cfg + GT_CFG_HEAD_LEN + off, n)) fail = "body read";
  }
  if (!fail && cfg_body_sum(s_cfg + GT_CFG_HEAD_LEN, body_len) !=
               rd_le32(s_cfg + GT_CFG_HEAD_LEN + body_len - 4)) fail = "body checksum";
  const bool ended = gt_command(GT_CFG_CMD_READ_EXIT, NULL, 0) && gt_cfg_state_ok();
  if (!fail && !ended) fail = "read exit";
  if (!fail) *total = GT_CFG_HEAD_LEN + body_len;
  return fail;
}

// Writes `total` bytes of s_cfg (head + body) to the controller. Returns
// NULL on success, else the stage that failed. The write is always ended.
static const char* gt_cfg_write(size_t total) {
  if (!gt_command(GT_CFG_CMD_WRITE_START, NULL, 0)) return "write start command";
  const char* fail = gt_cfg_state_ok() ? NULL : "write start state";
  if (!fail && !gt_write(s_fw_buf_addr, s_cfg, total)) fail = "buffer write";
  uint8_t back[GT_I2C_CHUNK];
  for (size_t off = 0; !fail && off < total; off += sizeof(back)) {
    size_t n = total - off;
    if (n > sizeof(back)) n = sizeof(back);
    if (!gt_read(s_fw_buf_addr + off, back, n) || memcmp(back, s_cfg + off, n) != 0) fail = "read back";
  }
  if (!fail && !(gt_command(GT_CFG_CMD_WRITE, NULL, 0) && gt_cfg_state_ok())) fail = "write command";
  const bool ended = gt_command(GT_CFG_CMD_WRITE_EXIT, NULL, 0) && gt_cfg_state_ok();
  if (!fail && !ended) fail = "write exit";
  if (!fail) delay(100);   // brl_send_config waits 100 ms after a successful send
  return fail;
}

// Packages 0x64 and 0x65 of this panel's configuration (head: panel XTC,
// project CTD2140, config id 0x650BFC22) are grip-rejection zones over the
// UI's top-left and bottom-left corners, byte 0 of each the enable flag.
// Set, a touch there is posted as zero-contact 0x84 frames for its whole
// duration and most corner taps never get a coordinate; cleared, every
// corner tap is reported (40 taps per state measured). The flash
// configuration has both set and is reloaded at every reset — the controller
// resets itself about every 10 minutes while idle — so the flags are cleared
// after every reset: from touch_init and from the post-reset frame in
// input_dev_touch_read_multi. Read-modify-write keeps the controller's own
// edits to the other packages.
static void touch_corner_zones_off(void) {
  size_t total = 0;
  const char* fail = gt_cfg_read(&total);
  if (fail) {
    SLog.printf("[TOUCH] FAIL: corner zones: config %s\n", fail);
    return;
  }
  uint8_t* body = s_cfg + GT_CFG_HEAD_LEN;
  const size_t body_len = total - GT_CFG_HEAD_LEN;
  int was_tl = -1, was_bl = -1;
  size_t off = 0;
  while (off + 2 <= body_len - 4) {
    const uint8_t ln = body[off], id = body[off + 1];
    if (ln < 2 || off + ln > body_len - 4) break;
    if (ln >= 3 && id == GT_CFG_PKG_TOP_LEFT)    { was_tl = body[off + 2]; body[off + 2] = 0; }
    if (ln >= 3 && id == GT_CFG_PKG_BOTTOM_LEFT) { was_bl = body[off + 2]; body[off + 2] = 0; }
    off += ln;
  }
  if (was_tl < 0 || was_bl < 0) {
    SLog.printf("[TOUCH] FAIL: corner zones: packages 0x64/0x65 not found (%d/%d)\n", was_tl, was_bl);
    return;
  }
  if (was_tl == 0 && was_bl == 0) {
    SLog.println("[TOUCH] corner zones already off");
    return;
  }
  const uint32_t sum = cfg_body_sum(body, body_len);
  body[body_len - 4] = (uint8_t)sum;
  body[body_len - 3] = (uint8_t)(sum >> 8);
  body[body_len - 2] = (uint8_t)(sum >> 16);
  body[body_len - 1] = (uint8_t)(sum >> 24);
  fail = gt_cfg_write(total);
  if (fail) SLog.printf("[TOUCH] FAIL: corner zones: config %s\n", fail);
  else SLog.printf("[TOUCH] corner zones off (0x64 %d -> 0, 0x65 %d -> 0)\n", was_tl, was_bl);
}

static bool gt_touch_init(void) {
  if (!tdp4_board_ready()) {
    SLog.println("[TOUCH] no controller: board layer not up");
    return false;
  }
  if (!tdp4_exp_set(TDP4_IO_TOUCH_RST, false)) {
    SLog.println("[TOUCH] FAIL: expander write (reset low)");
    return false;
  }
  delay(30);
  if (!tdp4_exp_set(TDP4_IO_TOUCH_RST, true)) {
    SLog.println("[TOUCH] FAIL: expander write (reset high)");
    return false;
  }
  delay(100);

  i2c_device_config_t dev_cfg = {};
  dev_cfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
  dev_cfg.device_address = GT9895_ADDR;
  dev_cfg.scl_speed_hz = 400000;
  if (i2c_master_bus_add_device(tdp4_i2c_bus(), &dev_cfg, &s_gt) != ESP_OK) {
    s_gt = NULL;
    SLog.println("[TOUCH] FAIL: device add");
    return false;
  }

  uint8_t fw[28];
  if (!gt_read(GT_REG_FW_INFO, fw, sizeof(fw))) {
    SLog.println("[TOUCH] FAIL: firmware info read (no GT9895 at 0x5D?)");
    return false;
  }
  if (!sum16_ok(fw, sizeof(fw))) {
    SLog.println("[TOUCH] FAIL: firmware info checksum");
    return false;
  }
  int id_at = -1;
  for (size_t i = 0; i + 4 <= sizeof(fw) - 2; i++) {
    if (memcmp(&fw[i], "9895", 4) == 0) { id_at = (int)i; break; }
  }
  if (id_at < 0) {
    SLog.println("[TOUCH] FAIL: no \"9895\" product id in the firmware info block");
    return false;
  }

  if (!read_runtime_info()) return false;
  touch_corner_zones_off();

  s_touch_ready = true;
  SLog.printf("[TOUCH] GT9895 up: id at fw-info +%d, touch data @0x%05lX, command @0x%05lX (max %u), raw %dx%d -> UI %dx%d\n",
              id_at, (unsigned long)s_touch_addr, (unsigned long)s_cmd_addr, s_cmd_max_len,
              GT_RAW_W, GT_RAW_H, tdp4_ui_w(), tdp4_ui_h());
  return true;
}

// ── HI8561 touch (TFT version) ──────────────────────────────────────────────
// The touch controller in the TFT panel's HI8561 driver chip, read the way
// LilyGo's cpp_bus_driver hi8561_touch driver reads it (Lewis He's SensorLib
// TouchDrvHI8561 reads the same addresses):
//  - address 0x68 at 400 kHz; it answers only after the panel is
//    initialised (display_dev_init runs before input_dev_init).
//  - memory read: write F3, the 32-bit address big-endian, 03, then a
//    repeated-start read.
//  - after a reset (TOUCH_RST low 10 ms, high, 100 ms) the u16 at 0x20011000
//    reads 0xA55A once the controller has set up its section tables; the u16
//    at 0x200110CC counts the ESRAM sections, whose table at 0x200110D0 holds
//    8 bytes per section (u32 address, u32 length, both little-endian);
//    section 1 is the touch report, inside the 4 KB at 0x20011000.
//  - touch report: byte 0 = contacts (at most 10), byte 1 = sequence,
//    byte 2 = gesture, then 10 slots of 5 bytes: x u16 big-endian, y u16
//    big-endian, pressure. x = y = 0xFFFF is an empty slot; FF FF FF FF 00
//    is an edge mark, counted in byte 0 without a point. A read returns the
//    live state; nothing is acknowledged.
//  - x runs across the panel's short axis (0-539) and y along its long axis
//    (0-1167): panel pixels, as LilyGo's driver and the Launcher take them.
//  - after a reset released outside this backend (tdp4_touch_reset_release:
//    the standby wake) the next read runs this init again.
#define HI_ADDR            0x68
#define HI_ERAM            0x20011000u
#define HI_ERAM_SIZE       4096u
#define HI_READY           0xA55Au
#define HI_READY_POLLS     25
#define HI_READY_POLL_MS   2
#define HI_ESRAM_COUNT     0x200110CCu
#define HI_ESRAM_TABLE     0x200110D0u
#define HI_ESRAM_MAX       10
#define HI_REPORT_SECTION  1
#define HI_HEAD_LEN        3
#define HI_SLOTS           10
#define HI_SLOT_LEN        5
#define HI_REPORT_LEN      (HI_HEAD_LEN + HI_SLOTS * HI_SLOT_LEN)
#define HI_RAW_W           TDP4_TFT_PANEL_W
#define HI_RAW_H           TDP4_TFT_PANEL_H

static i2c_master_dev_handle_t s_hi        = NULL;
static uint32_t                s_hi_report = 0;   // touch report address
static uint32_t                s_hi_resets = 0;   // tdp4_touch_reset_count() at the last init

static bool hi_read(uint32_t addr, uint8_t* buf, size_t len) {
  const uint8_t cmd[6] = { 0xF3, (uint8_t)(addr >> 24), (uint8_t)(addr >> 16),
                           (uint8_t)(addr >> 8), (uint8_t)addr, 0x03 };
  return i2c_master_transmit_receive(s_hi, cmd, sizeof(cmd), buf, len, 100) == ESP_OK;
}

static bool hi_touch_init(void) {
  s_touch_ready = false;
  s_hi_resets = tdp4_touch_reset_count();
  if (!tdp4_exp_set(TDP4_IO_TOUCH_RST, false)) {
    SLog.println("[TOUCH] FAIL: expander write (reset low)");
    return false;
  }
  delay(10);
  if (!tdp4_exp_set(TDP4_IO_TOUCH_RST, true)) {
    SLog.println("[TOUCH] FAIL: expander write (reset high)");
    return false;
  }
  delay(100);

  if (!s_hi) {
    i2c_device_config_t dev_cfg = {};
    dev_cfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    dev_cfg.device_address = HI_ADDR;
    dev_cfg.scl_speed_hz = 400000;
    if (i2c_master_bus_add_device(tdp4_i2c_bus(), &dev_cfg, &s_hi) != ESP_OK) {
      s_hi = NULL;
      SLog.println("[TOUCH] FAIL: device add");
      return false;
    }
  }

  uint8_t b[8];
  uint16_t ready = 0;
  for (int i = 0; i < HI_READY_POLLS; i++) {
    if (!hi_read(HI_ERAM, b, 2)) {
      SLog.println("[TOUCH] FAIL: HI8561 touch controller not answering at 0x68");
      return false;
    }
    ready = rd_le16(b);
    if (ready == HI_READY) break;
    delay(HI_READY_POLL_MS);
  }
  if (ready != HI_READY) {
    SLog.printf("[TOUCH] FAIL: HI8561 section tables not ready (0x%04X at 0x%08lX)\n",
                ready, (unsigned long)HI_ERAM);
    return false;
  }
  if (!hi_read(HI_ESRAM_COUNT, b, 2)) {
    SLog.println("[TOUCH] FAIL: HI8561 section count read");
    return false;
  }
  const uint16_t sections = rd_le16(b);
  if (sections <= HI_REPORT_SECTION || sections > HI_ESRAM_MAX) {
    SLog.printf("[TOUCH] FAIL: HI8561 section count %u\n", sections);
    return false;
  }
  if (!hi_read(HI_ESRAM_TABLE + HI_REPORT_SECTION * 8, b, 8)) {
    SLog.println("[TOUCH] FAIL: HI8561 section table read");
    return false;
  }
  const uint32_t addr = rd_le32(b), len = rd_le32(b + 4);
  if (addr < HI_ERAM || addr > HI_ERAM + HI_ERAM_SIZE - HI_REPORT_LEN || len < HI_REPORT_LEN) {
    SLog.printf("[TOUCH] FAIL: HI8561 report section 0x%08lX, %lu bytes\n",
                (unsigned long)addr, (unsigned long)len);
    return false;
  }
  s_hi_report = addr;
  s_touch_ready = true;
  SLog.printf("[TOUCH] HI8561 up: report @0x%08lX (%lu bytes), raw %dx%d -> UI %dx%d\n",
              (unsigned long)addr, (unsigned long)len, HI_RAW_W, HI_RAW_H,
              tdp4_ui_w(), tdp4_ui_h());
  return true;
}

// The detected panel's touch controller (tdp4_panel()).
static bool touch_init(void) {
  if (!tdp4_board_ready()) {
    SLog.println("[TOUCH] no controller: board layer not up");
    return false;
  }
  switch (tdp4_panel()) {
    case TDP4_PANEL_AMOLED: return gt_touch_init();
    case TDP4_PANEL_TFT:    return hi_touch_init();
    default:
      SLog.println("[TOUCH] no controller: the board's panel check found no panel");
      return false;
  }
}

// ── Keyboard expansion (LilyGo T-Display-P4-Keyboard) ──────────────────────
// Accessory on the 2x8 GPIO expansion header and the two QWIIC sockets (P4
// V1.0 schematic: CNC2 = SDA 46 / SCL 45, CNC3 = INT 48 / backlight 47;
// keyboard schematic V1.1): a TCA8418 keypad scanner and an XL9555
// expander on their own I2C bus ("I2C port 3" in LilyGo's
// lilygo_device_driver, v1 keyboard_expansion_config.h), run by the P4's HP
// I2C controller 0 (tdisplay_p4_board.h: the board bus is on the LP
// controller, the codec on HP controller 1), the SY7200A backlight EN and
// the scanner's INT line. INT is pulled up on
// the keyboard; with the P4's pull-down it reads high only while the
// keyboard is attached. Probed once in input_dev_init: absent, this board
// stays touch-only. The keyboard's T-MixRF module is powered (XL9555 IO0
// high), as LilyGo's lilygo_device_driver and bmorcelli's Launcher power
// it; its three radio chips are driven only by radio/kbd_chips_tdisplay_p4.cpp
// (the boot probe reads each one and puts each one that answers to sleep).
// They sit on the board's radio SPI bus (SCLK 2, MOSI 3, MISO 4, through
// the 2x8 expansion header) with their chip selects on GPIO 27 (ST25R3916),
// 36 (CC1101) and 54 (nRF24L01) (LilyGo v1 keyboard_expansion_config.h);
// input_dev_preinit drives the three HIGH, deselected, before the LoRa radio
// starts, with or without a keyboard docked.
#define KBD_CS_ST25R3916 27
#define KBD_CS_CC1101    36
#define KBD_CS_NRF24L01  54
#define KBD_I2C_PORT   0
#define KBD_I2C_SDA    46
#define KBD_I2C_SCL    45
#define KBD_INT_GPIO   48
#define KBD_BL_GPIO    47
#define KBD_BL_PWM_HZ  20000     // LilyGo's SY7200A PWM rate
#define KBD_EXP_ADDR   0x20
#define KBD_TCA_ADDR   0x34

// XL9555 (PCA9535-compatible, the registers of the board's XL9535): port 0
// output register 0x02, configuration registers 0x06 (port 0) and 0x07
// (port 1) (bit 1 = input). Lines on port 0: IO0 T-MixRF enable,
// IO3/IO4/IO5 LEDs (low = lit), IO6 TCA8418 reset. Port 1 carries the
// T-MixRF LR1121 position's NRESET (P10), NSS (P11) and BUSY (P12) (keyboard
// schematic V1.1, U22); the firmware drives none of port 1.
#define KBD_XL_REG_OUT0   0x02
#define KBD_XL_REG_CFG0   0x06
#define KBD_XL_REG_CFG1   0x07
#define KBD_XL_TMIXRF_EN  0x01
#define KBD_XL_LED1       0x08
#define KBD_XL_LED2       0x10
#define KBD_XL_LED3       0x20
#define KBD_XL_TCA_RST    0x40
#define KBD_XL_OUTPUTS    (KBD_XL_TMIXRF_EN | KBD_XL_LED1 | KBD_XL_LED2 | KBD_XL_LED3 | KBD_XL_TCA_RST)
// IO1 / IO2: the T-MixRF CC1101's filter switch, inputs unless
// input_dev_kbd_rf_switch drives them.
#define KBD_XL_RF_IO1     0x02
#define KBD_XL_RF_IO2     0x04

// TCA8418 registers (datasheet): CFG 0x01 (bit 7 AI, auto-increment; bit 5
// OVR_FLOW_M, on a full FIFO the newest event pushes the oldest out; bit 3
// OVR_FLOW_IEN, the overflow interrupt: the datasheet's overflow errata
// (8.6.4.1) enables overflow only with bits 3 and 5 both set), INT_STAT
// 0x02 (bit 3 FIFO overflow, bit 0 key events;
// writing 1 clears), KEY_LCK_EC 0x03 (bits 0-3 = events waiting in the
// 10-deep FIFO), KEY_EVENT_A 0x04 (reading pops one event: bit 7 press /
// release, bits 0-6 key number = row * 10 + column + 1), KP_GPIO1-3
// 0x1D-0x1F (ROW0-7, COL0-7, COL8-9 as keypad lines). The keyboard uses
// rows 0-6 and columns 0-9: key numbers 1..70.
#define TCA_REG_CFG        0x01
#define TCA_REG_INT_STAT   0x02
#define TCA_REG_KEY_LCK_EC 0x03
#define TCA_REG_KEY_EVENT  0x04
#define TCA_REG_KP_GPIO1   0x1D
#define TCA_CFG_AI         0x80
#define TCA_CFG_OVR_FLOW_M 0x20
#define TCA_CFG_OVR_FLOW_IEN 0x08
#define TCA_INT_OVR_FLOW   0x08
#define TCA_INT_ALL        0x1F
#define TCA_KEYS           70

// Key numbers of the keys that are not characters (LilyGo's kMap).
#define KN_CAPS    31
#define KN_ALT     41
#define KN_UP      50
#define KN_FN_A    51
#define KN_META    52
#define KN_SHIFT   53
#define KN_FN_B    58
#define KN_LEFT    59
#define KN_DOWN    60
#define KN_RECORD  65
#define KN_RIGHT   68

// Arrow keys feed the keyboard step counters (input_dev.h): one step at the
// press, then one every KBD_REPEAT_MS once held for KBD_REPEAT_DELAY_MS.
#define KBD_REPEAT_DELAY_MS 400
#define KBD_REPEAT_MS       100

// Normal / Fn layer per key number (LilyGo's kMap). F1-F11 and Control
// report nothing; Esc is 0x1B (LV_KEY_ESC for the UI, Esc for modules), Tab
// 0x09 (LV_KEY_NEXT); Enter and Backspace 0x0D / 0x08 in both fields as
// input_dev.h requires; the modifiers, the arrows, Meta and Record are read
// from the key state and report nothing here.
static const InputKeyEv kbd_map[TCA_KEYS + 1] = {
  {0, 0},                                                       // no key
  {0, 0}, {0, 0}, {0, 0}, {0, 0}, {0, 0},                       //  1-5  F1-F5
  {0, 0}, {0, 0}, {0, 0}, {0, 0}, {0, 0},                       //  6-10 F6-F10
  {0x1B, 0x1B}, {0x1B, 0x1B},                                   // 11-12 Esc
  {'1', '!'}, {'2', '@'}, {'3', '#'}, {'4', '$'},               // 13-16
  {'5', '%'}, {'6', '^'}, {'7', '&'}, {'8', '*'},               // 17-20
  {'q', '\''}, {'w', '_'}, {'e', '-'}, {'r', '+'}, {'t', '='},  // 21-25
  {'y', '\\'}, {'u', '|'}, {'i', ';'}, {'o', ':'}, {'p', '"'},  // 26-30
  {0, 0},                                                       // 31 Caps Lock
  {'a', '~'}, {'s', '['}, {'d', ']'}, {'f', '{'}, {'g', '}'},   // 32-36
  {'h', ','}, {'j', '`'}, {'k', '/'}, {'l', '?'},               // 37-40
  {0, 0},                                                       // 41 Alt
  {'z', 0}, {'x', 0}, {'c', 0}, {'v', 0},                       // 42-45
  {'b', '.'}, {'n', '<'}, {'m', '>'},                           // 46-48
  {0, 0}, {0, 0}, {0, 0}, {0, 0}, {0, 0},                       // 49-53 Control, Up, Fn, Meta, Shift
  {0x09, 0x09},                                                 // 54 Tab
  {' ', ' '}, {' ', ' '}, {' ', ' '},                           // 55-57 Space
  {0, 0}, {0, 0}, {0, 0}, {0, 0},                               // 58-61 Fn, Left, Down, F11
  {'9', '('},                                                   // 62
  {0x08, 0x08},                                                 // 63 Backspace
  {0x0D, 0x0D},                                                 // 64 Enter
  {0, 0},                                                       // 65 Record
  {0x0D, 0x0D},                                                 // 66 Enter
  {'0', ')'},                                                   // 67
  {0, 0},                                                       // 68 Right
  {0, 0}, {0, 0},                                               // 69-70 no key
};

static i2c_master_bus_handle_t s_kbd_bus = NULL;
static i2c_master_dev_handle_t s_kbd_exp = NULL;
static i2c_master_dev_handle_t s_tca     = NULL;
static uint8_t  s_kbd_exp_out0 = 0;             // XL9555 port 0 output shadow
// Port 0 is written by the keyboard poll (the Caps Lock LED through
// kbd_exp_out: the loop task's LVGL keyboard read, the ELF input task during
// a module run) and by input_dev_kbd_rf_switch (the keyboard radios' seam, on
// its caller's task). Each holds this lock while it changes the shadow and
// writes the registers; kbd_init creates it.
static SemaphoreHandle_t s_kbd_exp_lock = NULL;
static uint8_t  s_key_down[TCA_KEYS + 1];       // 1 while held, by key number
static uint8_t  s_key_prev[TCA_KEYS + 1];       // the previous poll's s_key_down
static bool     s_caps = false;                 // Caps Lock latch (LED1 shows it)
static uint32_t s_arrow_next_ms[4];             // auto-repeat deadlines: up, down, left, right
static int      s_kbd_overflow_logs = 0;
static bool     s_kbd_bl_ready      = false;
static uint8_t  s_kbd_bl_boot       = 0;        // input_dev_init's backlight level
// Completed kbd_setup() runs. The keyboard radios' seam compares it with the
// count it last probed its chips at (input_dev_kbd_epoch).
static uint32_t s_kbd_epoch         = 0;
// The scanner's configuration register as it read back after kbd_setup():
// the poll reads it once a second, and another value means the scanner lost
// power since (its reset value is 0x00).
static uint8_t  s_kbd_cfg_set       = 0;
static uint32_t s_kbd_check_ms      = 0;        // millis of the last such read, or of the last probe without a keyboard
static uint32_t s_kbd_setup_ms      = 0;        // millis of the last kbd_setup() attempt by the poll
#define KBD_CHECK_MS        1000
#define KBD_SETUP_RETRY_MS  250

static bool kbd_exp_write(uint8_t reg, uint8_t val) {
  uint8_t buf[2] = { reg, val };
  return i2c_master_transmit(s_kbd_exp, buf, sizeof(buf), 100) == ESP_OK;
}

static bool kbd_exp_out(uint8_t mask, bool high) {
  xSemaphoreTake(s_kbd_exp_lock, portMAX_DELAY);
  if (high) s_kbd_exp_out0 |= mask;
  else      s_kbd_exp_out0 &= (uint8_t)~mask;
  const bool ok = kbd_exp_write(KBD_XL_REG_OUT0, s_kbd_exp_out0);
  xSemaphoreGive(s_kbd_exp_lock);
  return ok;
}

// The LEDs sink current through the expander: low = lit.
static void kbd_led(uint8_t mask, bool lit) {
  kbd_exp_out(mask, !lit);
}

static bool tca_write(uint8_t reg, uint8_t val) {
  uint8_t buf[2] = { reg, val };
  return i2c_master_transmit(s_tca, buf, sizeof(buf), 100) == ESP_OK;
}

static bool tca_read(uint8_t reg, uint8_t* val) {
  return i2c_master_transmit_receive(s_tca, &reg, 1, val, 1, 100) == ESP_OK;
}

// Pops and discards every event waiting in the FIFO, then clears the flags.
static bool tca_flush(void) {
  uint8_t ec = 0;
  if (!tca_read(TCA_REG_KEY_LCK_EC, &ec)) return false;
  for (int i = ec & 0x0F; i > 0; i--) {
    uint8_t ev = 0;
    if (!tca_read(TCA_REG_KEY_EVENT, &ev)) return false;
  }
  return tca_write(TCA_REG_INT_STAT, TCA_INT_ALL);
}

// 8-bit PWM at 20 kHz: one step is 195 ns. The SY7200A needs a first pulse
// longer than 200 ns to turn on (AN_SY7200A Rev. 0.1 p. 2), so level 1 is
// driven as 2 (390 ns).
static void kbd_backlight_set(uint8_t value) {
  if (!s_kbd_bl_ready) return;
  ledcWrite(KBD_BL_GPIO, value == 1 ? 2 : value);
}

// The keyboard's I2C bus, its two device handles and the port 0 lock. false
// without a keyboard (the bus is deleted again; `say`: with a console line)
// or when one of them could not be made.
static bool kbd_open(bool int_high, bool say) {
  i2c_master_bus_config_t bus_cfg = {};
  bus_cfg.i2c_port = KBD_I2C_PORT;
  bus_cfg.sda_io_num = (gpio_num_t)KBD_I2C_SDA;
  bus_cfg.scl_io_num = (gpio_num_t)KBD_I2C_SCL;
  bus_cfg.clk_source = I2C_CLK_SRC_DEFAULT;
  bus_cfg.glitch_ignore_cnt = 7;
  bus_cfg.flags.enable_internal_pullup = true;
  if (i2c_new_master_bus(&bus_cfg, &s_kbd_bus) != ESP_OK) {
    s_kbd_bus = NULL;
    SLog.printf("[KBD] FAIL: I2C master bus create (port %d, SDA %d, SCL %d)\n",
                KBD_I2C_PORT, KBD_I2C_SDA, KBD_I2C_SCL);
    return false;
  }
  if (i2c_master_probe(s_kbd_bus, KBD_EXP_ADDR, 50) != ESP_OK) {
    if (say) {
      SLog.printf("[KBD] no keyboard expansion (XL9555 at 0x%02X silent, INT %s)\n",
                  KBD_EXP_ADDR, int_high ? "high" : "low");
    }
    i2c_del_master_bus(s_kbd_bus);
    s_kbd_bus = NULL;
    return false;
  }

  i2c_device_config_t dev_cfg = {};
  dev_cfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
  dev_cfg.device_address = KBD_EXP_ADDR;
  dev_cfg.scl_speed_hz = 400000;
  if (i2c_master_bus_add_device(s_kbd_bus, &dev_cfg, &s_kbd_exp) != ESP_OK) {
    s_kbd_exp = NULL;
    SLog.println("[KBD] FAIL: XL9555 device add");
    return false;
  }
  dev_cfg.device_address = KBD_TCA_ADDR;
  if (i2c_master_bus_add_device(s_kbd_bus, &dev_cfg, &s_tca) != ESP_OK) {
    s_tca = NULL;
    SLog.println("[KBD] FAIL: TCA8418 device add");
    return false;
  }
  s_kbd_exp_lock = xSemaphoreCreateMutex();
  if (!s_kbd_exp_lock) {
    SLog.println("[KBD] FAIL: XL9555 port 0 lock");
    return false;
  }
  return true;
}

// What a keyboard needs after it got power, with kbd_open() done: at boot,
// and from the poll when a keyboard that was unplugged or switched off
// answers again (its expander and scanner are at their reset values then,
// and its T-MixRF radio chips have lost power with it).
static bool kbd_setup(void) {
  // Expander: LEDs off (high), T-MixRF power off (low), the scanner held in
  // reset (low); those five lines as outputs, the rest inputs. Then the
  // reset released (LilyGo: 10 ms low, 10 ms high) and the T-MixRF powered
  // (LilyGo's InitKeyboardExpansion: RF_EN written 0, made an output, then
  // written 1).
  xSemaphoreTake(s_kbd_exp_lock, portMAX_DELAY);
  s_kbd_exp_out0 = KBD_XL_LED1 | KBD_XL_LED2 | KBD_XL_LED3;
  const bool exp_ok = kbd_exp_write(KBD_XL_REG_OUT0, s_kbd_exp_out0) &&
                      kbd_exp_write(KBD_XL_REG_CFG0, (uint8_t)~KBD_XL_OUTPUTS);
  xSemaphoreGive(s_kbd_exp_lock);
  if (!exp_ok) {
    SLog.println("[KBD] FAIL: XL9555 setup");
    return false;
  }
  // Every port-1 line an input. The XL9555 keeps its registers while the
  // keyboard has power, across P4 restarts: a line left an output by earlier
  // code would otherwise stay driven (P12 is an output of an LR1121).
  if (!kbd_exp_write(KBD_XL_REG_CFG1, 0xFF)) {
    SLog.println("[KBD] FAIL: XL9555 port 1 setup");
    return false;
  }
  delay(10);
  if (!kbd_exp_out(KBD_XL_TCA_RST, true)) {
    SLog.println("[KBD] FAIL: XL9555 write (scanner reset release)");
    return false;
  }
  delay(10);
  if (!kbd_exp_out(KBD_XL_TMIXRF_EN, true)) {
    SLog.println("[KBD] FAIL: XL9555 write (T-MixRF power)");
    return false;
  }

  // Scanner: auto-increment and overflow (OVR_FLOW_M + OVR_FLOW_IEN), rows
  // 0-6 and columns 0-9 as the keypad (KP_GPIO1-3 in one auto-incremented
  // write), FIFO and flags cleared.
  const uint8_t kp[4] = { TCA_REG_KP_GPIO1, 0x7F, 0xFF, 0x03 };
  if (!tca_write(TCA_REG_CFG, TCA_CFG_AI | TCA_CFG_OVR_FLOW_M | TCA_CFG_OVR_FLOW_IEN) ||
      i2c_master_transmit(s_tca, kp, sizeof(kp), 100) != ESP_OK ||
      !tca_flush()) {
    SLog.printf("[KBD] FAIL: TCA8418 setup (no scanner at 0x%02X?)\n", KBD_TCA_ADDR);
    return false;
  }
  memset(s_key_down, 0, sizeof(s_key_down));
  memset(s_key_prev, 0, sizeof(s_key_prev));
  s_caps = false;
  uint8_t cfg = 0;
  if (!tca_read(TCA_REG_CFG, &cfg)) {
    SLog.println("[KBD] FAIL: TCA8418 configuration read");
    return false;
  }
  s_kbd_cfg_set = cfg;
  s_kbd_epoch++;
  return true;
}

// The first set-up of a keyboard: at boot (`say` true), or from the poll
// once one is plugged into a P4 that started without it.
static bool kbd_init(uint8_t backlight_boot, bool say) {
  pinMode(KBD_INT_GPIO, INPUT_PULLDOWN);
  const bool int_high = digitalRead(KBD_INT_GPIO) == HIGH;
  if (!kbd_open(int_high, say) || !kbd_setup()) return false;

  // Backlight: the SY7200A EN pin PWM-dimmed by LEDC, 8-bit at 20 kHz. The
  // PWM runs on the P4's pin, so it outlasts the keyboard being unplugged.
  s_kbd_bl_ready = ledcAttach(KBD_BL_GPIO, KBD_BL_PWM_HZ, 8);
  if (!s_kbd_bl_ready) SLog.println("[KBD] FAIL: backlight PWM attach");
  kbd_backlight_set(backlight_boot);

  s_kbd_present = true;
  s_kbd_gone = false;
  SLog.printf("[KBD] T-Display-P4-Keyboard up: TCA8418 10x7 at 0x%02X, XL9555 at 0x%02X, I2C port %d (SDA %d, SCL %d), INT %s, backlight %u, T-MixRF powered\n",
              KBD_TCA_ADDR, KBD_EXP_ADDR, KBD_I2C_PORT, KBD_I2C_SDA, KBD_I2C_SCL,
              int_high ? "high" : "low", backlight_boot);
  return true;
}

// ── Lifecycle ──────────────────────────────────────────────────────────────

void input_dev_preinit(void) {
  pinMode(PIN_BOOT_BTN, INPUT_PULLUP);
  attachInterrupt(PIN_BOOT_BTN, ISR_boot_btn, FALLING);
  // The keyboard's T-MixRF chip selects, deselected (keyboard section).
  static const uint8_t k_kbd_cs[3] = { KBD_CS_ST25R3916, KBD_CS_CC1101, KBD_CS_NRF24L01 };
  for (int i = 0; i < 3; i++) {
    pinMode(k_kbd_cs[i], OUTPUT);
    digitalWrite(k_kbd_cs[i], HIGH);
  }
}

void input_dev_init(uint8_t kbd_backlight_boot) {
  touch_init();
  s_kbd_bl_boot = kbd_backlight_boot;
  kbd_init(kbd_backlight_boot, true);
}

void input_dev_shutdown_prepare(void) {
  kbd_backlight_set(0);
}

void input_dev_wake_pin_release(void) {
  detachInterrupt(PIN_BOOT_BTN);
}

void input_dev_wake_pin_restore(void) {
  pinMode(PIN_BOOT_BTN, INPUT_PULLUP);
  attachInterrupt(PIN_BOOT_BTN, ISR_boot_btn, FALLING);
}

// Standby: the keyboard's three LED lines high (the LEDs off); the wake
// sets the Caps Lock LED to its latch again. LED2 and LED3 are never lit by
// this file. The touch controller is held in reset by
// power_dev_standby_enter (power_tdisplay_p4.cpp).
void input_dev_standby(bool asleep) {
  if (!s_kbd_present || s_kbd_gone) return;
  if (asleep) kbd_exp_out(KBD_XL_LED1 | KBD_XL_LED2 | KBD_XL_LED3, true);
  else        kbd_led(KBD_XL_LED1, s_caps);
}

// ── Keyboard facet: the expansion keyboard (kbd_init above) ──────────────────────────────

// One poll = the scanner's status and event count, then one read per
// waiting event (each read pops it). The key state is a pressed set kept
// across polls; a FIFO overflow (the scanner flushed events, a release may
// be among them) resets it until the next events.
//
// The keyboard may leave and come back while the P4 runs. No answer from
// the scanner: it is gone, and no key stays held. An answer after that, or
// a configuration register that no longer holds what kbd_setup() left
// there (read once a second: the keyboard lost power between two polls or
// during a standby): kbd_setup() runs again, at most every
// KBD_SETUP_RETRY_MS while it fails. A P4 that started without a keyboard
// looks for one once a second while the INT line reads high (pulled up on
// the keyboard, pulled down here).
void input_dev_kbd_poll(bool detect_legacy_fw) {
  (void)detect_legacy_fw;   // no legacy protocol on this keyboard
  const uint32_t poll_ms = millis();
  if (!s_kbd_present) {
    if ((uint32_t)(poll_ms - s_kbd_check_ms) < KBD_CHECK_MS) return;
    s_kbd_check_ms = poll_ms;
    if (digitalRead(KBD_INT_GPIO) == HIGH) kbd_init(s_kbd_bl_boot, false);
    return;
  }
  memcpy(s_key_prev, s_key_down, sizeof(s_key_down));

  uint8_t st = 0, ec = 0;
  if (!tca_read(TCA_REG_INT_STAT, &st) || !tca_read(TCA_REG_KEY_LCK_EC, &ec)) {
    if (!s_kbd_gone) {
      SLog.println("[KBD] keyboard gone (the scanner does not answer)");
      s_kbd_gone = true;
      memset(s_key_down, 0, sizeof(s_key_down));
      memset(s_key_prev, 0, sizeof(s_key_prev));
    }
    return;
  }
  bool lost = false;
  if (!s_kbd_gone && (uint32_t)(poll_ms - s_kbd_check_ms) >= KBD_CHECK_MS) {
    s_kbd_check_ms = poll_ms;
    uint8_t cfg = 0;
    lost = tca_read(TCA_REG_CFG, &cfg) && cfg != s_kbd_cfg_set;
  }
  if (s_kbd_gone || lost) {
    if (s_kbd_gone && (uint32_t)(poll_ms - s_kbd_setup_ms) < KBD_SETUP_RETRY_MS) return;
    s_kbd_setup_ms = poll_ms;
    if (!s_kbd_gone) {
      SLog.println("[KBD] keyboard lost its settings (it lost power)");
      s_kbd_gone = true;
    }
    if (!kbd_setup()) return;
    s_kbd_gone = false;
    SLog.println("[KBD] keyboard back: set up again, T-MixRF powered");
    return;
  }

  const int n = ec & 0x0F;
  for (int i = 0; i < n; i++) {
    uint8_t ev = 0;
    if (!tca_read(TCA_REG_KEY_EVENT, &ev)) break;
    const uint8_t num = ev & 0x7F;
    if (num == 0 || num > TCA_KEYS) continue;
    s_key_down[num] = (ev & 0x80) ? 1 : 0;
  }
  if (st & TCA_INT_OVR_FLOW) {
    memset(s_key_down, 0, sizeof(s_key_down));
    if (s_kbd_overflow_logs < 10) {
      s_kbd_overflow_logs++;
      SLog.println("[KBD] FIFO overflow: key states reset");
    }
  }
  if (st) tca_write(TCA_REG_INT_STAT, TCA_INT_ALL);

  const uint32_t now = millis();
  if (s_key_down[KN_CAPS] && !s_key_prev[KN_CAPS]) {
    s_caps = !s_caps;
    kbd_led(KBD_XL_LED1, s_caps);
  }
  // Meta = the input-mode button, like BOOT.
  if (s_key_down[KN_META] && !s_key_prev[KN_META]) s_aux_pending = true;

  static const uint8_t k_arrow[4] = { KN_UP, KN_DOWN, KN_LEFT, KN_RIGHT };
  volatile int* const k_ctr[4] = { &kbd_step_up, &kbd_step_down, &kbd_step_left, &kbd_step_right };
  for (int i = 0; i < 4; i++) {
    const uint8_t num = k_arrow[i];
    if (!s_key_down[num]) continue;
    if (!s_key_prev[num]) {
      *k_ctr[i] = *k_ctr[i] + 1;
      s_arrow_next_ms[i] = now + KBD_REPEAT_DELAY_MS;
    } else if ((int32_t)(now - s_arrow_next_ms[i]) >= 0) {
      *k_ctr[i] = *k_ctr[i] + 1;
      s_arrow_next_ms[i] = now + KBD_REPEAT_MS;
    }
  }
}

uint8_t input_dev_kbd_legacy_byte(void) { return 0; }

void input_dev_kbd_mods(bool* lshift, bool* rshift, bool* sym, bool* alt) {
  if (lshift) *lshift = s_kbd_present && s_key_down[KN_SHIFT];
  if (rshift) *rshift = false;
  if (sym)    *sym    = s_kbd_present && (s_key_down[KN_FN_A] || s_key_down[KN_FN_B]);
  if (alt)    *alt    = s_kbd_present && s_key_down[KN_ALT];
}

// Caps Lock is applied here (letters upcased in base) rather than reported
// as shift: a latched shift would also arm the Shift+Alt chord.
int input_dev_kbd_decode(InputKeyEv* out, int max) {
  if (!s_kbd_present) return 0;
  int n = 0;
  for (int num = 1; num <= TCA_KEYS && n < max; num++) {
    if (!s_key_down[num]) continue;
    InputKeyEv ev = kbd_map[num];
    if (ev.base == 0 && ev.sym == 0) continue;
    if (s_caps && ev.base >= 'a' && ev.base <= 'z') ev.base = (uint8_t)(ev.base - 32);
    out[n++] = ev;
  }
  return n;
}

// Record: the mic key's role (down this poll, up the last).
bool input_dev_kbd_mic_edge(void) {
  return s_kbd_present && s_key_down[KN_RECORD] && !s_key_prev[KN_RECORD];
}

bool input_dev_kbd_mic_held(void)    { return s_kbd_present && s_key_down[KN_RECORD]; }
bool input_dev_kbd_has_mic_key(void) { return s_kbd_present; }

bool input_dev_kbd_legacy_get(void)  { return false; }
void input_dev_kbd_legacy_load(bool on) { (void)on; }
void input_dev_kbd_legacy_set(bool on)  { (void)on; }
bool input_dev_kbd_legacy_autoswitch_pending(void) { return false; }
void input_dev_kbd_autoswitch_close(void) { }

void input_dev_kbd_backlight(uint8_t value) { kbd_backlight_set(value); }
// The T-Deck's keyboard MCU keeps an idle level of its own; this keyboard has
// one PWM level, set by input_dev_kbd_backlight.
void input_dev_kbd_backlight_default(uint8_t value) { (void)value; }

// The T-MixRF CC1101's filter switch, expander IO1 and IO2, for the keyboard
// radios' seam (radio/kbd_chips_tdisplay_p4.cpp kbd_cc1101_band). drive: the
// output register gets the two levels, then the configuration register makes
// both lines outputs, so they leave input mode at those levels. !drive: the
// configuration register alone makes both inputs again, the state kbd_init
// leaves them in. The shadow and the registers change under s_kbd_exp_lock,
// through the I2C device handle the LED writes use.
bool input_dev_kbd_rf_switch(bool drive, bool io1, bool io2) {
  if (!s_kbd_present || s_kbd_gone) return false;
  xSemaphoreTake(s_kbd_exp_lock, portMAX_DELAY);
  bool ok;
  if (drive) {
    s_kbd_exp_out0 = (uint8_t)((s_kbd_exp_out0 & ~(KBD_XL_RF_IO1 | KBD_XL_RF_IO2)) |
                               (io1 ? KBD_XL_RF_IO1 : 0) | (io2 ? KBD_XL_RF_IO2 : 0));
    ok = kbd_exp_write(KBD_XL_REG_OUT0, s_kbd_exp_out0) &&
         kbd_exp_write(KBD_XL_REG_CFG0, (uint8_t)~(KBD_XL_OUTPUTS | KBD_XL_RF_IO1 | KBD_XL_RF_IO2));
  } else {
    ok = kbd_exp_write(KBD_XL_REG_CFG0, (uint8_t)~KBD_XL_OUTPUTS);
  }
  xSemaphoreGive(s_kbd_exp_lock);
  return ok;
}

// ── Nav click level ────────────────────────────────────────────────────────
// No select button: BOOT is the input-mode button.
bool input_dev_nav_click_held(void) { return false; }

// 0 while no keyboard is attached, else the count of kbd_setup() runs that
// completed: it changes each time a keyboard has been set up, so each time
// its T-MixRF chips have been powered anew.
uint32_t input_dev_kbd_epoch(void) {
  return (s_kbd_present && !s_kbd_gone) ? s_kbd_epoch : 0;
}

bool input_dev_aux_btn_take(void) {
  if (!s_aux_pending) return false;
  s_aux_pending = false;
  return true;
}

// ── Touch ──────────────────────────────────────────────────────────────────

// Diagnostics (Tools/Touch Test): the last accepted frame's first two
// contacts, raw.
static volatile int16_t  s_raw_x0 = -1, s_raw_y0 = -1;
static volatile int16_t  s_raw_x1 = -1, s_raw_y1 = -1;
static volatile uint8_t  s_raw_n  = 0;
static volatile uint32_t s_raw_drops = 0;

// Raw (x across the panel's short axis from its left edge, y along the long
// axis from its top, in a raw_w x raw_h space) -> native landscape
// (tdp4_ui_w() x tdp4_ui_h()): a panel column is a logical y counted from
// the left edge, a panel row is a logical x counted from the bottom (the
// tdp4_ui_to_panel relation, tdisplay_p4_board.h); then the user
// orientation.
static void raw_to_ui(uint16_t rx, uint16_t ry, uint32_t raw_w, uint32_t raw_h,
                      int16_t* sx, int16_t* sy) {
  const int uw = tdp4_ui_w(), uh = tdp4_ui_h();
  int lx = (uw - 1) - (int)(((uint32_t)ry * uw) / raw_h);
  int ly = (int)(((uint32_t)rx * uh) / raw_w);
  if (lx < 0) lx = 0;
  if (lx > uw - 1) lx = uw - 1;
  if (ly < 0) ly = 0;
  if (ly > uh - 1) ly = uh - 1;
  int16_t x = (int16_t)lx, y = (int16_t)ly;
  display_dev_orient_point(&x, &y);
  *sx = x;
  *sy = y;
}

// Contact state between polls. The GT9895 posts a frame only when it has
// news — coordinates while touched (faster than 10 Hz), a zero-contact frame
// at release — so a poll that finds no new frame, or a frame that fails a
// check, leaves the held contacts as they were. Release = a zero-contact
// frame, or GT_HOLD_MS without any frame while contacts are held (a lost
// release frame ends the contact within that time). The HI8561 path
// (hi_touch_read) uses the same state.
#define GT_HOLD_MS        100
#define GT_DROP_LOG_MAX   20    // bounded: cannot flood the log
#define GT_EVENT_LOG_MAX  20

static int16_t  s_held_x[INPUT_DEV_TOUCH_MAX];
static int16_t  s_held_y[INPUT_DEV_TOUCH_MAX];
static int      s_held_n     = 0;
static uint32_t s_held_ms    = 0;     // millis() of the frame that set the state
static int      s_drop_logs  = 0;
static int      s_event_logs = 0;

// A frame (or read) the backend threw away: counted for Tools/Touch Test,
// the first GT_DROP_LOG_MAX logged with the bytes that failed.
static void note_drop(const char* why, const uint8_t* bytes, size_t n) {
  s_raw_drops = s_raw_drops + 1;
  if (s_drop_logs >= GT_DROP_LOG_MAX) return;
  s_drop_logs++;
  SLog.printf("[TOUCH] drop (%s):", why);
  for (size_t i = 0; i < n; i++) SLog.printf(" %02X", bytes[i]);
  SLog.println();
}

// Copy the held contacts out; the release-by-silence check runs first.
static int held_out(int16_t* xs, int16_t* ys, int max) {
  if (s_held_n > 0 && (uint32_t)(millis() - s_held_ms) > GT_HOLD_MS) s_held_n = 0;
  int n = s_held_n < max ? s_held_n : max;
  for (int i = 0; i < n; i++) {
    xs[i] = s_held_x[i];
    ys[i] = s_held_y[i];
  }
  return n;
}

// One touch-data read, done the way LilyGo's cpp_bus_driver gt9895 driver
// reads: GT_FIRST_READ bytes, then the contacts past the second only when
// the frame has more than two; a read that fails a check is repeated 1 ms
// later, up to GT_READ_ATTEMPTS reads. Status byte 0 = no frame posted
// (acknowledging a frame writes 0 there); a nonzero status without bit 7 is
// a non-touch event. On GT_RD_FAILED, *why and *bad_len describe the last
// failed read.
enum GtRead { GT_RD_NONE, GT_RD_TOUCH, GT_RD_OTHER, GT_RD_FAILED };

static GtRead gt_frame_read(uint8_t* f, const char** why, size_t* bad_len) {
  for (int a = 1; a <= GT_READ_ATTEMPTS; a++) {
    if (a > 1) delay(1);
    if (!gt_read(s_touch_addr, f, GT_FIRST_READ)) {
      if (!s_read_failing) {
        SLog.println("[TOUCH] frame read FAILING");
        s_read_failing = true;
      }
      *why = "i2c read";
      *bad_len = 0;
      continue;
    }
    if (s_read_failing) {
      SLog.println("[TOUCH] frame read recovered");
      s_read_failing = false;
    }
    if (f[0] == 0x00) {
      if (a == 1) return GT_RD_NONE;
      *why = "status cleared before the repeat read";
      *bad_len = GT_HEAD_LEN;
      return GT_RD_FAILED;
    }
    if (!(f[0] & 0x80)) return GT_RD_OTHER;
    if (!sum16_ok(f, GT_HEAD_LEN)) {
      *why = "head checksum";
      *bad_len = GT_FIRST_READ;
      continue;
    }
    const unsigned n = f[2] & 0x0F;
    if (n > GT_MAX_CONTACTS) {
      *why = "contact count";
      *bad_len = GT_HEAD_LEN;
      continue;
    }
    if (n > 2 && !gt_read(s_touch_addr + GT_FIRST_READ, f + GT_FIRST_READ,
                          (n - 2) * GT_CONTACT_LEN)) {
      *why = "i2c read (contacts 3+)";
      *bad_len = 0;
      continue;
    }
    if (n > 0 && !sum16_ok(f + GT_HEAD_LEN, n * GT_CONTACT_LEN + 2)) {
      *why = "contact checksum";
      *bad_len = GT_HEAD_LEN + n * GT_CONTACT_LEN + 2;
      continue;
    }
    return GT_RD_TOUCH;
  }
  return GT_RD_FAILED;
}

// TFT: one live report per poll. The filled slots are the contacts, up to
// INPUT_DEV_TOUCH_MAX; a count of 0 (or edge marks only) is a release. A
// failed read or a contact count above 10 is a drop (note_drop), and the
// held contacts stand for up to GT_HOLD_MS (held_out), as on the GT9895
// path.
static int hi_touch_read(int16_t* xs, int16_t* ys, int max) {
  if (!xs || !ys || max <= 0) return 0;
  if (s_hi_resets != tdp4_touch_reset_count()) hi_touch_init();
  if (!s_touch_ready) return 0;

  uint8_t r[HI_REPORT_LEN];
  if (!hi_read(s_hi_report, r, sizeof(r))) {
    if (!s_read_failing) {
      SLog.println("[TOUCH] frame read FAILING");
      s_read_failing = true;
    }
    note_drop("i2c read", r, 0);
    return held_out(xs, ys, max);
  }
  if (s_read_failing) {
    SLog.println("[TOUCH] frame read recovered");
    s_read_failing = false;
  }
  const unsigned count = r[0];
  if (count > HI_SLOTS) {
    note_drop("contact count", r, HI_HEAD_LEN);
    return held_out(xs, ys, max);
  }

  int n = 0;
  unsigned seen = 0;
  int16_t dx0 = -1, dy0 = -1, dx1 = -1, dy1 = -1;
  for (unsigned s = 0; s < HI_SLOTS && seen < count; s++) {
    const uint8_t* c = r + HI_HEAD_LEN + s * HI_SLOT_LEN;
    const uint16_t x = (uint16_t)((c[0] << 8) | c[1]);
    const uint16_t y = (uint16_t)((c[2] << 8) | c[3]);
    if (x == 0xFFFF && y == 0xFFFF) {
      if (c[4] == 0) seen++;   // edge mark
      continue;
    }
    seen++;
    if (n >= INPUT_DEV_TOUCH_MAX) continue;
    if (n == 0)      { dx0 = (int16_t)x; dy0 = (int16_t)y; }
    else if (n == 1) { dx1 = (int16_t)x; dy1 = (int16_t)y; }
    raw_to_ui(x, y, HI_RAW_W, HI_RAW_H, &s_held_x[n], &s_held_y[n]);
    n++;
  }
  s_held_n  = n;
  s_held_ms = millis();
  if (n == 0) return 0;

  s_raw_x0 = dx0; s_raw_y0 = dy0;
  s_raw_x1 = dx1; s_raw_y1 = dy1;
  s_raw_n  = (uint8_t)count;
  return held_out(xs, ys, max);
}

// A frame is acknowledged only after it passed its checks; a failed read is
// left in place, so the next poll reads whatever the controller holds then.
int input_dev_touch_read_multi(int16_t* xs, int16_t* ys, int max) {
  if (tdp4_panel() == TDP4_PANEL_TFT) return hi_touch_read(xs, ys, max);
  if (!s_touch_ready || !xs || !ys || max <= 0) return 0;

  uint8_t f[GT_FRAME_MAX];
  const char* why = "";
  size_t bad_len = 0;
  const GtRead r = gt_frame_read(f, &why, &bad_len);

  if (r == GT_RD_NONE) return held_out(xs, ys, max);
  if (r == GT_RD_FAILED) {
    note_drop(why, f, bad_len);
    return held_out(xs, ys, max);
  }
  if (r == GT_RD_OTHER) {
    const bool sum_ok = sum16_ok(f, GT_HEAD_LEN);
    if (s_event_logs < GT_EVENT_LOG_MAX) {
      s_event_logs++;
      SLog.printf("[TOUCH] event frame %02X %02X %02X %02X %02X %02X %02X %02X (head checksum %s)\n",
                  f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], sum_ok ? "ok" : "bad");
    }
    if (sum_ok) gt_write_byte(s_touch_addr, 0x00);
    return held_out(xs, ys, max);
  }

  const unsigned count = f[2] & 0x0F;
  gt_write_byte(s_touch_addr, 0x00);
  if (count == 0) {                                    // release frame
    s_held_n = 0;
    // The first frame the controller posts after a reset: status 0x81,
    // sequence 1. The reset reloaded the flash configuration.
    if (f[0] == 0x81 && f[1] == 0x01) touch_corner_zones_off();
    return 0;
  }

  int n = 0;
  int16_t dx0 = -1, dy0 = -1, dx1 = -1, dy1 = -1;
  for (unsigned i = 0; i < count && n < INPUT_DEV_TOUCH_MAX; i++) {
    const uint8_t* c = f + GT_HEAD_LEN + i * GT_CONTACT_LEN;
    uint16_t rx = rd_le16(c + 2);
    uint16_t ry = rd_le16(c + 4);
    if (n == 0)      { dx0 = (int16_t)rx; dy0 = (int16_t)ry; }
    else if (n == 1) { dx1 = (int16_t)rx; dy1 = (int16_t)ry; }
    raw_to_ui(rx, ry, GT_RAW_W, GT_RAW_H, &s_held_x[n], &s_held_y[n]);
    n++;
  }
  s_held_n  = n;
  s_held_ms = millis();

  s_raw_x0 = dx0; s_raw_y0 = dy0;
  s_raw_x1 = dx1; s_raw_y1 = dy1;
  s_raw_n  = (uint8_t)count;
  return held_out(xs, ys, max);
}

bool input_dev_touch_read(int16_t* tx, int16_t* ty) {
  int16_t x, y;
  if (input_dev_touch_read_multi(&x, &y, 1) <= 0) return false;
  if (tx) *tx = x;
  if (ty) *ty = y;
  return true;
}

void input_dev_touch_raw(InputTouchRaw* out) {
  if (!out) return;
  out->x0     = s_raw_x0;
  out->y0     = s_raw_y0;
  out->x1     = s_raw_x1;
  out->y1     = s_raw_y1;
  out->points = s_raw_n;
  out->drops  = s_raw_drops;
}

#endif // BOARD_TDISPLAY_P4
