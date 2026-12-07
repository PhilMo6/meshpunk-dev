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

#ifdef __cplusplus
}
#endif
