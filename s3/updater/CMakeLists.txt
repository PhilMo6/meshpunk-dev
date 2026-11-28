cmake_minimum_required(VERSION 3.16)

# The updater program of the `updater` partition (../../meshpunk_custom_16Mb.csv),
# src/updater/main_updater.cpp, for the S3 boards on ESP-IDF 5, as an ESP-IDF
# project of its own: platformio.ini's envs pass -DMESHPUNK_BOARD=<name>
# (board_build.cmake_extra_args). Its managed components are the ones
# main/idf_component.yml installs (the Arduino core and its dependency set);
# the firmware project's (../main/idf_component.yml) are not part of it.
if(NOT MESHPUNK_BOARD)
    message(FATAL_ERROR "MESHPUNK_BOARD is not set (tdeck, heltec or wio_l2)")
endif()

# The S3 boards' library wrappers (../components): lovyangfx for the panels
# and sd (lib/SD) for the T-Deck's card; the build takes only the ones main
# requires.
list(APPEND EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../components")
# ESP-IDF 5.5.6's SD/MMC protocol layer with the MESHPUNK stop command after
# a failed transfer, built in place of IDF's components/sdmmc
# (../../p4/libraries/sdmmc/MESHPUNK.md), as in the firmware.
list(APPEND EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../p4/libraries/sdmmc")

# Settings: the S3 chip and board settings (../sdkconfig.chip, which the
# firmware reads too), then the updater's (sdkconfig.defaults).
set(SDKCONFIG_DEFAULTS "${CMAKE_CURRENT_LIST_DIR}/../sdkconfig.chip"
                       "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.defaults")

# The build is main, the components it requires, and every component the
# component manager installs for this project. PlatformIO's builder takes the
# build flags of generic files from the __pio_env component it adds to the IDF
# tree, and stops when the build has no such component. A tree used with bare
# idf.py has none.
set(COMPONENTS main)
if(EXISTS "$ENV{IDF_PATH}/components/__pio_env")
    list(APPEND COMPONENTS __pio_env)
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(meshpunk_s3_updater)

# Build-wide definitions, which reach every component (Arduino and IDF
# included); appending after project() is the documented place.
# BOARD_HAS_PSRAM: Arduino's String allows a capacity of 3,145,728 bytes
# instead of 65,535 (WString.h, CAPACITY_MAX), and LovyanGFX's miniz
# allocates from PSRAM (lgfx_miniz.c), as in the firmware. Serial =
# the chip's USB-Serial-JTAG port (HWCDC): HardwareSerial.h and HWCDC.cpp
# select it when ARDUINO_USB_MODE and ARDUINO_USB_CDC_ON_BOOT are both 1, as
# in the firmware (../CMakeLists.txt). The board select for the board
# backends (src/boards/board_pins.h). The firmware's radio, LoRa and BLE
# definitions are not used by the updater's sources or the headers they
# include.
set(UPDATER_DEFINITIONS
    "BOARD_HAS_PSRAM=1"
    "ARDUINO_USB_MODE=1"
    "ARDUINO_USB_CDC_ON_BOOT=1")
if(MESHPUNK_BOARD STREQUAL "tdeck")
    list(APPEND UPDATER_DEFINITIONS "BOARD_TDECK")
elseif(MESHPUNK_BOARD STREQUAL "heltec")
    list(APPEND UPDATER_DEFINITIONS "BOARD_HELTEC_V4")
elseif(MESHPUNK_BOARD STREQUAL "wio_l2")
    list(APPEND UPDATER_DEFINITIONS "BOARD_WIO_L2")
else()
    message(FATAL_ERROR "no updater for MESHPUNK_BOARD=${MESHPUNK_BOARD}")
endif()
idf_build_set_property(COMPILE_DEFINITIONS "${UPDATER_DEFINITIONS}" APPEND)
