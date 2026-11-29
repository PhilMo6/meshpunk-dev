#pragma once

// USB microphone audio: the consumer's side of the USB host core's microphone
// socket (src/usb/usb_core.cpp, ESP-IDF 5 builds: the T-Display P4 and the S3
// boards). A microphone driver module registers with the socket
// (usb/usb_driver_abi.h) while USB host mode runs and its microphone is
// attached; without one every call here answers "no microphone".
//
// One stream at a time. Its audio is USB_MIC_RATE_HZ (16 kHz), mono, signed
// 16-bit: the driver converts from the microphone's own format. The calls
// here are made from the consumer's own task (the capture engine,
// src/audio/mic_capture.cpp), one task at a time, never from usb_task; the
// sink and gap callbacks run in usb_task.

#include <stdint.h>
#include <stdbool.h>

#include "usb/usb_driver_abi.h"   // USB_MIC_RATE_HZ

// n samples of the open stream (usb_task).
typedef void (*UsbMicSink)(const int16_t* samples, uint32_t n);
// n samples the stream lost (usb_task); the consumer puts silence in their place.
typedef void (*UsbMicGap)(uint32_t n);

// This build takes USB microphones (the ESP-IDF 5 builds).
bool usbmic_supported(void);

// True while a microphone is attached and its driver is started.
bool usbmic_present(void);

// Changes with every registration of a microphone driver: a microphone was
// plugged in since the previous call when the value differs.
uint32_t usbmic_seq(void);

// Starts the stream; from here on the driver's audio goes to sink and gap.
// False, with the reason in the USB log, when there is no microphone, a
// stream is open already, or the microphone refuses.
bool usbmic_open(UsbMicSink sink, UsbMicGap gap);

// Why the open stream gives no more audio, NULL while it runs: its
// microphone has gone (unplugged, or host mode stopped), or the stream
// stopped on a transfer error. usbmic_close still ends the stream.
const char* usbmic_lost(void);

// Stops the stream. No sink or gap call comes after it returns.
void usbmic_close(void);

// The microphone's gain step 0..7, through its own volume control. Returns
// the step applied, -1 without a microphone or without a volume control.
int usbmic_set_gain(uint8_t step);
