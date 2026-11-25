# esp_tinyusb — vendored for drive mode

Upstream: `espressif/esp_tinyusb` **2.4.0** from the ESP Component Registry,
Apache-2.0 — the same files the component manager downloaded into
`p4/managed_components/espressif__esp_tinyusb` and
`s3/managed_components/espressif__esp_tinyusb` (identical, checked with
`diff -r` on 2026-11-24). Used through `override_path` in the projects'
`main/idf_component.yml`.

Copied: everything but `test_apps/` and the registry's `CHECKSUMS.json` and
`.component_hash`.

## MESHPUNK patch: application medium

Drive mode (`src/usb/usb_msc_dev.cpp`) exposes the board's microSD card to
a PC as a USB drive. On ESP-IDF 5.5.6 this component's MSC class serves two
media: a wear-levelling SPI-flash partition and an SD/MMC card
(`sdmmc_card_t`); its generic block-device medium needs IDF 6.0.4
(`include/tinyusb_msc.h`, `CMakeLists.txt`). The T-Deck's and the Heltec
kit's cards are on SPI under the firmware's own SD library (`lib/SD`), which
has no `sdmmc_card_t`, and the component defines every TinyUSB MSC callback
(`tud_msc_*_cb`, `tinyusb_msc.c`) itself, so an application cannot serve the
sectors another way next to it.

The patch adds a third medium whose reads and writes are the
application's callbacks, built the way the SD/MMC medium is:

- `include/tinyusb_msc.h`: `tinyusb_msc_app_medium_t` (sector count, sector
  size, read and write callbacks, an optional eject callback) and
  `tinyusb_msc_new_storage_app()`.
- `include_private/msc_storage.h`: `STORAGE_MEDIUM_TYPE_APP`.
- `include_private/storage_app.h`, `storage_app.c` (new):
  `storage_app_open_medium()`, the `storage_medium_t` over the callbacks,
  and `storage_app_notify_eject()`. Mounting is refused
  (`ESP_ERR_NOT_SUPPORTED`): the application owns the filesystem, so the
  medium is exposed to the USB host only.
- `tinyusb_msc.c`: `tinyusb_msc_new_storage_app()`, the SD/MMC constructor's
  steps with the application medium, refusing
  `TINYUSB_MSC_STORAGE_MOUNT_APP`; `tud_msc_start_stop_cb()` also calls
  `storage_app_notify_eject()` on an eject (the firmware's drive mode shows
  "ejected by PC" from it, as the Arduino 2 USBMSC path did), and
  `tud_msc_inquiry_cb()` answers with the medium's vendor, product and
  revision strings when it gives them (`storage_app_inquiry()`; upstream's
  fixed "TinyUSB" / "TEST MSC Storage" / "0.1" otherwise).
- `CMakeLists.txt`: `storage_app.c` in the MSC sources.

Nothing upstream changes behaviour: the spiflash, SD/MMC and block-device
paths are untouched.
