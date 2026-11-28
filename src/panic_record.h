// panic_record.h — where the last panic happened, kept across the restart.
//
// ESP-IDF 5 S3 builds (panic_record.c): a handler registered with Arduino's
// set_arduino_panic_handler() stores the faulting address, the exception
// cause and address and the backtrace in RTC memory, which a panic restart
// leaves as it is. Arduino's hook is its __wrap_esp_panic_handler, which the
// build turns on with -Wl,--wrap (components/meshpunk/CMakeLists.txt). The
// next boot reads the record back (main.cpp's reset-reason block: the
// "Crash last boot" notification and L:/crash_log). The record exists for
// boards whose only USB port carries the serial console: in USB host mode
// nothing receives IDF's panic print. Every other build compiles stubs that
// never have a record.
#pragma once

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// Registers the handler; the first thing setup() does.
void panic_record_arm(void);

// The panic that ended the last boot, then cleared: `line` gets the whole
// record ("pc=0x... LoadProhibited core=N cause=28 vaddr=0x... bt= 0x..."),
// `brief` the short form for the notification ("LoadProhibited at 0x...").
// False when the last boot did not end in a recorded panic.
bool panic_record_take(char* line, size_t line_len, char* brief, size_t brief_len);

#ifdef __cplusplus
}
#endif
