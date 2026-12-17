// panic_record.h — where the last panic happened, kept across the restart.
//
// The S3 and P4 builds (panic_record.c): a handler registered with
// Arduino's set_arduino_panic_handler() stores the faulting address, the
// exception cause and address and what Arduino's hook collected of the call
// chain in RTC memory, which a panic restart leaves as it is. On the S3
// that is the backtrace; on the P4 (RISC-V, no frame pointers) the return
// address register, the stack pointer and the stack words that point into
// code. Arduino's hook is its __wrap_esp_panic_handler, which the build
// turns on with -Wl,--wrap (components/meshpunk/CMakeLists.txt). The next
// boot reads the record back (main.cpp's reset-reason block: the "Crash
// last boot" notification and L:/crash_log). On the S3 boards the one USB
// port carries the serial console, and in USB host mode nothing receives
// IDF's panic print; on the P4 a crash with no console attached leaves no
// other trace. Every other build compiles stubs that never have a record.
//
// The console's last output is kept the same way, in two rings in RTC
// memory: the firmware's own log lines (panic_record_log, called by SLog)
// and what goes through the ROM's character output (ets_printf: the ROM's
// messages and the Bluetooth controller's, its assertions among them),
// copied by a hook panic_record_arm() installs in front of the ROM's own
// routine. A controller assertion halts inside its interrupt handler and
// ends as an interrupt watchdog reset; its text is in the ROM ring.
// panic_record_arm() first sets the previous boot's rings aside (in RTC
// memory too), so this boot's output does not overwrite them before the
// reset-reason block writes them to L:/crash_log.
#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// Registers the handler; the first thing setup() does.
void panic_record_arm(void);

// The panic that ended the last boot, then cleared: `line` gets the whole
// record (S3: "pc=0x... LoadProhibited core=N cause=28 vaddr=0x... bt=
// 0x..."; P4: "pc=0x... Load access fault core=N cause=5 vaddr=0x...
// ra=0x... sp=0x... stack= 0x..."), `brief` the short form for the
// notification ("LoadProhibited at 0x...").
// False when the last boot did not end in a recorded panic.
bool panic_record_take(char* line, size_t line_len, char* brief, size_t brief_len);

// Appends n bytes of console output to this boot's log ring. From any task,
// not from an interrupt handler. Callers are not locked against each other
// here (SLog calls it under its own lock): where two write at once a byte
// may be lost.
void panic_record_log(const char* s, size_t n);

// The previous boot's rings as text, oldest byte first: sets *text (not
// NUL-terminated) and returns its length, 0 when that boot left none. A
// carriage return is left out; any other control byte but a line feed, and
// a byte above 0x7E, reads as '.'. The log ring holds the last 2,048 bytes,
// the ROM ring the last 512. Valid until panic_record_tails_clear(), which
// the reset-reason block calls at every boot.
size_t panic_record_log_tail(const char** text);
size_t panic_record_rom_tail(const char** text);
void   panic_record_tails_clear(void);

#ifdef __cplusplus
}
#endif
