// mic_capture.cpp — see mic_dev.h: the board-neutral capture engine.
//
// A reader task (core 1, priority 2: below the sound task's 3 and the mesh
// task) blocks in i2s_read() on the port the hardware layer named and moves
// the chosen input's sample of every frame (where mic_hw_input_pos() puts
// it) into the PSRAM ring; the Lua side drains the ring from core 0. Single
// producer, single consumer: the unwrapped head and tail counters are the
// only shared state. A full ring drops the newest samples and counts them;
// the count is printed at stop, with every input's RMS and peak.
//
// The ring is a session's: mic_capture_start() allocates it,
// mic_capture_stop() frees it once the reader task has left the session. A
// read (any task) copies from the ring while it holds s_ring_lock, and the
// free takes the same lock.
//
// The reader task normally lives for one session. mic_capture_reserve(true)
// creates it ahead of the sessions and keeps it parked between them, so a
// session start needs no new memory (its stack must be internal RAM, the
// scarcest pool); mic_capture_reserve(false) lets it end.
//
// A session on a USB microphone (mic_dev.h) has no reader task: the USB
// host core's microphone socket calls usb_sink with the stream's audio and
// usb_gap for what the stream lost, in usb_task (core 1), between
// usbmic_open and usbmic_close, and those two write the ring as the reader
// task does: the same single producer.

#include "mic_dev.h"

#include <Arduino.h>
#include <driver/i2s.h>
#include <esp_heap_caps.h>
#include <math.h>

#include "../meshpunk_sync.h"   // SLog
#include "../heap_fit.h"        // HEAP_FIT: the reader task's stack size
#include "../sound.h"           // sound_suspend / sound_resume
#include "../usb_mic.h"         // the USB microphone's stream

#define MIC_CHUNK_FRAMES 254    // stereo frames per i2s_read: one DMA buffer of the T-Deck's and the Wio L2's microphone port (the T-Display P4's hold 256); 1,016 bytes at 16-bit slots, 2,032 at 32-bit

static int16_t*          s_ring     = NULL;  // a session's ring; NULL between sessions
static SemaphoreHandle_t s_ring_lock = NULL; // held to copy from s_ring and to set it
static StaticSemaphore_t s_ring_lock_mem;    // its storage (the first session of a boot makes it; never deleted)
static uint8_t           s_slot_bits = 16;   // mic_hw_slot_bits() of the running port
static uint8_t           s_input     = 1;    // mic_capture_set_input(): the input sessions take
static uint8_t           s_n_inputs  = 0;    // mic_hw_inputs() of the running session
static uint8_t           s_pos_slot[MIC_MAX_INPUTS];    // mic_hw_input_pos() of each input
static uint8_t           s_pos_shift[MIC_MAX_INPUTS];
static volatile uint32_t s_head     = 0;    // next write (samples, unwrapped)
static volatile uint32_t s_tail     = 0;    // next read
static volatile bool     s_running  = false;
static volatile bool     s_stop_req = false;
static volatile int16_t  s_peak     = 0;
static volatile uint32_t s_dropped  = 0;
static int               s_port     = 0;

// Every input's level over the whole session, printed at stop.
static uint32_t          s_sess_n = 0;                   // frames counted
static uint64_t          s_sess_sq[MIC_MAX_INPUTS];      // sums of squares
static int32_t           s_sess_peak[MIC_MAX_INPUTS];    // |sample| peaks
static TaskHandle_t      s_task     = NULL;
static volatile bool     s_go       = false;  // a session asks the reader to read; the reader clears it when it stops
static volatile bool     s_exit_req = false;  // the parked reader ends
static bool              s_reserved = false;  // mic_capture_reserve(true): the reader stays between sessions

// The USB microphone (mic_dev.h).
static bool              s_usb_session  = false;  // the running session reads the USB microphone
static bool              s_usb_seen     = false;  // one was attached at the engine's previous look (usb_track)
static uint32_t          s_usb_seq      = 0;      //   and usbmic_seq() then
static uint8_t           s_input_before = 1;      // the input chosen before the USB microphone came
static volatile uint32_t s_gap          = 0;      // samples of silence put in for the stream's gaps, this session
static volatile bool     s_was_read     = false;  // mic_capture_read was called this session

#define MIC_READER_STACK HEAP_FIT(4096)

// One session's reads, until s_stop_req.
static void read_session(void) {
  static int32_t chunk[MIC_CHUNK_FRAMES * 2];   // one read of stereo frames at 32-bit slots; 16-bit slots fill half
  const bool     wide        = (s_slot_bits == 32);
  const size_t   frame_bytes = wide ? 8 : 4;
  const uint8_t  ni          = s_n_inputs;
  const uint8_t  sel         = (uint8_t)(s_input - 1);
  while (!s_stop_req) {
    size_t got = 0;
    esp_err_t err = i2s_read((i2s_port_t)s_port, chunk, MIC_CHUNK_FRAMES * frame_bytes, &got, pdMS_TO_TICKS(200));
    if (err != ESP_OK || got == 0) continue;
    size_t   nframes = got / frame_bytes;
    uint32_t head    = s_head;
    uint32_t tail    = s_tail;
    int32_t  peak    = s_peak;
    for (size_t i = 0; i < nframes; i++) {
      int16_t v[MIC_MAX_INPUTS];
      for (uint8_t k = 0; k < ni; k++) {
        v[k] = wide ? (int16_t)(chunk[i * 2 + s_pos_slot[k]] >> s_pos_shift[k])
                    : ((const int16_t*)chunk)[i * 2 + s_pos_slot[k]];
      }
      for (uint8_t k = 0; k < ni; k++) {
        int32_t ak = v[k] < 0 ? -(int32_t)v[k] : v[k];
        if (ak > s_sess_peak[k]) s_sess_peak[k] = ak;
        s_sess_sq[k] += (uint32_t)(ak * ak);         // <= 2^30
      }
      s_sess_n++;
      int16_t s = v[sel];
      int32_t a = s < 0 ? -(int32_t)s : s;
      if (a > peak) peak = a;
      if (head - tail >= MIC_RING_SAMPLES) { s_dropped = s_dropped + 1; continue; }
      s_ring[head % MIC_RING_SAMPLES] = s;
      head++;
    }
    if (peak > 32767) peak = 32767;
    s_peak = (int16_t)peak;
    s_head = head;
  }
}

// Parked until a session sets s_go (and notifies), reads it, parks again;
// ends when asked while parked, or after a session when not reserved.
static void mic_reader_task(void* arg) {
  (void)arg;
  for (;;) {
    while (!s_go) {
      if (s_exit_req) { s_task = NULL; vTaskDelete(NULL); }
      ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    }
    read_session();
    s_go = false;
    if (!s_reserved) break;
  }
  s_task = NULL;
  vTaskDelete(NULL);
}

static bool reader_create(void) {
  s_go = false;
  s_exit_req = false;
  if (xTaskCreatePinnedToCore(mic_reader_task, "mic_reader", MIC_READER_STACK, NULL, 2, &s_task, 1) != pdPASS) {
    s_task = NULL;
    SLog.printf("[MIC] FAIL: reader task (%u B stack; internal RAM largest free %u B)\n",
                (unsigned)MIC_READER_STACK,
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    return false;
  }
  return true;
}

// The parked reader ends; returns once it has.
static void reader_end(void) {
  if (!s_task) return;
  s_exit_req = true;
  xTaskNotifyGive(s_task);
  for (int i = 0; i < 100 && s_task; i++) vTaskDelay(pdMS_TO_TICKS(10));
  if (s_task) SLog.println("[MIC] reader task did not end within 1 s");
}

bool mic_capture_reserve(bool on) {
  if (on) {
    if (mic_hw_kind() == MIC_DEV_NONE) return true;   // no I2S port to read: a USB session has no reader task
    if (!s_task && !reader_create()) return false;
    s_reserved = true;
    return true;
  }
  s_reserved = false;
  if (!s_running) reader_end();
  return true;
}

void mic_capture_boot(void) {
  if (mic_hw_kind() == MIC_DEV_NONE) return;
  if (!mic_hw_prepare()) SLog.println("[MIC] FAIL: microphone set-up at boot");
}

// s_held: an app holds the hardware; s_asleep: standby has it down.
static bool s_held   = false;
static bool s_asleep = false;

bool mic_capture_hold(bool on) {
  if (mic_hw_kind() == MIC_DEV_NONE) return true;     // nothing to hold: a USB microphone's stream opens with each session
  if (on == s_held) return true;
  if (on && !s_asleep && !mic_hw_hold(true)) return false;
  s_held = on;
  if (!on && !s_asleep) mic_hw_hold(false);
  SLog.printf("[MIC] hardware %s between sessions\n", on ? "held" : "released");
  return true;
}

void mic_capture_standby(bool asleep) {
  if (asleep == s_asleep) return;
  s_asleep = asleep;
  if (!s_held) return;
  if (asleep) {
    mic_hw_hold(false);
  } else if (!mic_hw_hold(true)) {
    SLog.println("[MIC] FAIL: the held hardware did not come back after standby");
  }
}

// The session's ring. A ring the last session could not free (its reader
// task had not stopped) is taken as it is.
static bool ring_alloc(void) {
  if (!s_ring_lock) s_ring_lock = xSemaphoreCreateMutexStatic(&s_ring_lock_mem);
  if (s_ring) return true;
  const size_t bytes = MIC_RING_SAMPLES * sizeof(int16_t);
  int16_t* ring = (int16_t*)heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM);
  if (!ring) {
    SLog.printf("[MIC] FAIL: ring allocation (%u B of PSRAM in one block; the largest free block is %u B)\n",
                (unsigned)bytes, (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
    return false;
  }
  xSemaphoreTake(s_ring_lock, portMAX_DELAY);
  s_ring = ring;
  xSemaphoreGive(s_ring_lock);
  return true;
}

// Waits for a read in progress (s_ring_lock). Frees nothing while the reader
// task is in a session (s_go): it writes the ring.
static void ring_free(void) {
  if (!s_ring_lock || s_go) return;
  xSemaphoreTake(s_ring_lock, portMAX_DELAY);
  int16_t* ring = s_ring;
  s_ring = NULL;
  xSemaphoreGive(s_ring_lock);
  if (ring) heap_caps_free(ring);
}

// A USB microphone that arrives (a registration this has not seen) becomes
// the input sessions take, and the input chosen before it came is kept; when
// it goes, that input is taken again. Run by the engine's own calls.
static void usb_track(void) {
  const bool     present = usbmic_present();
  const uint32_t seq     = usbmic_seq();
  const uint8_t  board   = mic_hw_inputs();
  if (present && (!s_usb_seen || seq != s_usb_seq)) {
    if (!s_usb_seen) s_input_before = s_input;
    s_input = (uint8_t)(board + 1);
  } else if (!present && s_usb_seen && s_input > board) {
    s_input = (s_input_before >= 1 && s_input_before <= board) ? s_input_before : 1;
  }
  s_usb_seen = present;
  s_usb_seq  = seq;
}

// The USB microphone is the input sessions take now.
static bool usb_selected(void) {
  return usbmic_present() && s_input == (uint8_t)(mic_hw_inputs() + 1);
}

// usb_task: n samples of the USB microphone's stream. The socket calls this
// only while the session's stream is open, which is inside the session: the
// ring is there.
static void usb_sink(const int16_t* samples, uint32_t n) {
  int16_t* ring = s_ring;
  if (!ring) return;
  uint32_t       head = s_head;
  const uint32_t tail = s_tail;
  int32_t        peak = s_peak;
  for (uint32_t i = 0; i < n; i++) {
    const int16_t s = samples[i];
    const int32_t a = s < 0 ? -(int32_t)s : s;
    if (a > s_sess_peak[0]) s_sess_peak[0] = a;
    s_sess_sq[0] += (uint32_t)(a * a);             // <= 2^30
    s_sess_n++;
    if (a > peak) peak = a;
    if (head - tail >= MIC_RING_SAMPLES) { s_dropped = s_dropped + 1; continue; }
    ring[head % MIC_RING_SAMPLES] = s;
    head++;
  }
  if (peak > 32767) peak = 32767;
  s_peak = (int16_t)peak;
  s_head = head;
}

// usb_task: n samples the USB microphone's stream lost. Silence goes into
// their place, as far as the ring has room, and all n count as dropped.
static void usb_gap(uint32_t n) {
  int16_t* ring = s_ring;
  if (!ring) return;
  uint32_t       head = s_head;
  const uint32_t tail = s_tail;
  for (uint32_t i = 0; i < n && head - tail < MIC_RING_SAMPLES; i++) {
    ring[head % MIC_RING_SAMPLES] = 0;
    head++;
  }
  s_dropped = s_dropped + n;
  s_gap     = s_gap + n;
  s_head    = head;
}

// The rest of mic_capture_start for a session on the USB microphone: its
// stream writes the ring (usb_sink) until mic_capture_stop.
static bool usb_start(void) {
  s_n_inputs = 1;                                  // the session's levels are the microphone's
  sound_suspend();                                 // playback muted for the session, as on every input
  s_usb_session = true;
  if (!usbmic_open(usb_sink, usb_gap)) {
    s_usb_session = false;
    sound_resume();
    ring_free();
    SLog.println("[MIC] FAIL: the USB microphone's stream did not start (the USB log says why)");
    return false;
  }
  s_running = true;
  SLog.printf("[MIC] capture on: %u Hz mono s16 from the USB microphone, input %u of %u, ring %u samples\n",
              (unsigned)MIC_RATE_HZ, (unsigned)s_input, (unsigned)(mic_hw_inputs() + 1),
              (unsigned)MIC_RING_SAMPLES);
  return true;
}

bool mic_capture_start(void) {
  if (s_running) return true;
  usb_track();
  const bool usb = usb_selected();
  if (!usb && mic_hw_kind() == MIC_DEV_NONE) {
    SLog.println("[MIC] no microphone: none on this board, and no USB microphone attached");
    return false;
  }
  if (!ring_alloc()) return false;
  s_head = 0; s_tail = 0; s_peak = 0; s_dropped = 0; s_gap = 0; s_stop_req = false;
  s_was_read = false;
  s_sess_n = 0;
  for (uint8_t k = 0; k < MIC_MAX_INPUTS; k++) { s_sess_sq[k] = 0; s_sess_peak[k] = 0; }
  if (usb) return usb_start();
  s_n_inputs = mic_hw_inputs();
  if (s_n_inputs < 1 || s_n_inputs > MIC_MAX_INPUTS || s_input > s_n_inputs) {
    SLog.printf("[MIC] FAIL: input %u of %u (the engine takes 1..%u inputs)\n",
                (unsigned)s_input, (unsigned)s_n_inputs, (unsigned)MIC_MAX_INPUTS);
    ring_free();
    return false;
  }
  for (uint8_t k = 0; k < s_n_inputs; k++) mic_hw_input_pos((uint8_t)(k + 1), &s_pos_slot[k], &s_pos_shift[k]);
  sound_suspend();                                 // playback muted for the session, every board
  if (!mic_hw_start(MIC_RATE_HZ, &s_port)) {
    sound_resume();
    ring_free();
    return false;
  }
  s_slot_bits = mic_hw_slot_bits();
  if (!s_task && !reader_create()) {
    mic_hw_stop();
    sound_resume();
    ring_free();
    return false;
  }
  s_running = true;
  s_go = true;
  xTaskNotifyGive(s_task);
  SLog.printf("[MIC] capture on: %u Hz mono s16 from I2S%d (%u-bit slots), input %u of %u (%s slot, bit %u), ring %u samples%s\n",
              (unsigned)MIC_RATE_HZ, s_port, (unsigned)s_slot_bits, (unsigned)s_input, (unsigned)s_n_inputs,
              s_pos_slot[s_input - 1] ? "right" : "left", (unsigned)s_pos_shift[s_input - 1],
              (unsigned)MIC_RING_SAMPLES, s_reserved ? ", reserved reader" : "");
  return true;
}

void mic_capture_stop(void) {
  if (!s_running) return;
  const bool usb = s_usb_session;
  if (usb) {
    usbmic_close();                                // no usb_sink or usb_gap call after it returns
    s_usb_session = false;
    s_running = false;
    sound_resume();
  } else {
    s_stop_req = true;
    // The reader leaves its session within one i2s_read timeout (then parks,
    // or ends when not reserved); the port is torn down only after that.
    for (int i = 0; i < 100 && s_go; i++) vTaskDelay(pdMS_TO_TICKS(10));
    if (s_go) SLog.println("[MIC] reader task did not stop within 1 s");
    if (!s_reserved) {
      for (int i = 0; i < 100 && s_task; i++) vTaskDelay(pdMS_TO_TICKS(10));
      if (s_task) SLog.println("[MIC] reader task did not end within 1 s");
    }
    s_running = false;
    mic_hw_stop();
    sound_resume();
    if (s_go) SLog.println("[MIC] ring kept: the reader task has not left the session");
  }
  ring_free();
  uint32_t n = s_sess_n;
  char     lv[200];
  size_t   len = 0;
  lv[0] = 0;
  for (uint8_t k = 0; k < s_n_inputs && len < sizeof(lv); k++) {
    long rms = n ? (long)(sqrt((double)s_sess_sq[k] / n) + 0.5) : 0;
    if (usb) {
      len += (size_t)snprintf(lv + len, sizeof(lv) - len, "USB microphone RMS %ld peak %ld",
                              rms, (long)s_sess_peak[k]);
    } else {
      len += (size_t)snprintf(lv + len, sizeof(lv) - len, "%sinput %u RMS %ld peak %ld",
                              k ? ", " : "", (unsigned)(k + 1), rms, (long)s_sess_peak[k]);
    }
  }
  if (usb) {
    SLog.printf("[MIC] capture off: %lu samples captured, %lu dropped (%lu of them silence for the stream's gaps); over %lu frames: %s\n",
                (unsigned long)s_head, (unsigned long)s_dropped, (unsigned long)s_gap, (unsigned long)n, lv);
  } else {
    SLog.printf("[MIC] capture off: %lu samples captured, %lu dropped; over %lu frames: %s\n",
                (unsigned long)s_head, (unsigned long)s_dropped, (unsigned long)n, lv);
  }
}

bool mic_capture_running(void) { return s_running; }

size_t mic_capture_read(int16_t* out, size_t max_samples) {
  if (!s_ring_lock) return 0;
  s_was_read = true;
  size_t n = 0;
  xSemaphoreTake(s_ring_lock, portMAX_DELAY);
  if (s_ring) {
    uint32_t head  = s_head;
    uint32_t tail  = s_tail;
    size_t   avail = (size_t)(head - tail);
    n = avail < max_samples ? avail : max_samples;
    for (size_t i = 0; i < n; i++) out[i] = s_ring[(tail + i) % MIC_RING_SAMPLES];
    s_tail = tail + (uint32_t)n;
  }
  xSemaphoreGive(s_ring_lock);
  return n;
}

int16_t mic_capture_peak(void) {
  int16_t p = s_peak;
  s_peak = 0;
  return p;
}

uint32_t mic_capture_dropped(void) { return s_dropped; }

uint8_t mic_capture_inputs(void) {
  usb_track();
  return (uint8_t)(mic_hw_inputs() + (usbmic_present() ? 1 : 0));
}

uint8_t mic_capture_usb_input(void) {
  usb_track();
  return usbmic_present() ? (uint8_t)(mic_hw_inputs() + 1) : 0;
}

bool mic_capture_available(void) {
  return mic_hw_kind() != MIC_DEV_NONE || usbmic_present();
}

bool mic_capture_set_input(uint8_t n) {
  if (n < 1 || n > mic_capture_inputs()) return false;   // mic_capture_inputs runs usb_track
  s_input = n;
  return true;
}

uint8_t mic_capture_input(void) {
  usb_track();
  return s_input;
}

int mic_capture_set_gain(uint8_t step) {
  usb_track();
  const bool usb = s_running ? s_usb_session : usb_selected();
  if (usb) return usbmic_set_gain(step);
  if (mic_hw_kind() == MIC_DEV_NONE) return -1;
  return mic_hw_set_gain_step(step);
}

const char* mic_capture_lost(void) {
  return (s_running && s_usb_session) ? usbmic_lost() : NULL;
}

bool mic_capture_was_read(void) { return s_running && s_was_read; }

size_t mic_capture_pending(void) {
  if (!s_running || !s_ring) return 0;
  return (size_t)(s_head - s_tail);
}
