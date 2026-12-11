# slottest: test protocols for the bench

One small protocol per protocol slot, each with the id `slottest`. Each one
binds a single Lua global, `_slottest_<slot>(cmd, ...)`, whose commands call
the slot's host API and return what the calls gave. They exist to run every
host call of the slots on the hardware. **They are never shipped**: nothing
here goes into the firmware's `data/` tree or into the App Library catalog.

| Source | Module file | Table | Boards |
|---|---|---|---|
| `slottest_lora.cpp` | `slottest.loraproto.elf` / `.rv32.elf` | `loraproto_ops` (LoRa ABI 4) | all |
| `slottest_ble.cpp` | `slottest.bleproto.elf` / `.rv32.elf` | `bleproto_ops` (BLE ABI 3) | all |
| `slottest_wifi.cpp` | `slottest.wifiproto.elf` / `.rv32.elf` | `wifiproto_ops` (WiFi ABI 1) | all |
| `slottest_cc1101.cpp` | `slottest.cc1101proto.rv32.elf` | `cc1101proto_ops` (ABI 1) | T-Display P4 + keyboard |
| `slottest_nrf24.cpp` | `slottest.nrf24proto.rv32.elf` | `nrf24proto_ops` (ABI 1) | T-Display P4 + keyboard |
| `slottest_nfc.cpp` | `slottest.nfcproto.rv32.elf` | `nfcproto_ops` (ABI 1) | T-Display P4 + keyboard |

`slottest.h` holds what the six share: the `"info"`, `"error"` and `"crash"`
commands and the argument checks.

## Firmware

The modules call host API members that no ABI number tells apart:
`radio_chip`, `radio_set_frequency` and `radio_standby_rx` after `batt_mv`
(`lora_proto_abi.h`, LoRa ABI 4); the five `scan_` calls after
`device_reboot` (`ble_proto_abi.h`, BLE ABI 2; the BLE module is ABI 3 and
needs a firmware that loads 3); `up`, `down` and the three
`scan_` calls after `host` (`wifi_proto_abi.h`, WiFi ABI 1); `xfer` and the
line calls after `host` (`kbd_proto_abi.h`, ABI 1). A firmware built from
headers without them loads these modules all the same, and a call then reads
past the end of its table. Run them only on firmware built with these
headers.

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
`L:/meshpunk/<slot>_protos/slottest/` (`lora_protos`, `ble_protos`,
`wifi_protos`, `cc1101_protos`, `nrf24_protos`, `nfc_protos`). The LoRa file
may also go to `S:/meshpunk/lora_protos/slottest/` on the card.

- BLE, WiFi and the keyboard slots switch at once:
  `_proto_set("ble", "slottest", false)`; back with
  `_proto_set("ble", "meshcore_companion", false)` (WiFi: `"station"`,
  keyboard slots: `"none"`). `persist` false leaves the saved choice alone.
- The LoRa slot switches at a restart: `_proto_set("lora", "slottest")`,
  restart; back with `_proto_set("lora", "meshcore")` and a restart.

What a switch does:
- LoRa: no mesh traffic while `slottest` runs; the MeshCore phone companion
  is refused (it needs `meshcore`). The slot makes the data folder
  `<mesh storage>/slottest/` and the message namespace `slottest`. `start()`
  calls `radio_standby_rx(false)` (console: `[RADIO] standby: radio wake off
  (the protocol asked for no receive)`), so a standby wakes on the button and
  the timer only, and puts the chip to sleep (`lora_proto_abi.h`
  `radio_standby_rx`): it stays asleep after the standby until the next
  `"tune"`, `"rssi"` or `"sweep"`, whose `radio_standby()` wakes it.
- BLE: the slot stops what it ran (the phone link goes down); `start()`
  opens nothing, the binding opens the scan or the central, `stop()` closes
  it.
- WiFi: the station stops and the device leaves its network, so a rig that
  talks to the device over WiFi loses it: run the WiFi commands from a timed
  script on the device. `start()` turns the radio on (about 2.5 s on the
  T-Display P4) and joins nothing; `stop()` turns it off.
- Keyboard slots: only with the keyboard docked (`_proto_slots()` shows
  `chip = true`). The firmware puts a chip to sleep when its slot is left
  with `"none"` and right after every `stop()` (a switch, a standby, a module
  run, power-off): each module's `start()` finds its chip asleep.

## Commands

Every module:
- `"info"` -> `{ id = "slottest", slot, abi, started, loops }`: the slot ABI
  the module was built for, whether its `start()` returned true, and how many
  times `loop()` ran since its `init()`.
- `"error"` -> raises the Lua error `"slottest <slot>: the error command"`
  through the engine's protected call: `pcall(_slottest_lora, "error")`
  gives `false, "slottest lora: the error command"`.
- `"crash"`: does not return. A store to address 0 in the module's code: the
  device panics and restarts. It exists to test the firmware's panic record
  (`src/panic_record.h`): the next boot logs `[BOOT] panic record: ...`,
  posts "Crash last boot" and appends the line to `L:/crash_log`. On the
  ESP32-S3 boards the BLE slot is the one to use (it switches at once and
  the rig's WiFi link stays up).
- Any other unknown command, or a bad argument, raises a Lua error.

A command that could not do its job returns `nil` and the reason.

### `_slottest_lora`
`start()`: `radio_standby_rx(false)`, then `radio_config` (915.0 MHz, 125 kHz,
SF7, coding rate 4/5, 0 dBm, CRC on, sync word 0x12, preamble 8) and
`radio_start_receive`. A failed start leaves the binding working (the LoRa
slot keeps a protocol whose start failed).
- `"chip"` -> `"sx1262"`, `"lr2021"` or `""`.
- `"tune", mhz` -> `true`: `radio_standby`, `radio_set_frequency(mhz)`,
  `radio_start_receive`; the chip receives on `mhz` afterwards.
- `"rssi", mhz [, settle_us]` -> dBm: the three calls of `"tune"`, a wait of
  `settle_us` (default 1000, at most 100000), `radio_current_rssi()`.
- `"sweep", f0, f1, step [, settle_us]` -> `{ dBm, ... }, ms`: one `"rssi"`
  step at each `f0 + i * step` up to `f1`, at most 256 steps; `step` is above
  0 and at most 3000 MHz. No step goes above `f1`: one that float rounding
  puts there is made at `f1`, so a sweep whose `f1` lies on its grid ends on
  it (902.0 to 902.3 in 0.01 MHz steps: 31 steps, the last at 902.3). A step
  under about 4.8e-7 x `f1` (0.48 kHz at 1000 MHz) is refused: the tolerance
  the float rounding needs reaches half a step there. `ms` is the whole
  sweep's time. The chip stays receiving on the last frequency.
- The sweep's 3000 ms budget is per call: a sweep that runs over it stops
  with `nil` and a reason. The binding busy-waits on the Lua task (core 0)
  with the mesh lock held, and the main loop lets core 0's idle task run once
  a pass (`loop()` ends with `vTaskDelay(1)`), after the Lua chunk that made
  the call has returned. So a chunk must return within about 3 s of commands
  (one sweep): nothing stops a chunk that makes more calls, and the task
  watchdog (5 s, set to panic) resets the device when that idle task has not
  run for 5 s.
- `"standby_rx", on` -> `on`, after `radio_standby_rx(on)`; the console line
  `[RADIO] standby: radio wake on` / `off ...` appears when the value
  changes.
- `"tx", mhz, dbm, len [, sf [, bw_khz]]` -> ms: `radio_standby`,
  `radio_config` (`mhz`, `bw_khz` default 125, `sf` default 12, coding rate
  4/5, `dbm` radiated -20 to 22, CRC on, sync word 0x12, preamble 8) and
  `radio_start_send` of `len` bytes (1 to 255, each 0x55); `ms` is the
  packet's air time (`radio_time_on_air_ms`): 255 bytes at SF12 and 125 kHz
  take about 9 s. The chip goes on transmitting after the call returns.
  `radio_config` fails where the chip refuses the power (the console line
  `[RADIO] setOutputPower(chip ...)` gives RadioLib's code). The chip keeps
  that configuration: an `"rssi"` after it at SF10 and above needs a longer
  `settle_us` (LR2021 on the T-Display P4: -255 after 1 ms at SF10 / SF11,
  valid after 5 ms; -255 after 5 ms at SF12, valid after 20 ms).
- `"txend" [, wait_ms]` -> the IRQ flags last read: `radio_poll_irq()` until
  TX_DONE (bit 0) or `wait_ms` (1 to 3000, default 3000) has passed, then
  `radio_send_finished()`: RadioLib's `finishTransmit()` (standby, which
  ends a transmission still running) and `startReceive()`. The console line
  `[RADIO] tx len=... done after ... ms` follows.
- `"reset_agc"` -> ms: `radio_reset_agc()`, the receiver recovery (the
  chip's calibrations redone for the frequency set last), timed, then
  `radio_start_receive()`.
- Frequencies are 1 to 3000 MHz here; RadioLib refuses what the chip does
  not cover (SX1262 150-960, LR2021 150-960, 1900-2200, 2400-2500 MHz).

### `_slottest_ble`
BLE ABI 3. `start()`: `own_task(true)` (its `loop()` runs on the slot's own
task) and opens nothing; `stop()`: closes the scan or the central the
binding opened. `loop()` takes the central's events into the module's ring
of 64 and times each notification from the stack's delivery to the take.
Addresses are `"AA:BB:CC:DD:EE:FF"`, links 0-3.
- `"scan_open"`, `"central_open"` -> `true` or `false`; `"scan_close"`,
  `"central_close"` -> `true`.
- `"start", active [, interval_ms [, window_ms]]` -> `scan_start(...)`:
  `true` or `false` (0 = the stack's 30 ms; the host takes 3 to 10240).
  Also while the central is open.
- `"stop"` -> `true`, after `scan_stop()`.
- `"read" [, max]` -> up to `max` (1-64, default 64) reports, oldest first:
  `{ addr, type, rssi, adv, data = "hex", ms }`.
- `"connect", addr, type [, timeout_ms]` -> the link, or -1.
- `"disconnect", link` -> `true`.
- `"link", link` -> `{ state, addr, type, id_addr, id_type, encrypted,
  authenticated, bonded, interval, latency, timeout, mtu }`.
- `"secure", link` -> `true` or `false`.
- `"bonds"` -> `{ { addr, type, owner, label, connected }, ... }`, or `nil`
  and a reason; `"label", addr, type, text`, `"forget", addr, type` ->
  `true` or `false`; `"capacity"` -> the store's size.
- `"discover", link [, uuid16, ...]` -> `true` or `false` (at most 8 UUIDs;
  none = every service).
- `"table", link` -> `{ { kind (1 service, 2 characteristic, 3 descriptor),
  parent (index in this list, -1 for a service), props, uuid = "hex, most
  significant first", handle, end }, ... }`.
- `"gread", link, handle` -> `true` or `false`; `"value", link` -> the last
  read's value as hex.
- `"write", link, handle, hex [, with_response]` -> `true` or `false`
  (with_response defaults to true).
- `"events" [, max]` -> up to `max` (1-64) events, oldest first, removed:
  `{ kind, link, handle, status, value, ms, delay, data = "hex" }` (delay:
  ms from the stack's delivery to `loop()`'s take).
- `"delay" [, reset]` -> `{ n, max, sum, over10, lost }` for notifications
  (ms); `reset` true clears the counts after reading them.
- Input sockets (`input`, ProtoInput): `"in_held" [, code, ...]` -> the
  count (the slot's held set becomes these codes, 1-127; none = empty);
  `"in_key", code, pressed`; `"in_nav" [, up, down, left, right, click]`;
  `"in_kbd_nav" [, up, down, left, right]`; `"in_pointer" [, dx, dy,
  wheel, buttons]`; `"in_mods", levels` -> `true`; `"in_active"` ->
  `module_active()`.
- The shared report map parser (`src/hid/hid_rdesc.h`), on the device's own
  CPU: `"rdesc", hex` -> `{ fields = { { kind, rep, off, size, id, count,
  umin, lmin, lmax, app, rel }, ... }, out = { { id, bits }, ... }, repid }`
  (kind: 0 button, 1 hat, 2 axis, 3 wheel, 4 modifier bit, 5 key bitmap,
  6 key array, 7 LED), or `nil` and the parser's reason; `"kbd_keys",
  rep_id, hex payload` -> through the last map parsed: the modifier byte
  and `{ usage, ... }` (-1 and `{}` without a keyboard field);
  `"led_report", leds` -> the LED output report's ID and its payload as hex
  (0, `""` without LED fields).

### `_slottest_wifi`
`start()`: `up()`; `stop()`: `down()`.
- `"scan", active, dwell_ms [, channel]` -> `scan_start(...)`: `true` or
  `false` (channel 0 = every channel; the host takes dwell 1-1500 and
  channel 0-14).
- `"done"` -> `scan_done()`: -1 running, n >= 0 records, -2 nothing to report.
- `"read" [, max]` -> up to `max` (0-64, default 64) records, strongest first:
  `{ bssid, ssid, channel, second, rssi, auth, phy }`; `scan_read` frees the
  scan's records. `nil, reason` when there is no finished scan.

### `_slottest_cc1101`
`start()`: SIDLE (wakes the chip into IDLE), TEST0 = 0x0B (TEST0 is not kept
in SLEEP), `band_set(915)`. Between commands the chip is in IDLE. `stop()`:
nothing on the chip (the firmware's sleep step follows it, with the filter
switch lines back to inputs).
- `"reg", addr` -> the value of configuration register 0x00-0x2E, or of
  status register 0x30-0x3D (read with the burst bit, twice until equal).
- `"reg", addr, value` -> the value read back after the write (0x00-0x2E;
  IOCFG1 0x01 stays 0x2E because GDO1 is SO on the shared bus; FSTEST 0x29,
  PTEST 0x2A (0x7F again before IDLE is left, SWRS061 11.2) and AGCTEST
  0x2B are not written; MCSM0 0x18 is not written with
  PIN_CTRL_EN, bit 1, which makes every chip select issue a strobe).
- `"band", mhz` -> `band_set(mhz)`: 315, 434, 868, 915, or 0 (lines back to
  inputs); `false` for another value.
- `"gdo", n` -> `gdo_read(n)`: 0 or 1 for n = 0 / 2, -1 otherwise. The
  slot's sleep state leaves IOCFG0 and IOCFG2 at 0x2F (HW to 0), which
  `start()` keeps: both read 0. With IOCFG0 = 0x6F (HW to 0 with GDO0_INV:
  HW to 1, SWRS061 Table 41) GDO0 reads 1; with IOCFG2 at its reset value
  0x29 (CHIP_RDYn) GDO2 reads 0 while the crystal runs.
- `"rssi", mhz [, wait_us]` -> dBm, raw RSSI, FSCAL1: IDLE, FREQ2-FREQ0 for
  `mhz` (26 MHz crystal, CHANNR 0), SCAL and the lock check (FSCAL1 not
  0x3F), SRX, `wait_us` (default 1000, at most 20000), RSSI, IDLE, SFRX.
  `mhz` in 300-348, 387-464 or 779-928. The reading goes through the filter
  path `"band"` set last (`start()`: 868/915): call `"band", 315` or
  `"band", 434` before readings in those bands.
- `"hold", mhz, wait_us` -> dBm, MARCSTATE, RXBYTES: the steps of `"rssi"`
  without the lock check, and the three registers read after `wait_us` (at
  most 20000) with the chip as the stay in RX left it; then IDLE (from
  RXFIFO_OVERFLOW, MARCSTATE 0x11, through SFRX) and SFRX. It shows what a
  register set does to a stay in RX. Measured on the T-Display P4 keyboard
  at 915 MHz: with MDMCFG2 = 0x00 and PKTCTRL0 = 0x02 the FIFO holds 17
  bytes after 1 ms and has overflowed after 5 ms (MARCSTATE 0x11); with
  PKTCTRL0 = 0x32 (asynchronous serial mode) 20 ms end in RX (0x0D) with
  RXBYTES 0.

### `_slottest_nrf24`
`start()`: CE low, EN_AA 0, RF_SETUP 0x06 (1 Mbps), STATUS flags cleared,
CONFIG 0x0B (receiver, powered up), 4.5 ms; CE stays low. `stop()`: CE low,
RF_SETUP 0x06 (the firmware's power-down follows it).
- `"rpd", channel` -> RPD (0/1) on channel 0-125 (2400 + channel MHz).
- `"sweep"` -> `{ RPD, ... }` for channels 0-125.
- `"carrier", channel [, pwr]` -> RF_SETUP, CONFIG read back: the constant
  carrier test (PS Appendix C) at 2400 + channel MHz, RF_PWR `pwr` 0-3
  (default 3, 0 dBm). It stays on until `"carrier_off"` or `stop()`;
  `"rpd"` and `"sweep"` are refused meanwhile.
- `"carrier_off"` -> RF_SETUP, CONFIG read back (0x06, 0x0B expected).
- `"irq"` -> the IRQ line (1 = no interrupt; active low), STATUS.

### `_slottest_nfc`
`start()`: nothing (the chip is in power-down mode); `stop()`: nothing on the
chip (the firmware's off state follows it; its operation control 0x00 also
ends the field detection `"field"` turned on).
- `"id"` -> IC identity, type, revision (0x2A, 5, 2 on the unit we have).
- `"field"` -> present, auxiliary display register: the first call turns
  the external field detector on (operation control 0x02, peer detection
  threshold, low power) and waits 2 ms; `present` is `efd_o`; bit 1 of the
  register (`en_peer`) shows the detector is on.
- `"irq"` -> `{ level, main, timer_nfc, error_wakeup, passive_target,
  level_after }`: the IRQ line, the four interrupt registers (reading them
  clears them), the IRQ line again. A field that appears after `"field"`
  sets I_eon (`timer_nfc` bit 4) and raises the line.
- `"reg", addr [, n]` -> the `n` (1 to 16, default 1) registers of space A
  from `addr` (0 to 0x3F), one integer each, read in one frame. A read of
  0x1A to 0x1D clears those registers.
- `"wreg", addr, val` -> `true`: one register of space A written. A value
  for operation control (0x02) with `tx_en` (bit 3) or `wu` (bit 2) set is
  refused (`nil` and the reason): either drives the antenna.
- `"own" [, aat]` -> `{ osc_ok, osc_wait_us, reg_done, amp_done, phase_done,
  amp, phase }`: the one command that turns the chip's own field on. It puts
  the chip in Ready mode (`aat` true: with the antenna tuning outputs on),
  waits for the oscillator, runs Adjust regulators (field on for 5 ms at
  most), Measure amplitude and Measure phase (25 us at most each), and
  returns the chip to power-down mode. `amp`: 1 LSB = 13.02 mVpp on an RFI
  pin; `phase`: angle = 17 + (1 - phase / 255) x 146 degrees. An object on
  the antenna's coil changes both; with no coil on the module's antenna
  connector they do not move.

## A 2.4 GHz check on the T-Display P4

With the LR2021 SKU: `_slottest_nrf24("carrier", 40)` puts a carrier on
2440 MHz; `_slottest_lora("rssi", 2440)` and a few MHz beside it show whether
the LR2021 hears it; `_slottest_nrf24("carrier_off")` ends it.

The other way: `_slottest_lora("tx", 2440, dbm, 255)` starts a 9 s
transmission on 2440 MHz, `_slottest_nrf24("rpd", 40)` (1 = the nRF24
receives more than -64 dBm on that channel) shows whether the nRF24 hears
it, and `_slottest_lora("txend", 1)` ends it. A chunk returns within about
3 s (see `"sweep"`), so one chunk makes one transmission and its readings.
