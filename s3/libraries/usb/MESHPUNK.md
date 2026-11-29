# usb — ESP-IDF's USB host library, vendored for the ESP32-S3 builds

Upstream: ESP-IDF **v5.5.6** `components/usb` (Apache-2.0, the ESP-IDF
license), the copy in the PlatformIO package `framework-espidf`
(`version.txt` 5.5.6) that the S3 project builds against. Listed in
`s3/CMakeLists.txt` EXTRA_COMPONENT_DIRS, so the S3 firmware uses it in place
of IDF's `components/usb`. The S3 updater project (`s3/updater/`) does not
list it: it runs no host mode. The T-Display P4 builds `p4/libraries/usb`,
which also carries the split-transaction edits (its MESHPUNK.md).

Copied: every file but `test_apps/` and `host_test/` (checked identical with
`diff -r` on 2026-11-28 before the first edit).

## MESHPUNK edit: a hub's interrupt URB enqueued once

- `ext_hub.c`, `device_enable_int_ep()`: returns ESP_OK without enqueueing
  when the hub's interrupt IN URB is still enqueued (`in_urb->usb_host_inflight`,
  set here on a successful enqueue and cleared by `handle_ep1_dequeue()`).
  ESP-IDF 5.5.6 enqueues it again whenever ext_port's `handle_complete()`
  reports every port of the hub handled; for a port handled outside a
  status-change cycle (`hub_port_disable()` while the hub is idle, the
  firmware's `_usb_port_off`) the URB is still waiting for the hub's next
  report, `hcd_urb_enqueue()` refuses it (ESP_ERR_INVALID_STATE) and
  `handle_complete()` aborts (ESP_ERROR_CHECK). The same edit is in
  `p4/libraries/usb`.

## MESHPUNK edit: an isochronous URB's span checked against the fill's bound

- `hcd_dwc.c`, `hcd_urb_enqueue()`: refuses (ESP_ERR_INVALID_SIZE) an
  isochronous URB whose packets times the pipe's interval exceed
  `XFER_LIST_LEN_ISOC - XFER_LIST_ISOC_MARGIN` (61 (micro)frames), the bound
  `_buffer_fill_isoc()` asserts. ESP-IDF 5.5.6 refuses only above
  `XFER_LIST_LEN_ISOC` (64), so a URB spanning 62-64 passes the check and
  then aborts the firmware in that assert (assertions are on in the P4 and
  S3 builds). The same edit is in `p4/libraries/usb`.

## Comparing with a newer ESP-IDF

`diff -r -x test_apps -x host_test <idf>/components/usb s3/libraries/usb`
shows the edits. A newer ESP-IDF needs the first while its
`device_enable_int_ep()` enqueues the interrupt URB without testing whether
it is enqueued, and the second while its `hcd_urb_enqueue()` checks an
isochronous URB against `XFER_LIST_LEN_ISOC` and `_buffer_fill_isoc()`
asserts against that less `XFER_LIST_ISOC_MARGIN`.
