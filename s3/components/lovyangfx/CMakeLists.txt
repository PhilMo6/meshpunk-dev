# components/lovyangfx — lib/LovyanGFX 1.2.27, the display library of the S3
# boards' panels (src/boards/*_lgfx.h). The source list is the library's own
# ESP-IDF list (lib/LovyanGFX/boards.cmake/esp-idf.cmake) without the other
# chips' platform folders (esp32c3, esp32s2, esp32p4), without
# platforms/arduino_default (compiled to nothing under ESP_PLATFORM, its
# #if chain) and without the two 8-bit parallel buses: pioarduino's builder
# names the objects of sources outside the project and the IDF tree by bare
# file name, and arduino_default's Bus_SPI.cpp and common.cpp and the two
# Bus_Parallel8.cpp files share names with platforms/esp32 files ("Multiple
# ways to build the same target"); no panel here is parallel. The Arduino
# component is required: with ARDUINO defined (it
# defines it publicly) the library's ESP32 SPI layer shares Arduino's SPI
# object and bus lock (platforms/esp32/common.cpp, spi::init and
# beginTransaction) — the T-Deck's panel shares its bus with the radio and
# the SD card.
set(LGFX_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../../lib/LovyanGFX")
file(GLOB LGFX_SOURCES
     "${LGFX_ROOT}/src/lgfx/Fonts/efont/*.c"
     "${LGFX_ROOT}/src/lgfx/Fonts/IPA/*.c"
     "${LGFX_ROOT}/src/lgfx/Fonts/lvgl/*.c"
     "${LGFX_ROOT}/src/lgfx/utility/*.c"
     "${LGFX_ROOT}/src/lgfx/v1/*.cpp"
     "${LGFX_ROOT}/src/lgfx/v1/lv_font/*.c"
     "${LGFX_ROOT}/src/lgfx/v1/misc/*.cpp"
     "${LGFX_ROOT}/src/lgfx/v1/panel/*.cpp"
     "${LGFX_ROOT}/src/lgfx/v1/platforms/esp32/*.cpp"
     "${LGFX_ROOT}/src/lgfx/v1/platforms/esp32s3/*.cpp"
     "${LGFX_ROOT}/src/lgfx/v1/touch/*.cpp")
list(FILTER LGFX_SOURCES EXCLUDE REGEX "/Bus_Parallel8\\.cpp$")
idf_component_register(
    SRCS ${LGFX_SOURCES}
    INCLUDE_DIRS "${LGFX_ROOT}/src"
    REQUIRES arduino-esp32 nvs_flash efuse esp_lcd driver esp_timer esp_mm)
