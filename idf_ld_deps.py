"""PlatformIO extra script for the IDF 5 projects: the app's preprocessed
linker script depends on the build's sdkconfig.h.

pioarduino's espidf builder writes $BUILD_DIR/memory.ld from the chip's
memory.ld.in through an SCons Command whose only source is the .ld.in
(builder/frameworks/espidf.py, preprocess_linker_file), while the result is
computed from sdkconfig.h (the RTC reserve, the cache and PSRAM layout). So
after a sdkconfig change the build kept the old memory.ld; turning
CONFIG_BOOTLOADER_SKIP_VALIDATE_IN_DEEP_SLEEP on (s3/, 2026-11-24) then
failed the link: ".rtc_reserved will not fit in region rtc_reserved_seg",
the segment still sized without the bootloader's 16 bytes.
"""
Import("env")  # noqa: F821  (SCons)

env.Depends("$BUILD_DIR/memory.ld", "$BUILD_DIR/config/sdkconfig.h")  # noqa: F821
