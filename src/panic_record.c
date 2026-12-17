// panic_record.c — see panic_record.h.
#include "panic_record.h"

#include <sdkconfig.h>

#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32P4

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>

#include "esp_attr.h"
#include "esp32-hal.h"                    // set_arduino_panic_handler, arduino_panic_info_t
#include "esp_private/panic_internal.h"   // g_exc_frames, g_panic_abort, g_panic_abort_details
#include "esp_rom_sys.h"                  // esp_rom_install_channel_putc
#include "esp_rom_uart.h"                 // esp_rom_output_putc
#if CONFIG_IDF_TARGET_ARCH_XTENSA
#include "xtensa_context.h"               // XtExcFrame
#else
#include "riscv/rvruntime-frames.h"       // RvExcFrame
#endif

#define PANIC_RECORD_MAGIC  0x434E4150u   // "PANC"
#define PANIC_RECORD_DEPTH  24            // backtrace entries kept
#define PANIC_RECORD_REASON 32            // the longest IDF reason, "Interrupt wdt timeout on CPU0", fits
#define PANIC_RECORD_TEXT   64            // bytes of an abort's message kept

typedef struct {
    uint32_t magic;
    uint32_t aborted;                    // 1: esp_system_abort() (abort(), a failed assert)
    uint32_t core;
    uint32_t pc;                         // the instruction that raised the panic
    uint32_t have_frame;                 // 1: cause, vaddr and ra are the exception frame's
    uint32_t cause;                      // Xtensa EXCCAUSE (IDF's PANIC_RSN_* for its pseudo causes); RISC-V mcause
    uint32_t vaddr;                      // Xtensa EXCVADDR; RISC-V mtval
    uint32_t ra;                         // RISC-V: the frame's return address register; Xtensa: 0
    uint32_t depth;                      // entries in bt
    uint32_t bt_corrupt;                 // the walk met an insane frame
    uint32_t bt_more;                    // the walk went on past bt
    // Xtensa: the backtrace's PCs, oldest last. RISC-V (no frame pointers to
    // walk): the stack pointer, then those of the 256 stack words above it
    // that point into code (code_word), in stack order: the return
    // addresses are among them.
    uint32_t bt[PANIC_RECORD_DEPTH];
    char     reason[PANIC_RECORD_REASON];// IDF's exception name for the port's panic
    char     text[PANIC_RECORD_TEXT];    // the abort's message (g_panic_abort_details)
    uint32_t check;
} panic_record_t;

// RTC memory: a panic restart leaves it as it is, power-on leaves garbage
// (the magic and the check word tell the two apart).
static RTC_NOINIT_ATTR panic_record_t s_rec;
// Set by the first panic of a boot (zeroed .bss at every boot): when both
// cores panic, the first record stays.
static bool s_recorded;

// Over every word between the magic and the check word: the magic is
// written after the check.
static uint32_t record_check(const panic_record_t* r) {
    const uint32_t* w = (const uint32_t*)r;
    uint32_t c = 0x5EED1234u;
    for (size_t i = 1; i < offsetof(panic_record_t, check) / sizeof(uint32_t); i++)
        c = ((c << 5) | (c >> 27)) ^ w[i];
    return c;
}

static void copy_str(char* dst, size_t len, const char* src) {
    size_t i = 0;
    if (src)
        for (; i < len - 1 && src[i]; i++) dst[i] = src[i];
    dst[i] = 0;
}

#if !CONFIG_IDF_TARGET_ARCH_XTENSA
// Arduino's hook takes a stack word for code when esp_ptr_executable() says
// so, and on the P4 that holds for every PSRAM address (the firmware's code
// runs from PSRAM), heap pointers included. Kept here: a word inside the
// firmware's code (the linker's _text_start.._text_end and
// _iram_text_start.._iram_text_end), and, when the panic's pc lies outside
// both (a loaded module's code), a word within PANIC_RECORD_NEAR of that pc:
// the same module.
extern char _text_start[], _text_end[], _iram_text_start[], _iram_text_end[];
#define PANIC_RECORD_NEAR 0x40000u

static bool fw_code(uint32_t a) {
    return (a >= (uint32_t)_text_start && a < (uint32_t)_text_end) ||
           (a >= (uint32_t)_iram_text_start && a < (uint32_t)_iram_text_end);
}

static bool code_word(uint32_t a, uint32_t pc) {
    if (fw_code(a)) return true;
    if (fw_code(pc)) return false;
    return (a > pc ? a - pc : pc - a) < PANIC_RECORD_NEAR;
}
#endif

// Arduino's __wrap_esp_panic_handler (cores/esp32/esp32-hal-misc.c) calls
// this with the backtrace it walked, before IDF's own handler prints and
// restarts. IDF's port handler has re-enabled the flash cache by then
// (port/panic_handler.c panic_enable_cache) and set g_exc_frames[core]
// (panic_handler). An abort reaches it as the exception panic_abort()
// raises on purpose (Xtensa: the IllegalInstruction of its "ill");
// g_panic_abort tells it apart, as esp_panic_handler does.
static void record_store(arduino_panic_info_t* info, void* arg) {
    (void)arg;
    if (s_recorded) return;
    s_recorded = true;
    s_rec.magic      = 0;
    s_rec.aborted    = g_panic_abort ? 1u : 0u;
    s_rec.core       = (uint32_t)info->core;
    s_rec.pc         = (uint32_t)info->pc;
    s_rec.have_frame = 0;
    s_rec.cause      = 0;
    s_rec.vaddr      = 0;
    s_rec.ra         = 0;
    if (info->core >= 0 && info->core < SOC_CPU_CORES_NUM && g_exc_frames[info->core]) {
#if CONFIG_IDF_TARGET_ARCH_XTENSA
        const XtExcFrame* xf = (const XtExcFrame*)g_exc_frames[info->core];
        s_rec.have_frame = 1;
        s_rec.cause      = (uint32_t)xf->exccause;
        s_rec.vaddr      = (uint32_t)xf->excvaddr;
#else
        const RvExcFrame* rf = (const RvExcFrame*)g_exc_frames[info->core];
        s_rec.have_frame = 1;
        s_rec.cause      = (uint32_t)rf->mcause;
        s_rec.vaddr      = (uint32_t)rf->mtval;
        s_rec.ra         = (uint32_t)rf->ra;
#endif
    }
#if CONFIG_IDF_TARGET_ARCH_XTENSA
    const unsigned n = info->backtrace_len < PANIC_RECORD_DEPTH ? info->backtrace_len : PANIC_RECORD_DEPTH;
    for (unsigned i = 0; i < n; i++) s_rec.bt[i] = info->backtrace[i];
    s_rec.depth      = n;
    s_rec.bt_corrupt = info->backtrace_corrupt ? 1u : 0u;
    s_rec.bt_more    = (info->backtrace_continues || info->backtrace_len > PANIC_RECORD_DEPTH) ? 1u : 0u;
#else
    // backtrace[0] is the stack pointer; the rest are the hook's stack words.
    unsigned n = 0;
    bool more = info->backtrace_continues;
    if (info->backtrace_len > 0) s_rec.bt[n++] = info->backtrace[0];
    for (unsigned i = 1; i < info->backtrace_len; i++) {
        if (!code_word(info->backtrace[i], s_rec.pc)) continue;
        if (n == PANIC_RECORD_DEPTH) {
            more = true;
            break;
        }
        s_rec.bt[n++] = info->backtrace[i];
    }
    s_rec.depth      = n;
    s_rec.bt_corrupt = 0;
    s_rec.bt_more    = more ? 1u : 0u;
#endif
    copy_str(s_rec.reason, sizeof(s_rec.reason), info->reason);
    copy_str(s_rec.text, sizeof(s_rec.text), g_panic_abort ? g_panic_abort_details : NULL);
    s_rec.check = record_check(&s_rec);
    s_rec.magic = PANIC_RECORD_MAGIC;
}

// ── The console's last output ───────────────────────────────────────────────
// Both ring sizes are powers of two: a write index is masked. With the
// record above this file keeps 5.4 KB of RTC memory (the ESP32-S3's RTC
// slow memory is 8 KB).
#define TAIL_MAGIC 0x4C494154u   // "TAIL"
#define TAIL_LOG   2048
#define TAIL_ROM   512

typedef struct {
    uint32_t magic;
    uint32_t log_w;              // bytes written to log this boot; the next goes to log[log_w % TAIL_LOG]
    uint32_t rom_w;              // the same for rom
    uint32_t prev_log_n;         // text bytes in prev_log: the previous boot's log ring, oldest first
    uint32_t prev_rom_n;         // the same for prev_rom
    char     log[TAIL_LOG];
    char     rom[TAIL_ROM];
    char     prev_log[TAIL_LOG];
    char     prev_rom[TAIL_ROM];
} console_tail_t;

// RTC memory, as the record: no check word (a ring changes with every byte);
// after power-on the magic does not match and the rings count as empty.
static RTC_NOINIT_ATTR console_tail_t s_tail;

// A ring (size bytes, w written in all) as text into out, oldest byte first;
// returns the text's length.
static uint32_t ring_text(const char* ring, uint32_t size, uint32_t w, char* out) {
    const uint32_t have = w < size ? w : size;
    const uint32_t start = w < size ? 0 : (w & (size - 1));
    uint32_t n = 0;
    for (uint32_t i = 0; i < have; i++) {
        const char c = ring[(start + i) & (size - 1)];
        if (c == '\r') continue;
        out[n++] = (c == '\n' || (c >= 0x20 && c <= 0x7E)) ? c : '.';
    }
    return n;
}

// The ROM's character output (channel 1), in front of the ROM's own routine.
// ets_printf runs it from tasks and from interrupt handlers, also while the
// flash cache is off: the code is in IRAM, the ring in RTC memory.
static void IRAM_ATTR rom_putc(char c) {
    s_tail.rom[s_tail.rom_w++ & (TAIL_ROM - 1)] = c;
    esp_rom_output_putc(c);
}

void panic_record_log(const char* s, size_t n) {
    if (!s) return;
    const uint32_t w = s_tail.log_w;
    for (size_t i = 0; i < n; i++) s_tail.log[(w + i) & (TAIL_LOG - 1)] = s[i];
    s_tail.log_w = w + (uint32_t)n;
}

size_t panic_record_log_tail(const char** text) {
    *text = s_tail.prev_log;
    return s_tail.magic == TAIL_MAGIC && s_tail.prev_log_n <= TAIL_LOG ? s_tail.prev_log_n : 0;
}

size_t panic_record_rom_tail(const char** text) {
    *text = s_tail.prev_rom;
    return s_tail.magic == TAIL_MAGIC && s_tail.prev_rom_n <= TAIL_ROM ? s_tail.prev_rom_n : 0;
}

void panic_record_tails_clear(void) {
    s_tail.prev_log_n = 0;
    s_tail.prev_rom_n = 0;
}

void panic_record_arm(void) {
    set_arduino_panic_handler(record_store, NULL);
    // The rings as the previous boot left them become that boot's tails;
    // this boot starts with empty rings.
    const bool had = s_tail.magic == TAIL_MAGIC;
    s_tail.prev_log_n = had ? ring_text(s_tail.log, TAIL_LOG, s_tail.log_w, s_tail.prev_log) : 0;
    s_tail.prev_rom_n = had ? ring_text(s_tail.rom, TAIL_ROM, s_tail.rom_w, s_tail.prev_rom) : 0;
    s_tail.log_w = 0;
    s_tail.rom_w = 0;
    s_tail.magic = TAIL_MAGIC;
    esp_rom_install_channel_putc(1, rom_putc);
}

bool panic_record_take(char* line, size_t line_len, char* brief, size_t brief_len) {
    const bool valid = s_rec.magic == PANIC_RECORD_MAGIC && s_rec.depth <= PANIC_RECORD_DEPTH &&
                       s_rec.check == record_check(&s_rec);
    s_rec.magic = 0;
    if (!valid) return false;
    s_rec.reason[PANIC_RECORD_REASON - 1] = 0;
    s_rec.text[PANIC_RECORD_TEXT - 1] = 0;
    const char* what = s_rec.aborted ? "abort" : (s_rec.reason[0] ? s_rec.reason : "panic");
    int n = snprintf(line, line_len, "pc=0x%08" PRIx32 " %s core=%" PRIu32, s_rec.pc, what, s_rec.core);
    if (s_rec.have_frame && n > 0 && (size_t)n < line_len)
        n += snprintf(line + n, line_len - n, " cause=%" PRIu32 " vaddr=0x%08" PRIx32, s_rec.cause, s_rec.vaddr);
#if CONFIG_IDF_TARGET_ARCH_XTENSA
    if (n > 0 && (size_t)n < line_len) n += snprintf(line + n, line_len - n, " bt=");
    for (uint32_t i = 0; i < s_rec.depth && n > 0 && (size_t)n < line_len; i++)
        n += snprintf(line + n, line_len - n, " 0x%08" PRIx32, s_rec.bt[i]);
#else
    if (s_rec.have_frame && n > 0 && (size_t)n < line_len)
        n += snprintf(line + n, line_len - n, " ra=0x%08" PRIx32, s_rec.ra);
    if (s_rec.depth > 0 && n > 0 && (size_t)n < line_len)
        n += snprintf(line + n, line_len - n, " sp=0x%08" PRIx32 " stack=", s_rec.bt[0]);
    for (uint32_t i = 1; i < s_rec.depth && n > 0 && (size_t)n < line_len; i++)
        n += snprintf(line + n, line_len - n, " 0x%08" PRIx32, s_rec.bt[i]);
#endif
    if (n > 0 && (size_t)n < line_len)
        n += snprintf(line + n, line_len - n, "%s%s", s_rec.bt_corrupt ? " |<-CORRUPTED" : "",
                      s_rec.bt_more ? " |<-CONTINUES" : "");
    if (s_rec.text[0] && n > 0 && (size_t)n < line_len)
        snprintf(line + n, line_len - n, " msg=\"%s\"", s_rec.text);
    snprintf(brief, brief_len, "%s at 0x%08" PRIx32, what, s_rec.pc);
    return true;
}

#else

void panic_record_arm(void) {}

bool panic_record_take(char* line, size_t line_len, char* brief, size_t brief_len) {
    (void)line; (void)line_len; (void)brief; (void)brief_len;
    return false;
}

void panic_record_log(const char* s, size_t n) { (void)s; (void)n; }

size_t panic_record_log_tail(const char** text) { *text = ""; return 0; }

size_t panic_record_rom_tail(const char** text) { *text = ""; return 0; }

void panic_record_tails_clear(void) {}

#endif
