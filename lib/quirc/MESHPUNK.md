# quirc in Meshpunk

QR-code recognition library by Daniel Beer, ISC licence (`LICENSE`).

Source: https://github.com/dlbeer/quirc, commit
`f2e4271ae43a15d9263704e07bc86cba5697d74d` (master, 2026-10-28; newer than
the last tag, v1.2, and with the decoder hardening and the `quirc_resize`
overflow fix merged that day). Only the library folder `lib/` of that
repository is here: `decode.c`, `identify.c`, `quirc.c`, `quirc.h`,
`quirc_internal.h`, `version_db.c`.

Built for the T-Display P4 only (`p4/components/quirc`), where the camera's
QR scanner (`src/camera/cam_qr.cpp`) calls it.

## MESHPUNK edits

- `quirc_internal.h`: `QUIRC_MALLOC`, `QUIRC_CALLOC`, `QUIRC_FREE`. With
  `QUIRC_ESP_PSRAM` defined they are `heap_caps_*` in PSRAM, otherwise the C
  library's own calls.
- `quirc.c`: its allocations and frees use those three (the only file of the
  library that allocates).
- `quirc_internal.h` + `identify.c`: with `QUIRC_GRID_HOOK` defined,
  `record_qr_grid` calls `quirc_grid_hook()` (defined by the program) before
  it sets up each candidate grid; a nonzero return skips the rest. Every
  grouping of three capstones whose distances agree within 20 % is a
  candidate, up to 64, each a perspective fit (81 fitness evaluations): on
  the P4 a 900x900 page of nine codes took 24.6 s for one scan, a 6 x 6 grid
  of bare finder patterns 13.4 s. The hook lets the caller give the CPU away
  between candidates and stop the search.

Build settings in `p4/components/quirc/CMakeLists.txt`, no source edit:
`QUIRC_FLOAT_TYPE=float` and `QUIRC_USE_TGMATH` (the P4's FPU is single
precision), `QUIRC_ESP_PSRAM`, `QUIRC_MAX_REGIONS=65534` (16-bit pixel
labels; the default 254 run out in a noisy camera frame), `QUIRC_GRID_HOOK`.

`decode.c` keeps its 8.9 KB `struct datastream` on the stack in
`quirc_decode`: cam_qr.cpp calls the library from its own task, whose
stack is sized for it.
