// panic_record_updater.cpp — the crash record's log call for the updater
// programs (contract: src/panic_record.h). SLog (src/meshpunk_sync.h) hands
// every line it prints to panic_record_log(). The updaters keep no crash
// record and do not compile src/panic_record.c, so the call does nothing in
// them. src/updater/ is not part of the firmware build
// (p4/components/meshpunk/CMakeLists.txt).

#include "panic_record.h"

void panic_record_log(const char*, size_t) {}
