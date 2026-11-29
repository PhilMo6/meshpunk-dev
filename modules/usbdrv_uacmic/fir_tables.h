// fir_tables.h - written by gen_fir.py; change that script and run it again
// instead of editing this file.
//
// Low-pass taps for main.cpp's decimation to 16 kHz, Q15, each table summed
// to 32768 (DC gain 1): Kaiser-windowed sinc, -6 dB at 7600 Hz, designed for
// 60 dB. Measured by gen_fir.py on the quantized taps:
// 48000 Hz -> 16000 Hz (by 3): 89 taps, Kaiser beta 5.653; passband 0-6600 Hz within 0.009 dB,
//   from 8600 Hz at least 60.3 dB down; sum of |taps| 62724 (accumulator peak 0.96 of 2^31).
//   tone  1000 Hz amplitude 16000: out 0.0 dB
//   tone  6000 Hz amplitude 16000: out -0.0 dB
//   tone 12000 Hz amplitude 16000: out -78.1 dB
// 32000 Hz -> 16000 Hz (by 2): 61 taps, Kaiser beta 5.653; passband 0-6600 Hz within 0.010 dB,
//   from 8600 Hz at least 60.6 dB down; sum of |taps| 62288 (accumulator peak 0.95 of 2^31).
//   tone  1000 Hz amplitude 16000: out -0.0 dB
//   tone  6000 Hz amplitude 16000: out -0.0 dB
//   tone 12000 Hz amplitude 16000: out -75.1 dB

#pragma once

#include <stdint.h>

#define FIR48_TAPS 89
static const int16_t FIR48[FIR48_TAPS] = {
       -1,    -6,    -8,     1,    14,    18,     3,   -23,   -34,   -11,
       33,    58,    28,   -43,   -90,   -56,    48,   132,   101,   -44,
     -182,  -167,    25,   239,   259,    17,  -300,  -386,   -96,   362,
      559,   229,  -421,  -805,  -456,   472,  1191,   879,  -512, -1950,
    -1898,   538,  4740,  8738, 10378,  8738,  4740,   538, -1898, -1950,
     -512,   879,  1191,   472,  -456,  -805,  -421,   229,   559,   362,
      -96,  -386,  -300,    17,   259,   239,    25,  -167,  -182,   -44,
      101,   132,    48,   -56,   -90,   -43,    28,    58,    33,   -11,
      -34,   -23,     3,    18,    14,     1,    -8,    -6,    -1,
};

#define FIR32_TAPS 61
static const int16_t FIR32[FIR32_TAPS] = {
        5,    -8,   -14,    13,    31,   -18,   -57,    18,    94,    -9,
     -145,   -14,   208,    59,  -284,  -135,   369,   253,  -459,  -432,
      551,   696,  -637, -1103,   712,  1794,  -770, -3295,   807, 10370,
    15568, 10370,   807, -3295,  -770,  1794,   712, -1103,  -637,   696,
      551,  -432,  -459,   253,   369,  -135,  -284,    59,   208,   -14,
     -145,    -9,    94,    18,   -57,   -18,    31,    13,   -14,    -8,
        5,
};

#define FIR_TAPS_MAX FIR48_TAPS
