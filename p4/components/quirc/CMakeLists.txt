# components/quirc — lib/quirc, the QR-code decoder the camera's QR scanner
# uses (src/camera/cam_qr.cpp). lib/quirc/MESHPUNK.md has its source and
# edits.
set(QUIRC_DIR "${CMAKE_CURRENT_LIST_DIR}/../../../lib/quirc")
file(GLOB QUIRC_SOURCES "${QUIRC_DIR}/*.c")
idf_component_register(
    SRCS ${QUIRC_SOURCES}
    INCLUDE_DIRS "${QUIRC_DIR}"
    PRIV_REQUIRES heap)
# Single-precision arithmetic (the P4's FPU has no double), every allocation
# in PSRAM (quirc_internal.h), room for 65534 regions per picture (16-bit
# pixel labels; the default 254 run out in a noisy camera frame), and the
# grid hook src/camera/cam_qr.cpp defines (quirc_internal.h). quirc.h, the
# header its users include, depends on none of them.
target_compile_definitions(${COMPONENT_LIB} PRIVATE
    QUIRC_FLOAT_TYPE=float QUIRC_USE_TGMATH QUIRC_ESP_PSRAM QUIRC_MAX_REGIONS=65534
    QUIRC_GRID_HOOK)
