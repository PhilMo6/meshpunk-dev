#pragma once

// USB flash guards: no-ops in the module. The firmware's protocol stdio
// wrappers (elf_host.cpp proto_fopen ... proto_mkdir, elf_fwrite) take the
// guard around every write to the internal drive. Same declaration homes as
// the firmware header.

struct UsbFlashGuard   { UsbFlashGuard() {} };
struct UsbFlashGuardIf { explicit UsbFlashGuardIf(bool) {} };
inline void usb_flash_guard_begin() {}
inline void usb_flash_guard_end()   {}
