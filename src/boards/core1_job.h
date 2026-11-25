// core1_job.h — run a driver's initialization on core 1.
//
// esp_intr_alloc() binds a driver's interrupt to the core that calls it, and
// setup() runs on core 0 (the loop task). Board drivers whose init allocates
// an interrupt through an ESP-IDF driver the firmware itself does not need on
// core 0 initialize through here so the interrupt lands on core 1: the S3
// boards' LovyanGFX panel buses (the ESP-IDF SPI driver's bus interrupt,
// which LovyanGFX in Arduino mode never uses) and the Wio L2's SDMMC host.
// With those on core 0, the L2's core 0 had no free interrupt line left when
// the WiFi task's first hardware-AES use (the WPA2 handshake) allocated its
// own, and esp-aes aborts on that failure.

#pragma once

// Run fn(arg) in a task on core 1 and block until it returns; false (logged)
// if the task could not be created.
bool board_run_on_core1(void (*fn)(void*), void* arg);
