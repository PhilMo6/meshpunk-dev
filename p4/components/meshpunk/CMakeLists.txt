# components/meshpunk — the firmware (../../../src) as one IDF component.
#
# The root platformio.ini's Arduino 2 envs build src/ for the S3 boards
# through PlatformIO's library builder; this component builds the same tree
# for the IDF 5 projects, p4/ (board define BOARD_TDISPLAY_P4, set
# build-wide in p4/CMakeLists.txt) and s3/ (the S3 board's define,
# s3/CMakeLists.txt). Sources are globbed at configure
# time, so a new file in src/ needs no edit here but does need a
# reconfigure: IDF reads this file in CMake script mode first
# (tools/cmake/scripts/component_get_requirements.cmake), where file(GLOB)
# may not carry CONFIGURE_DEPENDS. pioarduino reconfigures only when
# p4/CMakeLists.txt, p4/main/CMakeLists.txt, sdkconfig.defaults or
# dependencies.lock is newer than its CMake cache (builder/frameworks/
# espidf.py, is_cmake_reconfigure_required), so after adding a source file
# touch one of those, or the build links against the old file list.
#
# Object names: the same builder names each object after the source's path
# relative to the IDF tree, the build directory or p4/, and by bare file
# name for everything else (compile_source_files) — which is every file
# under src/ and lib/. Two same-named sources across those trees stop the
# build with "Multiple ways to build the same target"; the one pair today
# (MeshCore's and RadioLib's Utils.cpp) is handled in components/meshcore.
set(MESHPUNK_SRC "${CMAKE_CURRENT_LIST_DIR}/../../../src")
file(GLOB_RECURSE MESHPUNK_SOURCES
     "${MESHPUNK_SRC}/*.c" "${MESHPUNK_SRC}/*.cpp" "${MESHPUNK_SRC}/*.S")

# Not in the P4 build:
#  - src/updater/: the standalone updater program; it defines its own
#    setup()/loop(). It builds in a project of its own, ../../updater (env
#    meshpunk_p4_updater).
# The USB-OTG subsystem (src/usb/, usb_fs.cpp, usb_manager.cpp) and the peer
# link (tdeck_link.cpp) build for this board: the P4's USB 2.0 OTG
# high-speed pair reaches the USB-C port USB1 and the USB-A host socket (the
# board schematic; docs/P4_PORT_PLAN_2026-10-12.md §9). Every other
# board-specific file compiles to nothing outside its own BOARD_<NAME>
# define and needs no exclusion.
list(FILTER MESHPUNK_SOURCES EXCLUDE REGEX "/src/updater/")

# This component serves two projects: p4/ (the T-Display P4) and s3/ (the
# S3 boards, which add ../p4/components to their component search path).
# IDF_TARGET is set while IDF expands component requirements; sdkconfig
# values are not, so the chip decides the list below.
set(MESHPUNK_REQUIRES
    # the vendored libraries (p4/components/<name> -> ../../../lib/<lib>)
    arduino-esp32 lvgl luavgl lua meshcore ed25519 elf_loader radiolib
    tinygpsplus audioi2s crypto rtclib busio
    # Arduino's BLE library with the MESHPUNK destructor fixes
    # (p4/libraries/arduino_ble; the projects add its directory)
    arduino_ble
    # ESP-IDF components src/ includes directly
    esp_mm esp_partition app_update mbedtls esp_wifi lwip esp_netif
    driver esp_driver_gpio esp_hw_support esp_system esp_timer heap
    freertos soc esp_rom spi_flash nvs_flash vfs esp_psram
    # the I2C master driver (driver/i2c_master.h; `driver` requires it
    # publicly, named here for the include anyway)
    esp_driver_i2c
    # ESP-IDF components the Arduino storage headers include (Audio.h
    # brings in FFat.h -> wear_levelling.h, SD.h -> diskio.h (fatfs),
    # SD_MMC.h -> driver/sdmmc_types.h); the Arduino component requires
    # them privately, so they do not propagate to us.
    fatfs wear_levelling sdmmc esp_driver_sdmmc
    # the USB host library (src/usb/usb_core.cpp) and esp_tinyusb with
    # the TinyUSB core (src/usb/usb_msc_dev.cpp, drive mode)
    usb espressif__esp_tinyusb espressif__tinyusb)
if(IDF_TARGET STREQUAL "esp32p4")
    list(APPEND MESHPUNK_REQUIRES
        # the T-Display P4 board layer and display backend: MIPI-DSI panel
        # (esp_lcd_mipi_dsi.h), esp-hosted's transport config (the C6 reset
        # callback, esp_hosted_transport_config.h — libraries/esp_hosted)
        esp_lcd esp_hosted
        # the camera (src/camera/): esp_video's capture device over the
        # MIPI-CSI receiver and the ISP; it brings the sensor driver
        # component (esp_cam_sensor) and IDF's camera drivers with it. The
        # JPEG encoder and the pixel-processing accelerator make the picture
        # files and the viewfinder pictures, the JPEG decoder the pictures of
        # a USB camera; esp_ipa holds the sensor's tuning table (see below).
        espressif__esp_video esp_driver_jpeg esp_driver_ppa espressif__esp_ipa)
elseif(IDF_TARGET STREQUAL "esp32s3")
    list(APPEND MESHPUNK_REQUIRES
        # the S3 boards' libraries (s3/components): the panels' display
        # library, the GT911 touch driver (T-Deck, Wio L2), the T-Deck
        # microphone ADC and the SD card library of the SPI card slots
        lovyangfx sensorslib es7210 sd
        # Arduino's WiFiGeneric.h includes network_provisioning/manager.h
        # when CONFIG_NETWORK_PROV_NETWORK_TYPE_WIFI, which that component's
        # Kconfig selects on a chip with its own WiFi; the Arduino component
        # requires it only privately (its manifest).
        espressif__network_provisioning)
endif()

idf_component_register(
    SRCS ${MESHPUNK_SOURCES}
    INCLUDE_DIRS "${MESHPUNK_SRC}"
    REQUIRES ${MESHPUNK_REQUIRES})

# The camera's tuning table. esp_ipa generates it from the sensor's JSON file
# (esp_video_ipa_config.c, with esp_ipa_pipeline_get_config) into its own
# archive, and its prebuilt libraries (libesp_ipa*.a, esp_ipa 2.4.0 and
# 2.5.0) carry a second object of the same name that holds Espressif's test
# tables. The one caller is esp_video; in this build's link order esp_video's
# archive stands after esp_ipa's and before the prebuilt library, so the
# linker resolved the call from the prebuilt one and esp_video found no table
# for "OV2710" ("failed to get configuration to initialize ISP controller",
# no ISP pipeline controller). With the symbol undefined from the start the
# linker takes the first definition in its path, the generated one.
if(IDF_TARGET STREQUAL "esp32p4")
    target_link_libraries(${COMPONENT_LIB} INTERFACE "-u esp_ipa_pipeline_get_config")
endif()

# The panic record (src/panic_record.c): esp_system's call to
# esp_panic_handler reaches Arduino's __wrap_esp_panic_handler first
# (cores/esp32/esp32-hal-misc.c), which hands the panic to the handler set
# with set_arduino_panic_handler(); the record keeps the panic's place in RTC
# memory for the next boot. On the S3 boards the one USB port carries the
# serial console, and in USB host mode nothing receives IDF's panic print;
# on the P4 a crash with nothing attached to its console leaves no trace.
# The Arduino component defines the wrapper but passes no --wrap option.
# IDF passes one itself only under
# CONFIG_BT_LE_CONTROLLER_LOG_WRAP_PANIC_HANDLER_ENABLE (bt/controller/
# CMakeLists.txt), an option of the C2, C5, C6 and H2 BLE controllers.
if(IDF_TARGET STREQUAL "esp32s3" OR IDF_TARGET STREQUAL "esp32p4")
    target_link_options(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_panic_handler")
endif()

# The release builds' first-boot data pack (the envs meshpunk_p4_release and
# s3/'s meshpunk_<board>_release: -DMESHPUNK_EMBED_PACK=1). ../make_data_pack.py
# writes it to the building project's pack/ (p4/pack or s3/pack, each filtered
# for its board). PlatformIO generates <build dir>/data_pack.bin.S from the
# env's board_build.embed_files; this declaration is what puts that file among
# this component's sources, so it is assembled and linked.
if(MESHPUNK_EMBED_PACK)
    idf_build_get_property(project_dir PROJECT_DIR)
    target_add_binary_data(${COMPONENT_LIB}
        "${project_dir}/pack/data_pack.bin" BINARY)
endif()
