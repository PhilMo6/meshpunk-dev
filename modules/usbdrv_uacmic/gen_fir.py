"""gen_fir.py - writes fir_tables.h, the low-pass filters the uacmic driver
decimates with (48 kHz -> 16 kHz by 3, 32 kHz -> 16 kHz by 2), and checks
them first.

    python gen_fir.py

Each filter is a Kaiser-windowed sinc, quantized to Q15 with its taps summed
to exactly 32768 (DC gain 1). The script measures the quantized filter's
response, checks that the driver's int32 accumulator cannot overflow (the
sum of |taps| times 32768 stays under 2^31), and runs the driver's decimation
loop (main.cpp, decimate()) in the same integer arithmetic on test tones.
Any check that fails stops the script before it writes the file.
"""

import math
import os
import sys

CUTOFF_HZ = 7600      # -6 dB point of the windowed sinc
PASS_HZ = 6600        # passband edge checked
STOP_HZ = 8600        # stopband edge checked
ATTEN_DB = 60.0       # Kaiser design attenuation
OUT_RATE = 16000


def bessel_i0(x):
    s, term, k = 1.0, 1.0, 1
    while term > 1e-12 * s:
        term *= (x / (2.0 * k)) ** 2
        s += term
        k += 1
    return s


def design(fs):
    beta = 0.1102 * (ATTEN_DB - 8.7)
    dw = 2.0 * math.pi * (STOP_HZ - PASS_HZ) / fs
    n = int(math.ceil((ATTEN_DB - 7.95) / (2.285 * dw))) + 1
    if n % 2 == 0:
        n += 1
    fc = CUTOFF_HZ / fs
    mid = (n - 1) / 2.0
    h = []
    for i in range(n):
        x = i - mid
        s = 2.0 * fc if x == 0 else math.sin(2.0 * math.pi * fc * x) / (math.pi * x)
        w = bessel_i0(beta * math.sqrt(1.0 - ((2.0 * i) / (n - 1) - 1.0) ** 2)) / bessel_i0(beta)
        h.append(s * w)
    total = sum(h)
    h = [v / total for v in h]
    q = [int(round(v * 32768)) for v in h]
    q[n // 2] += 32768 - sum(q)
    return beta, q


def response_db(q, fs, f):
    re = im = 0.0
    for i, v in enumerate(q):
        a = -2.0 * math.pi * f * i / fs
        re += v * math.cos(a)
        im += v * math.sin(a)
    mag = math.hypot(re, im) / 32768.0
    return 20.0 * math.log10(mag) if mag > 0 else -300.0


def sat16(v):
    return -32768 if v < -32768 else (32767 if v > 32767 else v)


def decimate(x, q, m):
    """main.cpp's decimate(), sample by sample, in its integer arithmetic."""
    taps = len(q)
    hist = [0] * (2 * taps)
    pos, phase, out = 0, 0, []
    for s in x:
        pos = pos - 1 if pos else taps - 1
        hist[pos] = s
        hist[pos + taps] = s
        phase += 1
        if phase < m:
            continue
        phase = 0
        acc = 0
        for j in range(taps):
            acc += q[j] * hist[pos + j]
        if not -(2 ** 31) <= acc < 2 ** 31:
            raise SystemExit("FAIL: int32 accumulator overflow in the simulation")
        out.append(sat16((acc + (1 << 14)) >> 15))
    return out


def tone(fs, f, amp, seconds):
    n = int(fs * seconds)
    return [int(round(amp * math.sin(2.0 * math.pi * f * i / fs))) for i in range(n)]


def rms(v):
    return math.sqrt(sum(s * s for s in v) / len(v)) if v else 0.0


def check(fs, m, q, beta):
    lines = []
    taps = len(q)
    abs_sum = sum(abs(v) for v in q)
    if abs_sum * 32768 >= 2 ** 31:
        raise SystemExit("FAIL: %d Hz taps: sum|h| %d x 32768 reaches 2^31" % (fs, abs_sum))
    pb = [response_db(q, fs, f) for f in range(0, PASS_HZ + 1, 50)]
    sb = [response_db(q, fs, f) for f in range(STOP_HZ, fs // 2 + 1, 50)]
    ripple = max(abs(v) for v in pb)
    stop = max(sb)
    if ripple > 0.1:
        raise SystemExit("FAIL: %d Hz taps: passband deviation %.3f dB" % (fs, ripple))
    if stop > -55.0:
        raise SystemExit("FAIL: %d Hz taps: stopband only %.1f dB down" % (fs, -stop))
    lines.append("%d Hz -> %d Hz (by %d): %d taps, Kaiser beta %.3f; passband 0-%d Hz within %.3f dB,"
                 % (fs, OUT_RATE, m, taps, beta, PASS_HZ, ripple))
    lines.append("  from %d Hz at least %.1f dB down; sum of |taps| %d (accumulator peak %.2f of 2^31)."
                 % (STOP_HZ, -stop, abs_sum, abs_sum * 32768 / 2 ** 31))
    amp = 16000
    for f in (1000, 6000, 12000):
        if f >= fs // 2:
            continue
        y = decimate(tone(fs, f, amp, 0.25), q, m)[taps:]
        ratio = rms(y) / (amp / math.sqrt(2.0))
        db = 20.0 * math.log10(ratio) if ratio > 0 else -300.0
        lines.append("  tone %5d Hz amplitude %d: out %.1f dB" % (f, amp, db))
        if f == 1000 and abs(db) > 0.1:
            raise SystemExit("FAIL: %d Hz decimation: 1 kHz tone at %.2f dB" % (fs, db))
        if f == 12000 and db > -55.0:
            raise SystemExit("FAIL: %d Hz decimation: 12 kHz tone only %.1f dB down" % (fs, -db))
    full = decimate([32767] * (taps * 4) + [-32768] * (taps * 4), q, m)
    if max(full) > 32767 or min(full) < -32768:
        raise SystemExit("FAIL: full-scale step left int16")
    return lines


def table(name, q):
    out = ["#define %s_TAPS %d" % (name, len(q)),
           "static const int16_t %s[%s_TAPS] = {" % (name, name)]
    row = []
    for i, v in enumerate(q):
        row.append("%6d," % v)
        if len(row) == 10 or i == len(q) - 1:
            out.append("   " + "".join(row))
            row = []
    out.append("};")
    return out


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    beta48, q48 = design(48000)
    beta32, q32 = design(32000)
    notes = check(48000, 3, q48, beta48) + check(32000, 2, q32, beta32)
    for line in notes:
        print(line)
    text = [
        "// fir_tables.h - written by gen_fir.py; change that script and run it again",
        "// instead of editing this file.",
        "//",
        "// Low-pass taps for main.cpp's decimation to 16 kHz, Q15, each table summed",
        "// to 32768 (DC gain 1): Kaiser-windowed sinc, -6 dB at %d Hz, designed for" % CUTOFF_HZ,
        "// %.0f dB. Measured by gen_fir.py on the quantized taps:" % ATTEN_DB,
    ]
    text += ["// " + line for line in notes]
    text += ["", "#pragma once", "", "#include <stdint.h>", ""]
    text += table("FIR48", q48) + [""] + table("FIR32", q32)
    text += ["", "#define FIR_TAPS_MAX FIR48_TAPS", ""]
    with open(os.path.join(here, "fir_tables.h"), "w", newline="\n") as f:
        f.write("\n".join(text))
    print("wrote fir_tables.h")


if __name__ == "__main__":
    sys.exit(main())
