# The firmware. Arduino's cores/esp32/main.cpp is app_main()
# (CONFIG_AUTOSTART_ARDUINO) and runs setup()/loop() from components/meshpunk
# (../p4/components/meshpunk, src/main.cpp); this component carries the S3
# project's Arduino hook (meshpunk_s3.cpp) and nothing else. No REQUIRES on
# purpose: a main component without requirements is linked against every
# other component in the build (IDF project.cmake), which is what brings the
# firmware, the libraries and Arduino into the image.
idf_component_register(SRCS "meshpunk_s3.cpp")

# Keep the strong shouldPrintChipDebugReport() in meshpunk_s3.cpp over the
# weak one in Arduino's main.cpp: without -u the linker never opens this
# archive member (see meshpunk_s3.cpp).
target_link_libraries(${COMPONENT_LIB} INTERFACE "-u _Z26shouldPrintChipDebugReportv")
