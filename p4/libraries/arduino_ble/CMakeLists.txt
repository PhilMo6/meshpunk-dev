# arduino_ble — Arduino 3.3.12's BLE library (libraries/BLE of the
# espressif/arduino-esp32 component) as a component of its own, with the
# MESHPUNK destructor edits listed in MESHPUNK.md.
#
# The projects build it in place of the Arduino component's copy:
# sdkconfig.defaults turns CONFIG_ARDUINO_SELECTIVE_BLE off, and with it off
# the Arduino component compiles none of libraries/BLE/src and leaves that
# directory off its include path (its CMakeLists.txt, ARDUINO_ALL_LIBRARIES),
# so BLEDevice.h and the rest are this directory's.
#
# With the Arduino component's copy built as well, two BLEDevice.h would be
# on the include path and every class defined twice in the link. A generated
# sdkconfig.<env> keeps the values it was made with, so one made before
# sdkconfig.defaults turned BLE off still builds the Arduino copy. IDF's
# requirements pass (CMAKE_BUILD_EARLY_EXPANSION) runs without the sdkconfig.
if(NOT CMAKE_BUILD_EARLY_EXPANSION AND
   (NOT CONFIG_ARDUINO_SELECTIVE_COMPILATION OR CONFIG_ARDUINO_SELECTIVE_BLE))
    message(FATAL_ERROR
        "arduino_ble: the Arduino component builds its own BLE library "
        "(CONFIG_ARDUINO_SELECTIVE_COMPILATION='${CONFIG_ARDUINO_SELECTIVE_COMPILATION}', "
        "CONFIG_ARDUINO_SELECTIVE_BLE='${CONFIG_ARDUINO_SELECTIVE_BLE}'). "
        "sdkconfig.defaults turns it off; delete the generated sdkconfig.<env> "
        "so the build makes it again from the defaults.")
endif()

# The source list is the Arduino component's ARDUINO_LIBRARY_BLE_SRCS.
idf_component_register(
    SRCS
        "src/BLE2901.cpp"
        "src/BLE2902.cpp"
        "src/BLE2904.cpp"
        "src/BLEAddress.cpp"
        "src/BLEAdvertisedDevice.cpp"
        "src/BLEAdvertising.cpp"
        "src/BLEBeacon.cpp"
        "src/BLECharacteristic.cpp"
        "src/BLECharacteristicMap.cpp"
        "src/BLEClient.cpp"
        "src/BLEDescriptor.cpp"
        "src/BLEDescriptorMap.cpp"
        "src/BLEDevice.cpp"
        "src/BLEEddystoneTLM.cpp"
        "src/BLEEddystoneURL.cpp"
        "src/BLEExceptions.cpp"
        "src/BLEHIDDevice.cpp"
        "src/BLERemoteCharacteristic.cpp"
        "src/BLERemoteDescriptor.cpp"
        "src/BLERemoteService.cpp"
        "src/BLEScan.cpp"
        "src/BLESecurity.cpp"
        "src/BLEServer.cpp"
        "src/BLEService.cpp"
        "src/BLEServiceMap.cpp"
        "src/BLEUtils.cpp"
        "src/BLEUUID.cpp"
        "src/BLEValue.cpp"
        "src/FreeRTOS.cpp"
        "src/GeneralUtils.cpp"
    INCLUDE_DIRS "src"
    # The headers include Arduino's (WString.h, Arduino.h, esp32-hal-log.h),
    # the NimBLE host's and ESP-IDF's Bluetooth headers (bt) and
    # freertos/ringbuf.h (RTOS.h).
    REQUIRES arduino-esp32 bt esp_ringbuf
    # nvs_flash.h (BLEDevice.cpp), nvs.h and esp_wifi.h (GeneralUtils.cpp).
    PRIV_REQUIRES nvs_flash esp_wifi)
