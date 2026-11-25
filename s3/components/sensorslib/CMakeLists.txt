# components/sensorslib — lib/SensorsLib 0.2.0 (lewisxhe), for its GT911
# touch driver (TouchDrvGT911.hpp: src/input/input_tdeck.cpp,
# src/input/input_wio_l2.cpp). The driver is a header over
# TouchDrvInterface.cpp; nothing else in the library is used. SensorLib.h
# takes its Wire path when ARDUINO is defined, which the Arduino component
# defines publicly; its other path includes the legacy I2C driver, which
# IDF 5.5.6 refuses next to the new one (driver/i2c/i2c.c, "CONFLICT!").
set(SENSORSLIB_DIR "${CMAKE_CURRENT_LIST_DIR}/../../../lib/SensorsLib/src")
idf_component_register(
    SRCS "${SENSORSLIB_DIR}/TouchDrvInterface.cpp"
    INCLUDE_DIRS "${SENSORSLIB_DIR}"
    REQUIRES arduino-esp32)
