# main — the updater program (../../../src/updater/main_updater.cpp) for the
# board MESHPUNK_BOARD names, with the main build's backends it runs on and
# SLog, and the project's Arduino hook (meshpunk_s3_updater.cpp). Arduino's
# cores/esp32/main.cpp is app_main() and runs the program's setup()/loop().
#
# ../CMakeLists.txt sets COMPONENTS main: the IDF components of the build are
# the ones required below and the ones they require, besides the managed
# components (idf_component.yml). The sources depend on the board; the
# requirements cannot (IDF reads them in an early script-mode pass that does
# not see the project's cache variables), so they are the union of the
# boards'.
set(MESHPUNK_SRC "${CMAKE_CURRENT_LIST_DIR}/../../../src")
set(MESHPUNK_LIB "${CMAKE_CURRENT_LIST_DIR}/../../../lib")

set(UPDATER_SRCS
    "meshpunk_s3_updater.cpp"
    "${MESHPUNK_SRC}/updater/main_updater.cpp"
    "${MESHPUNK_SRC}/meshpunk_sync.cpp"
    # SLog's call into the crash record, which the updater does not keep
    "${MESHPUNK_SRC}/updater/panic_record_updater.cpp")
if(MESHPUNK_BOARD STREQUAL "tdeck")
    # The card on the FSPI bus the panel and the radio share, through lib/SD.
    list(APPEND UPDATER_SRCS "${MESHPUNK_SRC}/storage/sd_spi.cpp")
elseif(MESHPUNK_BOARD STREQUAL "heltec")
    # The card on the HSPI bus the panel shares (board_sd_spi() in
    # main_updater.cpp), through lib/SD.
    list(APPEND UPDATER_SRCS "${MESHPUNK_SRC}/storage/sd_spi.cpp")
elseif(MESHPUNK_BOARD STREQUAL "wio_l2")
    # The expander rails, panel reset and LP5814 backlight; the SDMMC card,
    # which sd_wio_l2.cpp mounts on core 1 (core1_job.cpp).
    list(APPEND UPDATER_SRCS
         "${MESHPUNK_SRC}/boards/wio_l2_board.cpp"
         "${MESHPUNK_SRC}/boards/core1_job.cpp"
         "${MESHPUNK_SRC}/storage/sd_wio_l2.cpp")
endif()

idf_component_register(
    SRCS ${UPDATER_SRCS}
    INCLUDE_DIRS
         "${MESHPUNK_SRC}"
         # <MeshCore.h>, which meshpunk_sync.h includes (headers only)
         "${MESHPUNK_LIB}/MeshCore/src"
    REQUIRES
         arduino-esp32 lovyangfx sd fatfs sdmmc esp_driver_sdmmc app_update
         mbedtls esp_partition driver esp_driver_gpio esp_hw_support
         esp_psram esp_system esp_rom freertos vfs)

# Keep the strong shouldPrintChipDebugReport() in meshpunk_s3_updater.cpp over
# the weak one in Arduino's main.cpp: without -u the linker never opens that
# archive member (see meshpunk_s3_updater.cpp).
target_link_libraries(${COMPONENT_LIB} INTERFACE "-u _Z26shouldPrintChipDebugReportv")
