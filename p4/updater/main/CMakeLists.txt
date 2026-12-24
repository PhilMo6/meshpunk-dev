# main — the updater program (../../../src/updater/main_updater.cpp) with the
# board layer, the panel backend, the SDMMC backend and SLog, and the
# project's Arduino hook (meshpunk_p4_updater.cpp). Arduino's
# cores/esp32/main.cpp is app_main() and runs the program's setup()/loop().
#
# ../CMakeLists.txt sets COMPONENTS main: the IDF components of the build are
# the ones required below and the ones they require, besides the managed
# components (idf_component.yml).
set(MESHPUNK_SRC "${CMAKE_CURRENT_LIST_DIR}/../../../src")
set(MESHPUNK_LIB "${CMAKE_CURRENT_LIST_DIR}/../../../lib")

idf_component_register(
    SRCS "meshpunk_p4_updater.cpp"
         "${MESHPUNK_SRC}/updater/main_updater.cpp"
         "${MESHPUNK_SRC}/meshpunk_sync.cpp"
         # SLog's call into the crash record, which the updater does not keep
         "${MESHPUNK_SRC}/updater/panic_record_updater.cpp"
         "${MESHPUNK_SRC}/boards/tdisplay_p4_board.cpp"
         "${MESHPUNK_SRC}/display/display_tdisplay_p4.cpp"
         # the panel backend's feed calls of the screen copy, which the
         # updater has no reader of
         "${MESHPUNK_SRC}/updater/screen_out_updater.cpp"
         "${MESHPUNK_SRC}/storage/sd_tdisplay_p4.cpp"
    INCLUDE_DIRS
         "${MESHPUNK_SRC}"
         # <Fonts/Font16.h>: the glyph table of the updater's panel text
         "${MESHPUNK_LIB}/TFT_eSPI"
         # <MeshCore.h>, which meshpunk_sync.h includes (headers only)
         "${MESHPUNK_LIB}/MeshCore/src"
    REQUIRES
         arduino-esp32 esp_lcd esp_driver_i2c esp_hosted esp_hw_support
         esp_mm esp_psram fatfs sdmmc esp_driver_sdmmc app_update mbedtls
         esp_partition driver esp_driver_gpio esp_system esp_rom freertos
         vfs)

# Keep the strong shouldPrintChipDebugReport() in meshpunk_p4_updater.cpp over
# the weak one in Arduino's main.cpp: without -u the linker never opens that
# archive member (see meshpunk_p4_updater.cpp).
target_link_libraries(${COMPONENT_LIB} INTERFACE "-u _Z26shouldPrintChipDebugReportv")
