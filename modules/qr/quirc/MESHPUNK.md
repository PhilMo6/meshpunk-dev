# quirc in Meshpunk

QR-code recognition library by Daniel Beer, ISC licence (`LICENSE`).

Source: https://github.com/dlbeer/quirc, commit
`f2e4271ae43a15d9263704e07bc86cba5697d74d` (master, 2026-10-28; newer than
the last tag, v1.2, and with the decoder hardening and the `quirc_resize`
overflow fix merged that day). Only the library folder `lib/` of that
repository is here: `decode.c`, `identify.c`, `quirc.c`, `quirc.h`,
`quirc_internal.h`, `version_db.c`.

Built into the QR decoder plugin (`modules/qr`, `qr.plugin.elf` and
`qr.plugin.rv32.elf`), which the QR Scanner app loads. No firmware build
holds it.

## MESHPUNK edits

- `quirc_internal.h`: `QUIRC_MALLOC`, `QUIRC_CALLOC`, `QUIRC_FREE`. With
  `QUIRC_HOST_ALLOC` defined they are three functions of the program that
  uses the library (`quirc_host_malloc`, `quirc_host_calloc`,
  `quirc_host_free`: in the plugin, blocks of the plugin host's PSRAM);
  otherwise the C library's own calls.
- `quirc.c`: its allocations and frees use those three (the only file of the
  library that allocates).
- `quirc.c`, `quirc.h`, `quirc_internal.h`: `quirc_attach(q, image, w, h)`
  scans a picture the caller holds, without the copy into the library's own
  buffer (`struct quirc` gained `image_attached`; `quirc_destroy` and
  `quirc_resize` do not free an attached picture). The plugin's pictures
  are the plugin host's.
- `quirc_internal.h` + `identify.c`: with `QUIRC_GRID_HOOK` defined,
  `record_qr_grid` calls `quirc_grid_hook()` (defined by the program) before
  it sets up each candidate grid; a nonzero return skips the rest. Every
  grouping of three capstones whose distances agree within 20 % is a
  candidate, up to 64, each a perspective fit (81 fitness evaluations): on
  the P4 a 900x900 page of nine codes took 24.6 s for one scan, a 6 x 6 grid
  of bare finder patterns 13.4 s. The hook lets the caller give the CPU away
  between candidates and stop the search.
- `decode.c`: with `QUIRC_STATIC_WORK` defined, `quirc_decode` keeps its
  8.9 KB `struct datastream`, and `quirc_flip` its 3.9 KB copy of the code,
  in static data and not on the stack (one decode and one flip at a time),
  so the plugin's worker runs on a small stack. `quirc_flip` runs only for
  a code whose first decode fails its error correction (plugin.c).

Build settings in `modules/qr/build.ps1`, no source edit:
`QUIRC_FLOAT_TYPE=float` and `QUIRC_USE_TGMATH` (the P4's FPU and the S3's
are single precision), `QUIRC_HOST_ALLOC`, `QUIRC_GRID_HOOK`,
`QUIRC_STATIC_WORK`, `NDEBUG` (no `assert`), and `QUIRC_MAX_REGIONS`
(16-bit pixel labels; the default 254 run out in a noisy camera frame):
65534 on the T-Display P4, 16382 on the ESP32-S3 boards, where `struct
quirc` with 65534 regions would take 1.05 MB of their 8 MB.
