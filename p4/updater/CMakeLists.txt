cmake_minimum_required(VERSION 3.16)

# The updater program of the `updater` partition (../partitions_meshpunk_p4.csv),
# src/updater/main_updater.cpp, as an ESP-IDF project of its own: platformio.ini
# env meshpunk_p4_updater. Its managed components are the ones
# main/idf_component.yml installs (the Arduino core and its dependency set);
# the firmware project's (../main/idf_component.yml) are not part of it.

# Settings: the board's hardware settings (../sdkconfig.board, which the
# firmware reads too), then the updater's (sdkconfig.defaults).
set(SDKCONFIG_DEFAULTS "${CMAKE_CURRENT_LIST_DIR}/../sdkconfig.board"
                       "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.defaults")

# ESP-IDF 5.5.6's SD/MMC protocol layer with the MESHPUNK stop command after
# a failed transfer, built in place of IDF's components/sdmmc
# (../libraries/sdmmc/MESHPUNK.md), as in the firmware.
list(APPEND EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../libraries/sdmmc")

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
project(meshpunk_p4_updater)

# Build-wide definitions, which reach every component (Arduino and IDF
# included); appending after project() is the documented place. The board
# select for the board backends (src/boards/board_pins.h), and
# BOARD_HAS_PSRAM, with which Arduino's String allows a capacity of 3,145,728
# bytes instead of 65,535 (WString.h, CAPACITY_MAX), as in the firmware. The
# firmware's radio, LoRa and BLE definitions (../CMakeLists.txt) are not used
# by the updater's sources or the headers they include.
idf_build_set_property(COMPILE_DEFINITIONS "BOARD_TDISPLAY_P4;BOARD_HAS_PSRAM=1" APPEND)
