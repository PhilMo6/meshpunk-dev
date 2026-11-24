// cam_tdisplay_p4.cpp — cam_dev.h hardware layer for the LilyGo T-Display P4.
//
// Sensor: an OV2710 module on the 24-pin camera connector, MIPI-CSI, control
// (SCCB) at I2C address 0x36. Its three supply rails come from an SGM38121
// regulator at I2C address 0x28: AVDD1 = the sensor's I/O rail (1800 mV; it
// also feeds the board's 24 MHz sensor clock and the level shifter between
// the sensor and the bus), AVDD2 = analog (3000 mV), DVDD1 = core (1496 mV,
// the level code nearest 1500). Both chips are on the codec's I2C bus
// (GPIO 20/21, Arduino Wire1, opened by audio_dev_init). The sensor's reset
// and power-down pins are not connected to the P4: it runs while its rails
// are on.
//
// The rails are switched by the regulator's own sequencer: AVDD1 in slot 1,
// AVDD2 in slot 2, DVDD1 in slot 3, 2 ms a slot, started with one register
// write and stopped (in reverse order) with another. That is the power-up
// order of the OV2710 specification: I/O, analog, core.
//
// Capture goes through Espressif's esp_video component. Its OV2710 driver
// (esp_cam_sensor) sets the sensor to RAW10 Bayer on one MIPI-CSI data lane
// at 800 Mbps; the P4's CSI receiver takes the data in, the P4's image
// signal processor turns it into RGB565, and the receiver's DMA writes whole
// frames into PSRAM buffers. The MIPI D-PHY supply (LDO channel 3) is shared
// with the display's DSI transmitter and is switched by the display backend
// (display_tdisplay_p4.cpp); esp_video is told to leave it alone.
//
// Sources: board schematic V1.0 page 2; SG Micro SGM38121 datasheet rev.
// A.2; OmniVision OV2710 product specification 2.0, section 2.8.2; LilyGo
// lilygo_device_driver t_display_p4 (the rail voltages); esp_video 2.5.0 and
// esp_cam_sensor 2.6.0 (p4/managed_components).

#if defined(BOARD_TDISPLAY_P4)

#include <Arduino.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/time.h>
#include "driver/i2c_master.h"
#include "esp_ipa.h"                         // esp_ipa_pipeline_get_config
#include "esp_video_init.h"
#include "esp_video_device.h"
#include "esp_video_ioctl.h"
#include "ov2710.h"                          // OV2710_SENSOR_NAME

#include "cam_dev.h"
#include "../meshpunk_sync.h"   // SLog

#define CAM_I2C_PORT        1       // Wire1 = HP I2C controller 1 (audio_tdisplay_p4.cpp)
#define CAM_SCCB_HZ         100000

#define PMIC_ADDR           0x28
#define PMIC_HZ             400000
#define PMIC_REG_ID         0x00    // reads PMIC_ID
#define PMIC_REG_DVDD1      0x03    // level: (504 + 8 x code) mV
#define PMIC_REG_AVDD1      0x05    // level: (1384 + 8 x code) mV
#define PMIC_REG_AVDD2      0x06
#define PMIC_REG_SLOT_DVDD  0x0A    // sequencer slot of DVDD2 (high nibble) and DVDD1 (low nibble)
#define PMIC_REG_SLOT_AVDD  0x0B    // sequencer slot of AVDD2 (high nibble) and AVDD1 (low nibble)
#define PMIC_REG_ENABLE     0x0E    // enable bits of the regulators that have no slot
#define PMIC_REG_SEQ        0x0F    // bits 5:4 command, bit 3 sequencer on, bits 2:0 slot counter
#define PMIC_ID             0x80
#define PMIC_SEQ_UP         0x10    // command 01 at the 2 ms slot period
#define PMIC_SEQ_DOWN       0x20    // command 10
#define PMIC_SEQ_ON         0x08
#define PMIC_SEQ_COUNT      0x07

#define CODE_DVDD1          124     // 1496 mV
#define CODE_AVDD1          52      // 1800 mV
#define CODE_AVDD2          202     // 3000 mV
#define SLOTS_DVDD          0x03    // DVDD1 in slot 3, DVDD2 in none
#define SLOTS_AVDD          0x21    // AVDD2 in slot 2, AVDD1 in slot 1

// From the start command to the first SCCB access: 6 ms until the core
// rail's slot, 5 ms for the sensor to settle, 20 ms after its reset.
#define SENSOR_FIRST_ACCESS_MS 35
#define SENSOR_ANSWER_MS       150

// esp_video keeps one buffer to write into while the caller holds the other.
#define CAM_BUFFERS            2
// cam_hw_frame skips a frame that has waited longer than this.
#define CAM_STALE_MS           100

typedef struct {
  uint8_t     addr;
  uint16_t    reg_hi, reg_lo;       // chip ID registers, high and low byte
  uint16_t    id;
  const char* name;
  CamDevKind  kind;                 // CAM_DEV_NONE = no driver for it in this build
} sensor_id_t;

static const sensor_id_t k_sensors[] = {
  { 0x36, 0x300A, 0x300B, 0x2710, "OV2710", CAM_DEV_OV2710 },
  { 0x30, 0x3107, 0x3108, 0xCB3A, "SC2336", CAM_DEV_NONE },
  { 0x3C, 0x300A, 0x300B, 0x5645, "OV5645", CAM_DEV_NONE },
};
#define N_SENSORS (sizeof(k_sensors) / sizeof(k_sensors[0]))

// The modes of esp_cam_sensor's OV2710 driver that this build enables
// (p4/sdkconfig.defaults), the mode a session starts in first.
static const CamMode k_ov2710_modes[] = {
  { 1280,  720, 25 },
  { 1920, 1080, 25 },
};
#define N_OV2710_MODES ((int)(sizeof(k_ov2710_modes) / sizeof(k_ov2710_modes[0])))

static i2c_master_bus_handle_t s_bus  = NULL;
static i2c_master_dev_handle_t s_pmic = NULL;
static CamDevKind              s_kind = CAM_DEV_NONE;

// Session state.
static int         s_fd = -1;             // /dev/video0
static bool        s_rails_up  = false;
static bool        s_video_up  = false;   // esp_video_init_with_flags ran
static bool        s_events    = false;   // the receiver's error events are subscribed
static bool        s_streaming = false;
static uint8_t*    s_buf[CAM_BUFFERS];
static int         s_held = -1;           // index of the buffer the caller holds, -1 = none
static uint16_t    s_w = 0, s_h = 0;
static uint32_t    s_frames = 0;
static uint32_t    s_t_queued = 0;        // millis() when a buffer last went back to esp_video
static const char* s_fault = NULL;        // the stop step that failed; no session after that until a restart

// Written in the receiver's error interrupt.
static volatile uint32_t s_rx_kind[5];    // PHY, packet, frame, CRC, data ID
static volatile uint32_t s_rx_errors = 0;
static volatile bool     s_rx_masked = false;

CamDevKind cam_hw_kind(void) { return s_kind; }

// ── Regulator and sensor identity ────────────────────────────────────────────

static bool pmic_rd(uint8_t reg, uint8_t* val) {
  return i2c_master_transmit_receive(s_pmic, &reg, 1, val, 1, 50) == ESP_OK;
}

static bool pmic_wr(uint8_t reg, uint8_t val) {
  uint8_t buf[2] = { reg, val };
  return i2c_master_transmit(s_pmic, buf, sizeof(buf), 50) == ESP_OK;
}

// The three rail levels and their sequencer slots, written and read back.
static bool pmic_setup(void) {
  bool ok = pmic_wr(PMIC_REG_DVDD1, CODE_DVDD1) && pmic_wr(PMIC_REG_AVDD1, CODE_AVDD1) &&
            pmic_wr(PMIC_REG_AVDD2, CODE_AVDD2) &&
            pmic_wr(PMIC_REG_SLOT_DVDD, SLOTS_DVDD) && pmic_wr(PMIC_REG_SLOT_AVDD, SLOTS_AVDD);
  uint8_t r3 = 0, r5 = 0, r6 = 0, ra = 0, rb = 0;
  ok = ok && pmic_rd(PMIC_REG_DVDD1, &r3) && pmic_rd(PMIC_REG_AVDD1, &r5) && pmic_rd(PMIC_REG_AVDD2, &r6) &&
       pmic_rd(PMIC_REG_SLOT_DVDD, &ra) && pmic_rd(PMIC_REG_SLOT_AVDD, &rb);
  if (!ok || r3 != CODE_DVDD1 || r5 != CODE_AVDD1 || r6 != CODE_AVDD2 || ra != SLOTS_DVDD || rb != SLOTS_AVDD) {
    SLog.printf("[CAM] FAIL: SGM38121 setup (read back levels %02X %02X %02X, slots %02X %02X)\n",
                r3, r5, r6, ra, rb);
    return false;
  }
  return true;
}

// Runs the sequencer up (PMIC_SEQ_UP) or down (PMIC_SEQ_DOWN) and waits for
// its slot counter to reach the end. *ms receives the time that took.
static bool rails_run(uint8_t cmd, uint32_t* ms) {
  const uint32_t t0 = millis();
  if (!pmic_wr(PMIC_REG_SEQ, cmd)) return false;
  const uint8_t want = (cmd == PMIC_SEQ_UP) ? (uint8_t)(PMIC_SEQ_ON | PMIC_SEQ_COUNT) : 0;
  while (millis() - t0 < 60) {
    uint8_t v = 0xFF;
    if (!pmic_rd(PMIC_REG_SEQ, &v)) return false;
    if ((v & (PMIC_SEQ_ON | PMIC_SEQ_COUNT)) == want) {
      *ms = millis() - t0;
      return true;
    }
    delay(2);
  }
  return false;
}

// Rails on, then the wait until the sensor may be addressed. *ms receives
// the sequencer's run time.
static bool rails_up(uint32_t* ms) {
  const uint32_t t_on = millis();
  if (!rails_run(PMIC_SEQ_UP, ms)) {
    uint8_t v = 0xFF;
    pmic_rd(PMIC_REG_SEQ, &v);
    SLog.printf("[CAM] FAIL: SGM38121 sequencer did not run up (0x0F = 0x%02X)\n", v);
    pmic_wr(PMIC_REG_SEQ, PMIC_SEQ_DOWN);
    return false;
  }
  while (millis() - t_on < SENSOR_FIRST_ACCESS_MS) delay(1);
  return true;
}

static bool sensor_read_id(const sensor_id_t* s, uint16_t* id) {
  i2c_device_config_t cfg = {};
  cfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
  cfg.device_address  = s->addr;
  cfg.scl_speed_hz    = CAM_SCCB_HZ;
  i2c_master_dev_handle_t dev = NULL;
  if (i2c_master_bus_add_device(s_bus, &cfg, &dev) != ESP_OK) return false;
  uint8_t hi = 0, lo = 0;
  uint8_t reg[2] = { (uint8_t)(s->reg_hi >> 8), (uint8_t)(s->reg_hi & 0xFF) };
  bool ok = i2c_master_transmit_receive(dev, reg, 2, &hi, 1, 50) == ESP_OK;
  reg[0] = (uint8_t)(s->reg_lo >> 8);
  reg[1] = (uint8_t)(s->reg_lo & 0xFF);
  ok = ok && i2c_master_transmit_receive(dev, reg, 2, &lo, 1, 50) == ESP_OK;
  i2c_master_bus_rm_device(dev);
  if (ok) *id = (uint16_t)((hi << 8) | lo);
  return ok;
}

// The index in k_sensors of the first address that acknowledges, -1 for none.
static int sensor_answering(void) {
  for (unsigned i = 0; i < N_SENSORS; i++)
    if (i2c_master_probe(s_bus, k_sensors[i].addr, 20) == ESP_OK) return (int)i;
  return -1;
}

bool cam_hw_probe(void) {
  s_kind = CAM_DEV_NONE;
  s_bus = (i2c_master_bus_handle_t)i2cBusHandle(CAM_I2C_PORT);
  if (!s_bus) {
    SLog.println("[CAM] FAIL: the codec's I2C bus (Wire1) is not open");
    return false;
  }
  if (!s_pmic) {
    i2c_device_config_t cfg = {};
    cfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    cfg.device_address  = PMIC_ADDR;
    cfg.scl_speed_hz    = PMIC_HZ;
    if (i2c_master_bus_add_device(s_bus, &cfg, &s_pmic) != ESP_OK) {
      s_pmic = NULL;
      SLog.println("[CAM] FAIL: I2C device add for the SGM38121");
      return false;
    }
  }

  uint8_t id = 0, en = 0xFF, seq = 0xFF;
  if (!pmic_rd(PMIC_REG_ID, &id) || !pmic_rd(PMIC_REG_ENABLE, &en) || !pmic_rd(PMIC_REG_SEQ, &seq)) {
    SLog.println("[CAM] FAIL: SGM38121 at 0x28 does not answer");
    return false;
  }
  SLog.printf("[CAM] SGM38121 at 0x28: id 0x%02X, enables 0x%02X, sequencer 0x%02X\n", id, en, seq);
  if (id != PMIC_ID) {
    SLog.printf("[CAM] FAIL: SGM38121 id is not 0x%02X\n", PMIC_ID);
    return false;
  }

  // Rails off, whatever state the regulator was found in.
  uint32_t ms = 0;
  if ((seq & PMIC_SEQ_ON) && !rails_run(PMIC_SEQ_DOWN, &ms)) {
    SLog.println("[CAM] FAIL: SGM38121 sequencer did not run down");
    return false;
  }
  if (!pmic_wr(PMIC_REG_ENABLE, 0x00)) {
    SLog.println("[CAM] FAIL: SGM38121 enable register write");
    return false;
  }
  delay(20);

  // With every rail off the sensor is unpowered and cannot answer. An
  // answer here means the regulator's EN pin is high: it then holds all
  // rails on at its power-on levels and ignores the registers.
  int idx = sensor_answering();
  if (idx >= 0) {
    SLog.printf("[CAM] FAIL: a sensor answers at 0x%02X with the rails switched off (SGM38121 EN pin high)\n",
                k_sensors[idx].addr);
    return false;
  }

  if (!pmic_setup()) return false;
  const uint32_t t_on = millis();
  if (!rails_up(&ms)) return false;
  SLog.printf("[CAM] rails on: I/O 1800 mV, analog 3000 mV, core 1496 mV (sequencer done after %lu ms)\n",
              (unsigned long)ms);

  idx = -1;
  uint32_t t_ans = 0;
  while (millis() - t_on < SENSOR_ANSWER_MS) {
    idx = sensor_answering();
    if (idx >= 0) { t_ans = millis() - t_on; break; }
    delay(5);
  }
  bool found = false;
  if (idx < 0) {
    SLog.printf("[CAM] FAIL: no sensor answers within %d ms of the rails (0x36, 0x30, 0x3C)\n", SENSOR_ANSWER_MS);
  } else {
    uint16_t chip = 0;
    if (!sensor_read_id(&k_sensors[idx], &chip)) {
      SLog.printf("[CAM] FAIL: sensor at 0x%02X answered after %lu ms, chip ID read failed\n",
                  k_sensors[idx].addr, (unsigned long)t_ans);
    } else if (chip != k_sensors[idx].id) {
      SLog.printf("[CAM] FAIL: sensor at 0x%02X answered after %lu ms: id 0x%04X, not the %s's 0x%04X\n",
                  k_sensors[idx].addr, (unsigned long)t_ans, chip, k_sensors[idx].name, k_sensors[idx].id);
    } else if (k_sensors[idx].kind == CAM_DEV_NONE) {
      SLog.printf("[CAM] FAIL: sensor at 0x%02X answered after %lu ms: id 0x%04X (%s), no driver for it in this build\n",
                  k_sensors[idx].addr, (unsigned long)t_ans, chip, k_sensors[idx].name);
    } else {
      SLog.printf("[CAM] sensor at 0x%02X answered after %lu ms: id 0x%04X (%s)\n",
                  k_sensors[idx].addr, (unsigned long)t_ans, chip, k_sensors[idx].name);
      s_kind = k_sensors[idx].kind;
      found = true;
    }
  }

  if (!rails_run(PMIC_SEQ_DOWN, &ms)) {
    SLog.println("[CAM] FAIL: SGM38121 sequencer did not run down");
    s_kind = CAM_DEV_NONE;
    return false;
  }
  delay(20);
  uint8_t id2 = 0;
  const bool silent = sensor_answering() < 0;
  if (!pmic_rd(PMIC_REG_ID, &id2) || id2 != PMIC_ID || !silent) {
    SLog.printf("[CAM] FAIL: after rails off: SGM38121 id 0x%02X, sensor %s\n",
                id2, silent ? "silent" : "still answering");
    s_kind = CAM_DEV_NONE;
    return false;
  }
  SLog.printf("[CAM] rails off after %lu ms, sensor silent, bus alive\n", (unsigned long)ms);
  return found;
}

// ── Capture session ──────────────────────────────────────────────────────────

int cam_hw_modes(CamMode* out, int max) {
  if (s_kind != CAM_DEV_OV2710) return 0;
  for (int i = 0; i < N_OV2710_MODES && i < max; i++) out[i] = k_ov2710_modes[i];
  return N_OV2710_MODES;
}

// The camera module's frames lie a quarter turn from the screen: turned 90
// degrees clockwise they are upright on the P4's landscape screen, and they
// are not mirrored.
int cam_hw_upright_turn(void) { return s_kind == CAM_DEV_OV2710 ? 90 : 0; }

bool cam_hw_running(void) { return s_streaming; }

// esp_video calls this in the receiver's error interrupt with a mask of
// ESP_MIPI_CSI_HOST_ERR_* bits (bit 0 PHY .. bit 4 data ID). Returning true
// makes it switch that interrupt off.
static bool IRAM_ATTR rx_error_isr(void* user, uint32_t mask) {
  (void)user;
  for (int i = 0; i < 5; i++)
    if (mask & (1u << i)) s_rx_kind[i] = s_rx_kind[i] + 1;
  const uint32_t n = s_rx_errors + 1;
  s_rx_errors = n;
  if (n < CAM_RX_ERROR_LIMIT) return false;
  s_rx_masked = true;
  return true;
}

static bool vioctl(unsigned long cmd, void* arg, const char* what) {
  if (ioctl(s_fd, (int)cmd, arg) == 0) return true;
  SLog.printf("[CAM] FAIL: %s (errno %d)\n", what, errno);
  return false;
}

// Puts the sensor in mode m, picked from the driver's own list of its modes.
static bool sensor_mode(const CamMode* m) {
  struct v4l2_format fmt;
  memset(&fmt, 0, sizeof(fmt));
  fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  if (!vioctl(VIDIOC_G_FMT, &fmt, "format read")) return false;
  if (fmt.fmt.pix.width == m->w && fmt.fmt.pix.height == m->h) return true;
  struct v4l2_sensor_format_enum e;
  for (uint32_t i = 0; i < 8; i++) {
    memset(&e, 0, sizeof(e));
    e.index = i;
    if (ioctl(s_fd, (int)VIDIOC_ENUM_SENSOR_FMT, &e) != 0) break;
    if (e.format.width == m->w && e.format.height == m->h && e.format.fps == m->fps)
      return vioctl(VIDIOC_S_SENSOR_FMT, &e.format, "sensor mode change");
  }
  SLog.printf("[CAM] FAIL: the sensor driver lists no %ux%u mode at %u frames a second\n", m->w, m->h, m->fps);
  return false;
}

bool cam_hw_start(int mode) {
  if (s_fault) {
    SLog.printf("[CAM] FAIL: start refused: %s failed at the last stop; the camera is out of service until a restart\n",
                s_fault);
    return false;
  }
  if (s_kind != CAM_DEV_OV2710 || !s_pmic) {
    SLog.println("[CAM] FAIL: start without a camera (the boot probe found none)");
    return false;
  }
  if (s_rails_up || s_video_up || s_fd >= 0) {
    SLog.println("[CAM] FAIL: start while a session is open");
    return false;
  }
  if (mode < 0 || mode >= N_OV2710_MODES) {
    SLog.printf("[CAM] FAIL: start with mode %d (the sensor has %d)\n", mode, N_OV2710_MODES);
    return false;
  }
  const CamMode* m = &k_ov2710_modes[mode];
  const uint32_t t0 = millis();

  // esp_video starts its ISP pipeline controller only when esp_ipa has a
  // tuning table under the sensor's name, and streams without the controller
  // (dark, uncorrected frames) when it has none.
  if (!esp_ipa_pipeline_get_config(OV2710_SENSOR_NAME)) {
    SLog.println("[CAM] FAIL: this build has no tuning table for the OV2710 (esp_ipa_pipeline_get_config)");
    return false;
  }

  uint32_t rails_ms = 0;
  if (!pmic_setup() || !rails_up(&rails_ms)) return false;
  s_rails_up = true;

  // esp_video: the sensor driver on the codec bus, no reset or power-down
  // pin, the PHY supply left as the display set it.
  esp_video_init_csi_config_t csi = {};
  csi.sccb_config.init_sccb  = false;
  csi.sccb_config.i2c_handle = s_bus;
  csi.sccb_config.freq       = CAM_SCCB_HZ;
  csi.reset_pin     = GPIO_NUM_NC;
  csi.pwdn_pin      = GPIO_NUM_NC;
  csi.dont_init_ldo = true;
  esp_video_init_config_t vcfg = {};
  vcfg.csi = &csi;
  s_video_up = true;
  const esp_err_t e = esp_video_init_with_flags(&vcfg, ESP_VIDEO_INIT_FLAGS_MIPI_CSI | ESP_VIDEO_INIT_FLAGS_ISP);
  if (e != ESP_OK) {
    SLog.printf("[CAM] FAIL: esp_video start (%s)\n", esp_err_to_name(e));
    cam_hw_stop();
    return false;
  }

  // esp_video creates the capture device only when its sensor driver read
  // the chip ID; it reports success without one.
  s_fd = open(ESP_VIDEO_MIPI_CSI_DEVICE_NAME, O_RDONLY);
  if (s_fd < 0) {
    SLog.printf("[CAM] FAIL: no capture device (errno %d): esp_video did not find the sensor\n", errno);
    cam_hw_stop();
    return false;
  }

  bool ok = sensor_mode(m);
  struct v4l2_format fmt;
  if (ok) {
    memset(&fmt, 0, sizeof(fmt));
    fmt.type                = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width       = m->w;
    fmt.fmt.pix.height      = m->h;
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_RGB565;
    ok = vioctl(VIDIOC_S_FMT, &fmt, "frame format RGB565");
  }

  // The receiver's error interrupt is allocated at stream start, and only
  // with its events subscribed.
  if (ok) {
    for (int i = 0; i < 5; i++) s_rx_kind[i] = 0;
    s_rx_errors = 0;
    s_rx_masked = false;
    struct v4l2_event_subscription sub;
    memset(&sub, 0, sizeof(sub));
    sub.type = V4L2_EVENT_ESP_MIPI_CSI_ERROR;
    ok = vioctl(VIDIOC_SUBSCRIBE_EVENT, &sub, "receiver error events");
    s_events = ok;
  }
  if (ok) {
    struct v4l2_event_callback cb;
    memset(&cb, 0, sizeof(cb));
    cb.callback_func = rx_error_isr;
    ok = vioctl(VIDIOC_S_EVENT_CALLBACK, &cb, "receiver error callback");
  }

  uint32_t buf_len = 0;
  if (ok) {
    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.count  = CAM_BUFFERS;
    req.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;
    ok = vioctl(VIDIOC_REQBUFS, &req, "frame buffers (PSRAM)");
  }
  for (int i = 0; ok && i < CAM_BUFFERS; i++) {
    struct v4l2_buffer b;
    memset(&b, 0, sizeof(b));
    b.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    b.memory = V4L2_MEMORY_MMAP;
    b.index  = (uint32_t)i;
    ok = vioctl(VIDIOC_QUERYBUF, &b, "frame buffer query");
    if (!ok) break;
    buf_len = b.length;
    if (buf_len < (uint32_t)m->w * m->h * 2) {
      SLog.printf("[CAM] FAIL: frame buffer of %lu bytes for %ux%u RGB565\n", (unsigned long)buf_len, m->w, m->h);
      ok = false;
      break;
    }
    s_buf[i] = (uint8_t*)mmap(NULL, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, s_fd, (off_t)b.m.offset);
    if (!s_buf[i]) {
      SLog.printf("[CAM] FAIL: frame buffer %d address\n", i);
      ok = false;
      break;
    }
    ok = vioctl(VIDIOC_QBUF, &b, "frame buffer queue");
  }
  if (ok) {
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    ok = vioctl(VIDIOC_STREAMON, &type, "stream on");
  }
  if (!ok) {
    cam_hw_stop();
    return false;
  }

  s_streaming = true;
  s_held      = -1;
  s_w         = m->w;
  s_h         = m->h;
  s_frames    = 0;
  s_t_queued  = millis();
  SLog.printf("[CAM] stream on: %ux%u at %u frames a second, RGB565, %d buffers of %lu bytes, %lu ms (rails %lu ms)\n",
              m->w, m->h, m->fps, CAM_BUFFERS, (unsigned long)buf_len,
              (unsigned long)(millis() - t0), (unsigned long)rails_ms);
  return true;
}

// Each step that fails names itself in s_fault and ends the stop there:
// after a failed stream-off the receiver may still write into the frame
// buffers, so they stay allocated, and the sensor keeps its power.
void cam_hw_stop(void) {
  if (s_fault) return;
  if (!cam_hw_pictures_end()) { s_fault = "encoder or scaler shutdown"; return; }
  if (s_fd >= 0) {
    if (s_streaming) {
      s_streaming = false;
      int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
      if (!vioctl(VIDIOC_STREAMOFF, &type, "stream off")) { s_fault = "stream off"; return; }
    }
    if (s_events) {
      struct v4l2_event_subscription sub;
      memset(&sub, 0, sizeof(sub));
      sub.type = V4L2_EVENT_ESP_MIPI_CSI_ERROR;
      if (!vioctl(VIDIOC_UNSUBSCRIBE_EVENT, &sub, "receiver error events off")) { s_fault = "receiver error events off"; return; }
      s_events = false;
    }
    if (close(s_fd) != 0) {
      SLog.printf("[CAM] FAIL: capture device close (errno %d)\n", errno);
      s_fault = "capture device close";
      return;
    }
    s_fd = -1;
  }
  s_held = -1;
  for (int i = 0; i < CAM_BUFFERS; i++) s_buf[i] = NULL;
  if (s_video_up) {
    const esp_err_t e = esp_video_deinit_with_flags(ESP_VIDEO_INIT_FLAGS_MIPI_CSI | ESP_VIDEO_INIT_FLAGS_ISP);
    if (e != ESP_OK) {
      SLog.printf("[CAM] FAIL: esp_video shutdown (%s)\n", esp_err_to_name(e));
      s_fault = "esp_video shutdown";
      return;
    }
    s_video_up = false;
  }
  if (s_rails_up) {
    uint32_t ms = 0;
    if (!rails_run(PMIC_SEQ_DOWN, &ms)) {
      SLog.println("[CAM] FAIL: SGM38121 sequencer did not run down");
      s_fault = "rails off";
      return;
    }
    s_rails_up = false;
  }
}

static bool dq_timeout(uint32_t ms) {
  struct timeval tv;
  tv.tv_sec  = (time_t)(ms / 1000);
  tv.tv_usec = (suseconds_t)((ms % 1000) * 1000);
  return vioctl(VIDIOC_S_DQBUF_TIMEOUT, &tv, "frame wait time");
}

bool cam_hw_frame(uint32_t timeout_ms, CamFrame* out) {
  if (!s_streaming) return false;
  if (s_held >= 0) {
    SLog.println("[CAM] FAIL: cam_hw_frame while a frame is held");
    return false;
  }
  struct v4l2_buffer b;
  // With both buffers at esp_video, the receiver finishes one frame and then
  // rewrites the other buffer until a buffer comes back: a waiting frame is
  // the first one after the last hand-back. Past CAM_STALE_MS it goes back,
  // and the frame the receiver is writing now is the one to wait for.
  if (millis() - s_t_queued > CAM_STALE_MS) {
    if (!dq_timeout(0)) return false;
    memset(&b, 0, sizeof(b));
    b.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    b.memory = V4L2_MEMORY_MMAP;
    if (ioctl(s_fd, (int)VIDIOC_DQBUF, &b) == 0) {
      if (!vioctl(VIDIOC_QBUF, &b, "frame hand-back")) return false;
      s_t_queued = millis();
    }
  }
  if (!dq_timeout(timeout_ms)) return false;
  memset(&b, 0, sizeof(b));
  b.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  b.memory = V4L2_MEMORY_MMAP;
  if (ioctl(s_fd, (int)VIDIOC_DQBUF, &b) != 0) return false;
  if (b.index >= CAM_BUFFERS || !(b.flags & V4L2_BUF_FLAG_DONE)) {
    SLog.printf("[CAM] FAIL: frame buffer %lu came back with flags 0x%lX\n",
                (unsigned long)b.index, (unsigned long)b.flags);
    if (b.index < CAM_BUFFERS) vioctl(VIDIOC_QBUF, &b, "frame hand-back");
    return false;
  }
  s_held = (int)b.index;
  s_frames++;
  out->data     = s_buf[s_held];
  out->len      = (size_t)s_w * s_h * 2;
  out->w        = s_w;
  out->h        = s_h;
  out->seq      = s_frames;
  out->jpeg     = NULL;
  out->jpeg_len = 0;
  return true;
}

void cam_hw_frame_release(void) {
  if (s_held < 0 || s_fd < 0) return;
  struct v4l2_buffer b;
  memset(&b, 0, sizeof(b));
  b.type   = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  b.memory = V4L2_MEMORY_MMAP;
  b.index  = (uint32_t)s_held;
  s_held = -1;
  vioctl(VIDIOC_QBUF, &b, "frame hand-back");
  s_t_queued = millis();
}

bool cam_hw_set(CamControl c, int value) {
  if (s_fd < 0 || s_fault) return false;
  struct v4l2_ext_control ctrl;
  struct v4l2_ext_controls ctrls;
  memset(&ctrl, 0, sizeof(ctrl));
  memset(&ctrls, 0, sizeof(ctrls));
  const char* what = "";
  switch (c) {
    case CAM_CTL_TEST_PATTERN: ctrl.id = V4L2_CID_TEST_PATTERN;    what = "test pattern";    break;
    case CAM_CTL_HFLIP:        ctrl.id = V4L2_CID_HFLIP;           what = "horizontal flip"; break;
    case CAM_CTL_VFLIP:        ctrl.id = V4L2_CID_VFLIP;           what = "vertical flip";   break;
    case CAM_CTL_AE_LEVEL:     ctrl.id = V4L2_CID_CAMERA_AE_LEVEL; what = "exposure target"; break;
    default: return false;
  }
  ctrl.value       = value;
  ctrls.ctrl_class = V4L2_CTRL_ID2CLASS(ctrl.id);
  ctrls.count      = 1;
  ctrls.controls   = &ctrl;
  return vioctl(VIDIOC_S_EXT_CTRLS, &ctrls, what);
}

void cam_hw_status(CamHwStatus* out) {
  *out = CamHwStatus{};
  if (!s_streaming) return;
  out->w             = s_w;
  out->h             = s_h;
  out->frames        = s_frames;
  out->rx_errors     = s_rx_errors;
  out->rx_phy        = s_rx_kind[0];
  out->rx_packet     = s_rx_kind[1];
  out->rx_frame      = s_rx_kind[2];
  out->rx_crc        = s_rx_kind[3];
  out->rx_data_id    = s_rx_kind[4];
  out->rx_irq_masked = s_rx_masked;
}

#endif // BOARD_TDISPLAY_P4
