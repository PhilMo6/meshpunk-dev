# spectrum: the Spectrum protocols

One protocol per protocol slot, each with the id `spectrum`. A protocol
measures with its slot's radio and hands the readings to Lua; the Spectrum
app (Tools) draws them. A slot's radio does nothing else while `spectrum`
holds it. The package is download-only: nothing here goes into the
firmware's `data/` tree.

| Source | Module file | Table | Boards |
|---|---|---|---|
| `spectrum_lora.cpp` | `spectrum.loraproto.elf` / `.rv32.elf` | `loraproto_ops` (LoRa ABI 4) | all |
| `spectrum_ble.cpp` | `spectrum.bleproto.elf` / `.rv32.elf` | `bleproto_ops` (BLE ABI 2) | all |
| `spectrum_wifi.cpp` | `spectrum.wifiproto.elf` / `.rv32.elf` | `wifiproto_ops` (WiFi ABI 1) | all |
| `spectrum_cc1101.cpp` | `spectrum.cc1101proto.rv32.elf` | `cc1101proto_ops` (ABI 1) | T-Display P4 + keyboard |
| `spectrum_nrf24.cpp` | `spectrum.nrf24proto.rv32.elf` | `nrf24proto_ops` (ABI 1) | T-Display P4 + keyboard |
| `spectrum_nfc.cpp` | `spectrum.nfcproto.rv32.elf` | `nfcproto_ops` (ABI 1) | T-Display P4 + keyboard |

`spectrum.h` holds what they share: the level byte and the helpers for
option tables and result tables.

## Firmware

The modules call host API members that no ABI number tells apart:
`radio_chip`, `radio_set_frequency`, `radio_standby_rx` and
`radio_keep_oscillator` (LoRa ABI 4), the
five `scan_` calls (BLE ABI 2), `up`, `down` and the three `scan_` calls
(WiFi ABI 1), `xfer` and the line calls (keyboard slots, ABI 1). A firmware
built from headers without them loads the modules all the same, and a call
then reads past the end of its table. Run them only on firmware built with
these headers.

## Build

From this folder (PowerShell):

```
powershell -ExecutionPolicy Bypass -File ./build.ps1             # idf5/*.elf: lora, ble, wifi
powershell -ExecutionPolicy Bypass -File ./build.ps1 -Arch rv32  # *.rv32.elf: all six
```

Each build checks every import against `proto_exports[]`
(`src/elf_host.cpp`) and the export of the ops table, and stops on a miss.

## Install and select

Copy each file into its slot's folder on the internal drive:
`L:/meshpunk/<slot>_protos/spectrum/` (`lora_protos`, `ble_protos`,
`wifi_protos`, `cc1101_protos`, `nrf24_protos`, `nfc_protos`). The LoRa file
may also go to `S:/meshpunk/lora_protos/spectrum/` on the card.

- BLE, WiFi and the keyboard slots switch at once:
  `_proto_set("wifi", "spectrum", false)`; back with
  `_proto_set("wifi", "station", false)` (BLE: `"meshcore_companion"`,
  keyboard slots: `"none"`). `persist` false leaves the saved choice alone.
- The LoRa slot switches at a restart: `_proto_set("lora", "spectrum")`,
  restart; back with `_proto_set("lora", "meshcore")` and a restart.

What a switch does:
- LoRa: no mesh traffic while `spectrum` runs, and the MeshCore phone link
  is refused (it needs `meshcore`). A standby puts the chip to sleep; a
  running sweep starts over after it.
- BLE: the phone link goes down; the Bluetooth stack runs with no service
  and no advertising.
- WiFi: the station stops and the device leaves its network. The radio is
  on and joins nothing.
- Keyboard slots: only with the keyboard docked (`_proto_slots()` shows
  `chip = true`). The other slots keep running: MeshCore receives while the
  CC1101 and the nRF24 sweep.

## The bindings

Every module binds `_spec_<slot>_info()`, `_spec_<slot>_start{...}`,
`_spec_<slot>_read()` and `_spec_<slot>_stop()`. They exist while the
protocol runs. A binding only copies state; the measuring happens in the
protocol's `loop()` (WiFi: in its `lua_tick()`), a small step per pass.

- `_start` takes one table of options, or nothing. It returns `true`, or
  `nil` and the reason when an option is out of range. An option of the
  wrong type raises a Lua error.
- `_stop()` returns `true`. What was measured stays readable.
- A level byte is `round(-2 x dBm)` held to 0..254 (0 = 0 dBm or above, 254
  = -127 dBm or below); 255 = no reading. So `dBm = -byte / 2`.

### `_spec_lora_*`: a frequency sweep with the LoRa chip

- `_spec_lora_info()` -> `{ id, slot, abi, chip, running, max_bins = 512,
  ranges = { { lo, hi }, ... } }`: `chip` is `"sx1262"` or `"lr2021"`;
  `ranges` in MHz: sx1262 150-960; lr2021 150-1090, 1900-2200, 2400-2500.
- `_spec_lora_start{ f0, f1, step, bw, settle_ms }`: `f0`, `f1`, `step` in
  MHz (taken to the kHz); `bw` 125, 250 or 500 kHz (default 125), the
  receive bandwidth; `settle_ms` 0 to 100, the time in receive before the
  level is read (default 1 on the lr2021, 3 on the sx1262). At most 512
  bins, all inside one range. The sweep repeats until `_stop()`.
- `_spec_lora_read()` -> `{ running, seq, f0, step, n, bw, pos, fails, ms,
  data [, error] }`: `seq` = sweeps completed since `_start`; `data` = the
  last completed sweep, `n` level bytes (`""` before the first); `pos` =
  bins done in the running sweep; `fails` = bins of the last sweep without
  a reading; `ms` = its duration; `error` = why the sweep stopped by itself.
- A reading is the chip's instantaneous RSSI in `bw`. The lr2021 gives no
  reading before about 1 ms in receive (`settle_ms = 0`: every bin 255); an
  sx1262 board with a TCXO needs about 3 ms (at 1 ms it reads about 7 dB
  low), with the crystal kept running or not.
- While a sweep runs, the chip's standby keeps its crystal oscillator
  running (`radio_keep_oscillator`): a step does not wait for the crystal
  to start again, about 5 ms on the sx1262 boards and 1 ms on the lr2021.
  When the sweep stops, and when the protocol stops, standby goes back to
  the chip's RC oscillator.
- On the lr2021 a retune that needs a new front-end calibration (about
  every 10 MHz) fails while a strong signal saturates the receiver there:
  those bins read 255, each about 5 ms later than a good one. Measured with
  the nRF24's carrier on 2440 MHz a few centimetres away (before the crystal
  was kept running during a sweep): at 0 dBm the 13 to 15 bins from 2435 to
  2449 MHz have no reading and a sweep takes 750 ms in place of 680; at -18
  dBm every bin reads and the carrier shows at -36 dBm.

### `_spec_cc1101_*`: a frequency sweep with the CC1101

- `_spec_cc1101_info()` -> `{ id, slot, abi, running, max_bins = 512,
  ranges }`: the chip's three bands, 300-348, 387-464 and 779-928 MHz.
- `_spec_cc1101_start{ f0, f1, step, wait_us }`: MHz as above; `wait_us` 0
  to 2000 (default 1000), the time in receive before the RSSI is read. At
  most 512 bins, all inside one band; the keyboard's filter switch is set
  for that band.
- `_spec_cc1101_read()`: as `_spec_lora_read()`, without `bw`. `fails`
  counts bins whose synthesizer did not lock or whose transfer failed.
- The receiver runs at the chip's reset configuration: a 203 kHz filter,
  2-FSK, 115 kBaud, an intermediate frequency of 381 kHz. `start()` resets
  the chip and then turns the sync word search off (a sync word would
  freeze the RSSI register) and selects asynchronous serial mode (no packet
  handling, no FIFO), so nothing an earlier protocol wrote to the chip
  changes a reading. dBm = RSSI / 2 - 74 (the datasheet's offset for 433
  and 868 MHz; it gives none for 315 and 915 MHz).
- A strong signal also shows 762 kHz above its own frequency: the receiver's
  image (twice the intermediate frequency). The datasheet gives no rejection
  figure for this filter.

### `_spec_nrf24_*`: channel occupancy with the nRF24L01+

The chip reports no level, only one bit per sample: the received power was
above -64 dBm (RPD).

- `_spec_nrf24_info()` -> `{ id, slot, abi, running, channels = 126, f0 =
  2400, step = 1 }` (MHz): channel `n` is 2400 + n MHz, 1 MHz wide.
- `_spec_nrf24_start()` -> `true`. The counts start empty.
- `_spec_nrf24_read()` -> `{ running, passes, hits, fails }`: `passes` =
  the passes over the 126 channels that ended since the last read (at most
  255; the sampling stops there until the next read); `hits` = 126 bytes,
  how many of those passes found the bit set on each channel; `fails` =
  failed transfers since `_start`. A read starts a new window; the pass
  under way goes on and counts in the new window. So `hits[n] / passes` is
  the occupancy of channel n between two reads, and `passes` is 0 when no
  pass ended in between (a pass takes about 53 ms).
- The chip only receives: auto-acknowledge is off, so it never transmits.

### `_spec_wifi_*`: access points from scan after scan

- `_spec_wifi_info()` -> `{ id, slot, abi, running, max_aps = 64 }`.
- `_spec_wifi_start{ active, dwell_ms, channel }`: `active` false (default)
  = the radio only listens; true = it sends probe requests. `dwell_ms` 1 to
  1500 (default 120), the time on each channel. `channel` 0 (default) =
  every channel, 1 to 14 = that one. The table starts empty and scan follows
  scan until `_stop()`.
- `_spec_wifi_read()` -> `{ running, scanning, round, ms, n, aps [, error]
  }`: `round` = scans finished since `_start`; `ms` = the last one's time;
  `aps` = the `n` access points of the table, in no order, each `{ bssid =
  "AA:BB:CC:DD:EE:FF", ssid ("" for a hidden network), channel, second (0
  none, 1 above, 2 below: the 40 MHz partner), rssi (dBm, in the last scan
  that heard it), auth, phy (bit 0 11b, 1 11g, 2 11n, 3 11ax), round (the
  last scan that heard it), count (scans that heard it) }`.
- The table holds 64 access points. A new one replaces the entry whose last
  scan lies furthest back. An entry is never dropped for age: compare its
  `round` with the table's.
- `_stop()`: a scan in progress ends by itself (`scanning` stays true until
  then) and its records are dropped.

### `_spec_ble_*`: Bluetooth advertisers

- `_spec_ble_info()` -> `{ id, slot, abi, running, max_devices = 64, hist =
  8 }`.
- `_spec_ble_start{ active, interval_ms, window_ms }`: `active` false
  (default) = listen only; true = scan requests are sent, and a scan
  response arrives as a report too (names often come this way).
  `interval_ms` and `window_ms`: 0 (default, the stack's 30 ms) or 3 to
  10240, the window at most the interval. A refused value changes nothing.
  When the Bluetooth stack does not start the scan, no scan runs afterwards
  and the table stays as it was. Otherwise the table starts empty.
- `_spec_ble_read()` -> `{ running, n, devices }`: the `n` devices of the
  table, in no order.
- `_spec_ble_read(addr [, type])` -> that device alone, or `nil` when the
  table has none with the address (and the address type, when given): the
  cheap call for following one device.
- A device: `{ addr = "AA:BB:CC:DD:EE:FF", type (0 public, 1 random, 2 / 3
  a resolved identity), count (reports heard), age (ms since the last one),
  adv (bit n: a report of advertising type n was heard; bit 4 = a scan
  response), name ("" when none was advertised), hist (the last levels, at
  most 8, oldest first, as level bytes), rssi and max (dBm, the last and the
  strongest level; absent while no report had one), company (the company
  identifier of its manufacturer data; absent when it sent none) }`.
- The table holds 64 devices. A new one replaces the device heard longest
  ago. A report carries no channel: the controller reports none.

### `_spec_nfc_*`: the strength of a 13.56 MHz field from outside

The ST25R3916's external field detector says whether the field at the
chip's receive pin is above a threshold. A reading steps through the eight
thresholds the chip has. The chip's own field stays off.

- `_spec_nfc_info()` -> `{ id, slot, abi, running, identity, levels = { 75,
  105, 150, 205, 290, 400, 560, 800 } }`: `identity` = the chip's identity
  register (0x2A on the unit we have); `levels` = the thresholds in mVpp.
- `_spec_nfc_start{ settle_ms }`: `settle_ms` 1 to 50 (default 4), the wait
  between a new threshold and its reading. The datasheet gives no figure
  for it.
- `_spec_nfc_read()` -> `{ running, seq, level, mask, mv, fails, hist [,
  error] }`: `seq` = readings completed since `_start`; `level` = how many
  of the eight thresholds the field was above (0 = below 75 mVpp, 8 = above
  800); `mask` = bit n set when it was above threshold n (a steady field
  sets the low bits only: a gap in them says the wait is too short or the
  field changed during the reading); `mv` = the highest threshold it was
  above, 0 for none; `hist` = the last levels, at most 64, oldest first,
  one byte each.
- The thresholds are voltages at the chip's receive pin, behind the coil
  and its matching parts: no document converts them to a field strength.
- The chip's antenna is a separate coil on the T-MixRF module's connector
  P2 (LilyGo's T-MixRF schematic V1.1). The keyboard we have has none
  connected: every reading there is 0, with a phone moved over both sides of
  the keyboard too, and with the chip's own field on (the bench protocol's
  `_slottest_nfc("own")`) the antenna's amplitude and phase stay the same
  with a phone on any surface. A reading with a coil fitted is still to be
  made.

## Measured

T-Display P4 (LR2021, C6 radio, keyboard), Wio Tracker L2 and Heltec V4
(SX1262 with a TCXO):

| What | Time |
|---|---|
| LoRa sweep, 902-928 MHz in 0.25 MHz steps (105 bins), default settle | lr2021 656 ms; sx1262 747 ms (Wio L2), 775 ms (Heltec V4) |
| LoRa sweep, 150-960 MHz in 2 MHz steps (406 bins) | lr2021 3.1 s; sx1262 3.5 s (Wio L2), 3.6 s (Heltec V4) |
| LoRa sweep, 2400-2483 MHz in 1 MHz steps, bw 500 (84 bins) | lr2021 580 ms |
| CC1101 sweep, 902-928 MHz in 0.25 MHz steps (105 bins) | 420-510 ms |
| CC1101 sweep, 779-928 MHz in 0.3 MHz steps (497 bins) | 2.3 s |
| nRF24, one pass over the 126 channels | 53 ms (19 passes a second) |
| CC1101 and nRF24 together | 740 ms a sweep; 15 passes a second |
| NFC, one reading (eight thresholds) | 60 ms at `settle_ms` 4; 30 ms at 1 |
| WiFi scan of every channel, 120 ms a channel, listening or active | 1.7 s with Bluetooth off; 3.4 s with the phone link up |
| WiFi scan of every channel, 30 ms a channel, active | 0.45 s with Bluetooth off; 3.4 s with the phone link up |
| WiFi scan of one channel, 120 ms | 145 ms with Bluetooth off; 270 ms with the phone link up |

- An active WiFi scan sends probe requests where the driver's country
  setting allows it and only listens on the other channels (three here);
  every channel gets `dwell_ms`. With Bluetooth on, a channel takes about
  twice the dwell and at least about 240 ms.
- With MeshCore and the phone link running, the protocol pool keeps about
  120 KB free on the T-Display P4 and 47 KB on the Wio Tracker L2. The
  modules take: cc1101 11 KB, nrf24 7 KB, wifi 15 KB, ble 16 KB. With the
  LoRa slot on `spectrum` the pool is 256 KB and all but 12 KB of it is free.

## What a level means

- The LoRa chip and the CC1101 report the level at the chip's pin. A board
  with an amplifier in front of the chip reads higher by its gain inside its
  band: the noise floor in 902-928 MHz reads -88 dBm on the Wio Tracker L2
  and -83 dBm on the Heltec V4, against -108 dBm on the T-Display P4 and on
  the same two boards outside that band.
- A sweep outside the band a board is built for shows what its filters let
  through, not what is on the air.
- The LR2021 hears 2.4 GHz: a carrier that reads -19 dBm on its own
  frequency reads -69 dBm 1 MHz beside it.
