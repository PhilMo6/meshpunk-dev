# usb — ESP-IDF's USB host library, vendored for the ESP32-S3 builds

Upstream: ESP-IDF **v5.5.6** `components/usb` (Apache-2.0, the ESP-IDF
license), the copy in the PlatformIO package `framework-espidf`
(`version.txt` 5.5.6) that the S3 project builds against. Listed in
`s3/CMakeLists.txt` EXTRA_COMPONENT_DIRS, so the S3 firmware uses it in place
of IDF's `components/usb`. The S3 updater project (`s3/updater/`) does not
list it: it runs no host mode. The T-Display P4 builds `p4/libraries/usb`:
these files plus its full/low-speed-only edits (its MESHPUNK.md).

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

## MESHPUNK edit: the frame list written back when a pipe is freed

- `hcd_dwc.c`, `hcd_pipe_free()`: `CACHE_SYNC_FRAME_LIST()` after
  `usb_dwc_hal_chan_free()`, as in `p4/libraries/usb` (its MESHPUNK.md says
  why). On the ESP32-S3 the macro is empty: its internal RAM is not behind a
  cache (no SOC_CACHE_INTERNAL_MEM_VIA_L1CACHE), so the build is unchanged.

## MESHPUNK edit: a channel error with no buffer executing (esp-usb 1.6.1)

- `hcd_dwc.c`, `_intr_hdlr_chan()`, USB_DWC_HAL_CHAN_EVENT_ERROR: dropped when
  the pipe has no buffer executing, as in `p4/libraries/usb` (its MESHPUNK.md
  says why: esp-usb 1.6.1's fix for an assert in `_buffer_parse()` on a
  device unplugged while its pipes are being flushed).

## MESHPUNK edit: the UTMI PHY's preamble bit set in host mode

- `usb_phy.c`, `usb_new_phy()`: after `usb_utmi_hal_init()`, when the PHY is
  set up for host mode, bit 2 of `USB_UTMI.fc_06` is set, as in
  `p4/libraries/usb` (its MESHPUNK.md says why: without it, a low-speed
  device behind a full-speed hub fails its first request). The ESP32-S3 has
  no UTMI PHY (`SOC_USB_UTMI_PHY_NUM` 0): the code is compiled out and the
  build is unchanged.

## Comparing with a newer ESP-IDF

`diff -r -x test_apps -x host_test <idf>/components/usb s3/libraries/usb`
shows the edits. A newer ESP-IDF needs the first while its
`device_enable_int_ep()` enqueues the interrupt URB without testing whether
it is enqueued, the second while its `hcd_urb_enqueue()` checks an
isochronous URB against `XFER_LIST_LEN_ISOC` and `_buffer_fill_isoc()`
asserts against that less `XFER_LIST_ISOC_MARGIN`, the third while its
`hcd_pipe_free()` does not write the frame list back, the fourth while
its `_intr_hdlr_chan()` marks a buffer done on a channel error with none
executing (esp-usb has the fix from 1.6.1), and the fifth (UTMI PHY
targets) while its `usb_new_phy()` leaves bit 2 of `USB_UTMI.fc_06` at 0.
