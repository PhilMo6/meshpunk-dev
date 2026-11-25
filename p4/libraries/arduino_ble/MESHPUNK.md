# arduino_ble — Arduino 3.3.12's BLE library, vendored

Upstream: `libraries/BLE` of the `espressif/arduino-esp32` **3.3.12**
component (ESP Component Registry), Apache-2.0 (`LICENSE`, `NOTICE`) — the
same files the component manager downloaded into
`p4/managed_components/espressif__arduino-esp32` and
`s3/managed_components/espressif__arduino-esp32` (identical, checked by hash
on 2026-11-24).

Copied: `src/`, `LICENSE`, `NOTICE`, `README.md`, `library.properties`; not
`examples/`. `CMakeLists.txt` is ours: the 30 sources of the Arduino
component's `ARDUINO_LIBRARY_BLE_SRCS`.

The IDF 5 projects build this copy in place of the Arduino component's:
`CONFIG_ARDUINO_SELECTIVE_BLE=n` in `s3/sdkconfig.defaults` and
`p4/sdkconfig.defaults` keeps `libraries/BLE` out of the Arduino component
(no sources, no include directory), `s3/CMakeLists.txt` and
`p4/CMakeLists.txt` add this directory to the component search path, and
`p4/components/meshpunk` requires `arduino_ble`. The root project's
Arduino 2 envs do not use it.

## MESHPUNK patch: the server's objects are deleted with it

Upstream deletes the server in `BLEDevice::deinit()`, but `BLEServer` has no
destructor and `~BLEService` and `~BLECharacteristic` delete nothing they
hold, so every service, characteristic and descriptor stayed allocated after
a deinit. Meshpunk's BLE companion (`src/radio/ble_transport.cpp`) runs
`BLEDevice::init()` / `deinit()` at every BLE on/off; on the T-Deck and the
Wio L2 each off/on cycle kept about 1.7 KB of internal RAM.

- `BLEServer.h`, `BLEServer.cpp`: `~BLEServer()` (private; `BLEDevice` is a
  friend) deletes the services in its map.
- `BLEService.cpp`: `~BLEService()` deletes the characteristics in its map
  before freeing the NimBLE definition tables (which it already did).
- `BLECharacteristic.cpp`: `~BLECharacteristic()` deletes the descriptors in
  its map (upstream's body was empty).

The three maps are keyed by the object pointers, and their `getFirst()` /
`getNext()` return the keys without touching the objects, so each destructor
deletes while it walks its map.
- `BLEDevice.cpp`: `deinit()` deletes the server after the stack is stopped
  (upstream: before). While the NimBLE host runs, its attribute table points
  into the services' definition tables (`ble_gatts_register_chr` registers
  each value with its `ble_gatt_chr_def` as the argument) and a connection's
  GAP callback carries the server (`BLEServer::handleGAPEvent`);
  `nimble_port_stop()` ends open connections and delivers their disconnect
  events.

Objects taken out before the destructors run are not in those maps and stay
the caller's: `BLEService::removeCharacteristic()` and NimBLE's own pass in
`BLEService::start()` erase a characteristic from the map before deleting
it, and the same holds for descriptors.

Not changed, noted: on NimBLE, `BLEServer::removeService()` erases the
service from the map and marks it for deletion, and `resetGATT()` deletes
only the marked services it finds in the map, so a removed service is never
deleted. Meshpunk does not call `removeService()`.

## MESHPUNK patch: the device name is released with the stack

`BLEDevice::init()` keeps the name in the static `String m_deviceName`,
whose heap buffer upstream never frees. The first start of a session makes
that buffer behind the stack's own blocks, so after `deinit()` it splits the
free block those blocks leave (T-Deck heap trace: a 44-byte block inside the
largest internal free block). `deinit()` now assigns `nullptr` to it, after
the server is deleted: a `String` frees its buffer only in `invalidate()`,
which `copy(nullptr, 0)` reaches; assigning `""` keeps the buffer. The next
`init()` sets the name again.
