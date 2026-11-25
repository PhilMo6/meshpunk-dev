# components/sd — lib/SD: Arduino 2.0.17's SD library with the MESHPUNK
# bus-handshake edits in sd_diskio.cpp, the microSD backend of the T-Deck and
# the Heltec kit (src/storage/sd_spi.cpp). Every S3 board builds it: Audio.h
# (lib/ESP32-audioI2S) and LVGL's S: driver (lv_fs_arduino_sd.cpp) include
# SD.h. Arduino 3.3.12's own SD library is out of this build
# (sdkconfig.defaults: ARDUINO_SELECTIVE_SD=n), so the name is free.
# sd_diskio.cpp registers the card with FatFs (ff.h, diskio.h, diskio_impl.h)
# and the VFS (esp_vfs_fat.h): the fatfs component.
set(SD_DIR "${CMAKE_CURRENT_LIST_DIR}/../../../lib/SD/src")
idf_component_register(
    SRCS "${SD_DIR}/SD.cpp" "${SD_DIR}/sd_diskio.cpp" "${SD_DIR}/sd_diskio_crc.c"
    INCLUDE_DIRS "${SD_DIR}"
    REQUIRES arduino-esp32 fatfs)
