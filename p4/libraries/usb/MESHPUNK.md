# usb — ESP-IDF's USB host library, vendored for split transactions

Upstream: ESP-IDF **v5.5.6** `components/usb` (Apache-2.0, the ESP-IDF
license), the copy in the PlatformIO package `framework-espidf`
(`version.txt` 5.5.6) that the P4 project builds against. Listed in
`p4/CMakeLists.txt` EXTRA_COMPONENT_DIRS, so the P4 build uses it in place
of IDF's `components/usb`; the S3 project does not list it.

Copied: every file but `test_apps/` and `host_test/` (checked identical with
`diff -r` on 2026-11-25 before the first edit).

## MESHPUNK edits: split mode

ESP-IDF 5.5.6 has no transaction translator (TT) support: behind a USB 2.0
hub on a high-speed port, its hub driver disables the port of every full- or
low-speed device ("Connected device is FS, transaction translator (TT) is
not supported"). Reaching such a device takes split transactions: each of
its packets goes to the hub as a start-split and comes back with a
complete-split. The DWC core sends split transactions in Buffer DMA mode;
IDF's HCD runs Scatter/Gather DMA only, and the core selects the DMA mode
for the whole host (HCFG.DescDMA). The edits add a second mode, split mode,
chosen when the library is installed:

- `include/usb/usb_host.h`, `usb_host.c`: `usb_host_config_t.split_mode`,
  passed to the HCD; `usb_host_lib_split_wanted()`.
- `private_include/hcd.h`, `hcd_dwc.c`: `hcd_config_t.split_mode`;
  `hcd_pipe_config_t.tt_hub_addr` / `tt_port`; `hcd_port_split_mode()`. In
  split mode the port is enabled without Scatter/Gather DMA (HCFG.DescDMA
  keeps its reset value 0) and without the periodic frame-list scheduler,
  and a software engine (section "MESHPUNK: Split mode" at the end of
  hcd_dwc.c) runs the HCD's QTD lists: one channel programming per QTD, or
  per packet for a device behind a TT, each QTD written back as the
  Scatter/Gather core does, so the HCD's fill/parse code is unchanged. The
  channel calls go through `_chan_activate()`, `_chan_stop_idx()`,
  `_chan_request_halt()` and `_pipe_apply_ep_char()`, which pick the HAL
  (Scatter/Gather) or the engine; `_intr_hdlr_chan()`'s event handling moved
  to `_intr_hdlr_chan_event()`. Interrupt pipes poll at their interval from
  the SOF interrupt (`_bdma_sched()`, from `intr_hdlr_main()`). Isochronous
  pipes are refused in split mode; a pipe with TT info is refused without
  it. HCCHAR.EC = 1 and HCSPLT are programmed for every channel in split
  mode.
- `private_include/usbh.h`, `usbh.c`: `usbh_dev_params_t.tt_hub_addr` /
  `tt_port`, kept in the device object and passed to every pipe of the
  device; `usbh_dev_get_tt()`.
- `private_include/hub.h`, `hub.c`: a full/low-speed device on a high-speed
  hub gets that hub's address and port as its TT (below a full-speed hub, its
  parent's TT); without split mode the port stays disabled and
  `hub_split_wanted_take()` reports it.

Not in split mode: isochronous transfers; CLEAR_TT_BUFFER after a failed
bulk/control split; TT bandwidth budgeting.

The firmware (`src/usb/usb_core.cpp`) starts each host session without split
mode and installs the library again with it when `usb_host_lib_split_wanted()`
reports a refused device.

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
  `s3/libraries/usb`.

## MESHPUNK edit: an isochronous URB's span checked against the fill's bound

- `hcd_dwc.c`, `hcd_urb_enqueue()`: refuses (ESP_ERR_INVALID_SIZE) an
  isochronous URB whose packets times the pipe's interval exceed
  `XFER_LIST_LEN_ISOC - XFER_LIST_ISOC_MARGIN` (61 (micro)frames), the bound
  `_buffer_fill_isoc()` asserts. ESP-IDF 5.5.6 refuses only above
  `XFER_LIST_LEN_ISOC` (64), so a URB spanning 62-64 passes the check and
  then aborts the firmware in that assert (assertions are on in the P4 and
  S3 builds). The same edit is in `s3/libraries/usb`.
