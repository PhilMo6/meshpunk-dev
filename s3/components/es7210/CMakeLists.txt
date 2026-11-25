# components/es7210 — lib/es7210 1.0.0, the T-Deck microphone ADC's register
# driver (src/audio/mic_tdeck.cpp); it talks to the chip over Arduino's
# TwoWire.
set(ES7210_DIR "${CMAKE_CURRENT_LIST_DIR}/../../../lib/es7210/src")
idf_component_register(
    SRCS "${ES7210_DIR}/es7210.cpp"
    INCLUDE_DIRS "${ES7210_DIR}"
    REQUIRES arduino-esp32)
