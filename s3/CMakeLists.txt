cmake_minimum_required(VERSION 3.16)

# The board this build is for: platformio.ini passes -DMESHPUNK_BOARD=<name>
# (board_build.cmake_extra_args) — tdeck, heltec or wio_l2.
if(NOT MESHPUNK_BOARD)
    message(FATAL_ERROR "MESHPUNK_BOARD is not set (tdeck, heltec or wio_l2)")
endif()
if(NOT EXISTS "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.${MESHPUNK_BOARD}")
    message(FATAL_ERROR "no sdkconfig.${MESHPUNK_BOARD} for MESHPUNK_BOARD=${MESHPUNK_BOARD}")
endif()

# The firmware and the library wrappers every board shares are the P4
# project's components (../p4/components: components/meshpunk globs src/,
# the others point at lib/); this project's components/ holds the wrappers of
# the libraries only the S3 boards build.
list(APPEND EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../p4/components")
# Arduino 3.3.12's BLE library with the MESHPUNK destructor fixes, built in
# place of the Arduino component's copy (sdkconfig.defaults,
# CONFIG_ARDUINO_SELECTIVE_BLE; ../p4/libraries/arduino_ble/MESHPUNK.md).
list(APPEND EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../p4/libraries/arduino_ble")
# ESP-IDF 5.5.6's SD/MMC protocol layer with the MESHPUNK stop command after
# a failed transfer, built in place of IDF's components/sdmmc
# (../p4/libraries/sdmmc/MESHPUNK.md).
list(APPEND EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../p4/libraries/sdmmc")
# ESP-IDF 5.5.6's USB host library with the MESHPUNK edits listed in
# libraries/usb/MESHPUNK.md, built in place of IDF's components/usb.
list(APPEND EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/libraries/usb")

# Settings: the S3 chip and board settings (sdkconfig.chip, which the updater
# project in updater/ reads too), the firmware's (sdkconfig.defaults), then
# the board's own. ESP-IDF reads them when it creates sdkconfig.<env>, so
# that file has to be deleted for a change here to take effect.
set(SDKCONFIG_DEFAULTS "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.chip"
                       "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.defaults"
                       "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.${MESHPUNK_BOARD}")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(meshpunk_s3)

# Build-wide definitions: the IDF form of the root platformio.ini's
# build_flags ([meshpunk_base] plus the board's env). They reach every
# component, Arduino and IDF included (component registration reads this
# property through a generator expression, tools/cmake/component.cmake).
# The flags only the mesh protocol reads (MAX_CONTACTS, OFFLINE_QUEUE_SIZE,
# WRAPPER_CLASS, BLE_PIN_CODE, BLE_NAME_PREFIX, BLE_DEBUG_LOGGING) are not
# repeated: the protocol is an ELF module built with its own flags.
set(MESHPUNK_DEFINITIONS
    # Arduino's String may grow to 3 MB (WString.h CAPACITY_MAX; 65,535
    # without it), its buffers still from realloc (internal RAM below
    # CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL, 4096); the audio library's AAC
    # decoder adds SBR on the S3 (aac_decoder.h); LovyanGFX's miniz allocates
    # from PSRAM (lgfx_miniz.c).
    "BOARD_HAS_PSRAM=1"
    # Serial = the chip's USB-Serial-JTAG port (HWCDC): HardwareSerial.h and
    # HWCDC.cpp select it when both are 1, the board definitions'
    # ARDUINO_USB_MODE=1 with the root build's ARDUINO_USB_CDC_ON_BOOT=1.
    "ARDUINO_USB_MODE=1"
    "ARDUINO_USB_CDC_ON_BOOT=1"
    # The radio object type (src/main.cpp) and the defaults CustomSX1262.h
    # programs in begin().
    "RADIO_CLASS=CustomSX1262"
    "LORA_FREQ=910.525"
    "LORA_BW=62.5"
    "LORA_SF=7"
    "LORA_TX_POWER=20"
    # mesh_store.h: MSTORE_MAX_CHANNELS mirrors this value.
    "MAX_GROUP_CHANNELS=20"
    # BLE companion: NimBLE host and the chip's own controller
    # (sdkconfig.defaults, Bluetooth block), transport class
    # src/radio/punk_serial_ble.cpp.
    "BLE_COMPANION_ENABLED=1")

if(MESHPUNK_BOARD STREQUAL "tdeck")
    list(APPEND MESHPUNK_DEFINITIONS
        "BOARD_TDECK"
        # TX power is RADIATED dBm everywhere in the UI (src/main.cpp caps the
        # setting at this).
        "MAX_LORA_TX_POWER=20")
elseif(MESHPUNK_BOARD STREQUAL "heltec")
    list(APPEND MESHPUNK_DEFINITIONS
        "BOARD_HELTEC_V4"
        # RF front-end control lines (names match the MeshCore heltec_v4
        # variant the FEM driver was copied from, src/boards/heltec_fem.cpp).
        "P_LORA_PA_POWER=7"
        "P_LORA_GC1109_PA_EN=2"
        "P_LORA_GC1109_PA_TX_EN=46"
        "P_LORA_KCT8103L_PA_CSD=2"
        "P_LORA_KCT8103L_PA_CTX=5"
        # -1/-1 makes MeshCore's ESP32Board::begin() skip Wire.begin(): the
        # generic esp32s3 variant's default I2C pins 8/9 are the radio's NSS
        # and SCK on this board.
        "PIN_BOARD_SDA=-1"
        "PIN_BOARD_SCL=-1"
        # The Heltec radio path subtracts the FEM gain curve before
        # setOutputPower (max 22 radiated).
        "MAX_LORA_TX_POWER=22")
elseif(MESHPUNK_BOARD STREQUAL "wio_l2")
    list(APPEND MESHPUNK_DEFINITIONS
        "BOARD_WIO_L2"
        # -1/-1 makes MeshCore's ESP32Board::begin() skip Wire.begin(): the
        # generic esp32s3 variant's default I2C pins 8/9 are this board's
        # LoRa BUSY and DIO1.
        "PIN_BOARD_SDA=-1"
        "PIN_BOARD_SCL=-1"
        "MAX_LORA_TX_POWER=20")
else()
    message(FATAL_ERROR "unknown MESHPUNK_BOARD ${MESHPUNK_BOARD}")
endif()
# The release builds (platformio.ini envs meshpunk_<board>_release pass
# -DMESHPUNK_EMBED_PACK=1): src/main.cpp then carries the first-boot data
# pack, which those envs link in (board_build.embed_files).
if(MESHPUNK_EMBED_PACK)
    list(APPEND MESHPUNK_DEFINITIONS "MESHPUNK_EMBED_PACK=1")
endif()
idf_build_set_property(COMPILE_DEFINITIONS "${MESHPUNK_DEFINITIONS}" APPEND)

# Arduino's USB device classes need its arduino_tinyusb component
# (CONFIG_TINYUSB_ENABLED), which the core's IDF-component form does not
# carry; TinyUSB here is esp_tinyusb (drive mode, src/usb/usb_msc_dev.cpp).
# Two core files are gated on CONFIG_TINYUSB_MSC_ENABLED alone, a name
# esp_tinyusb's Kconfig defines too, so with drive mode built they would
# compile against the absent glue: they are left out of the core's build.
idf_component_get_property(arduino_dir espressif__arduino-esp32 COMPONENT_DIR)
idf_component_get_property(arduino_lib espressif__arduino-esp32 COMPONENT_LIB)
set_source_files_properties(
    "${arduino_dir}/cores/esp32/USBMSC.cpp"
    "${arduino_dir}/cores/esp32/FirmwareMSC.cpp"
    TARGET_DIRECTORY ${arduino_lib}
    PROPERTIES HEADER_FILE_ONLY TRUE)
