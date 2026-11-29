# usb — ESP-IDF's USB host library, vendored for full-speed-only host mode

Upstream: ESP-IDF **v5.5.6** `components/usb` (Apache-2.0, the ESP-IDF
license), the copy in the PlatformIO package `framework-espidf`
(`version.txt` 5.5.6) that the P4 project builds against. Listed in
`p4/CMakeLists.txt` EXTRA_COMPONENT_DIRS, so the P4 build uses it in place
of IDF's `components/usb`; the S3 project builds `s3/libraries/usb`.

Copied: every file but `test_apps/` and `host_test/` (checked identical with
`diff -r` on 2026-11-25 before the first edit). The split-transaction edits
of 2026-11-25 (split mode: Buffer DMA with split transactions for full- and
low-speed devices behind a high-speed hub, no isochronous pipes) were taken
out on 2026-11-28 by copying `s3/libraries/usb`'s files back, which are the
same ESP-IDF copy with the edits both copies share; the full-speed-only mode
below replaces split mode.

## MESHPUNK edits: full/low-speed only host

ESP-IDF 5.5.6 has no transaction translator (TT) support: behind a USB 2.0
hub on a high-speed port, its hub driver disables the port of every full- or
low-speed device ("Connected device is FS, transaction translator (TT) is
not supported"). A host that does not answer the high-speed chirp keeps the
hub at full speed, and the devices behind it then need no translator, with
isochronous pipes as on a full-speed port. esp-usb 1.6.0 (Espressif's USB
host library after ESP-IDF's component) added this as
`usb_host_config_t.fsls_only`, which hands a flag to a newer ESP-IDF HAL;
ESP-IDF 5.5.6's HAL has no such flag, but its LL has the register write,
`usb_dwc_ll_hcfg_set_fsls_supp_only()` (HCFG.FSLSSupp), never called. The
edits use esp-usb's field name and path:

- `include/usb/usb_host.h`, `usb_host.c`: `usb_host_config_t.fsls_only`,
  passed to the hub driver; `usb_host_lib_fsls_wanted()`.
- `private_include/hub.h`, `hub.c`: `hub_config_t.fsls_only`, passed to the
  root port's `hcd_port_config_t`; where the hub driver refuses a full- or
  low-speed device behind a high-speed hub it also sets a flag, which
  `hub_fsls_wanted_take()` returns and clears.
- `private_include/hcd.h`, `hcd_dwc.c`: `hcd_port_config_t.fsls_only`, kept in
  the port; `_port_cmd_power_on()` programs HCFG.FSLSSupp after
  `usb_dwc_hal_port_init()` and before the power toggle: in host mode (the
  HAL forces host mode at init and the HCD waits INIT_DELAY_MS for it), before
  the port's first reset, and again at every power-on, so also after
  `hcd_port_recover()`'s core soft reset.

The firmware (`src/usb/usb_core.cpp`) starts each host session at high speed
and installs the library again with `fsls_only` when
`usb_host_lib_fsls_wanted()` reports a refused device. A low-speed device
behind the hub in this mode needs the UTMI PHY's preamble bit (the edit
below).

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

## MESHPUNK edit: the frame list written back when a pipe is freed

- `hcd_dwc.c`, `hcd_pipe_free()`: `CACHE_SYNC_FRAME_LIST()` after
  `usb_dwc_hal_chan_free()`. The HAL takes a periodic (interrupt or
  isochronous) channel off every frame list entry in cached memory; ESP-IDF
  5.5.6 writes the list back to memory in `hcd_pipe_alloc()` and at a port
  reset but not here, so until the next pipe allocation the periodic
  scheduler read the freed channel's entries. The P4's internal RAM is behind
  its L1 cache (SOC_CACHE_INTERNAL_MEM_VIA_L1CACHE). The same edit is in
  `s3/libraries/usb`, where the macro is empty.

## MESHPUNK edit: a channel error with no buffer executing (esp-usb 1.6.1)

- `hcd_dwc.c`, `_intr_hdlr_chan()`, USB_DWC_HAL_CHAN_EVENT_ERROR: dropped when
  the pipe has no buffer executing. esp-usb 1.6.1 fixed this, "seen on device
  disconnect on ESP32-P4": when a device is unplugged while its pipes are
  being halted and flushed, the flush has retired every buffer before the
  channel's error interrupt; ESP-IDF 5.5.6 then marks a buffer done anyway,
  which underflows buffer_num_to_exec and parses an empty slot
  (`_buffer_parse()` asserts urb != NULL). The same edit is in
  `s3/libraries/usb`.

## MESHPUNK edit: the UTMI PHY's preamble bit set in host mode

- `usb_phy.c`, `usb_new_phy()`: after `usb_utmi_hal_init()`, when the PHY is
  set up for host mode, bit 2 of `USB_UTMI.fc_06` is set (`pre_hphy_lsie`,
  described as "Dis_preamble enable" in ESP-IDF's
  `soc/esp32p4/register/hw_ver1/soc/usb_utmi_struct.h`; reset value 0).
  ESP-IDF 5.5.6's `_usb_utmi_hal_init()` writes only bits 0 and 3 of that
  register (`ls_par_en`, `ls_kpalv_en`: 0x49).
  - With the bit at 0, a low-speed device behind a full-speed hub fails its
    first request: three transaction errors on the default pipe,
    "CHECK_SHORT_DEV_DESC FAILED", the hub port disabled.
  - With it at 1, a low-speed keyboard (HP 0461:4E67) behind a hub running at
    full speed enumerates and types. A Logitech Brio 101 (microphone and
    camera at full speed) and a thumb drive on the same hub ran without
    errors.
  - A hub runs at full speed in full/low-speed-only mode, and a USB 1.1 hub
    always does.
- The same edit is in `s3/libraries/usb`, where it is compiled out (no UTMI
  PHY, `SOC_USB_UTMI_PHY_NUM` 0).

## Comparing with a newer ESP-IDF

`diff -r -x test_apps -x host_test <idf>/components/usb p4/libraries/usb`
shows the edits; `diff -r p4/libraries/usb s3/libraries/usb` shows only the
full/low-speed-only edits and this file. A newer ESP-IDF, or esp-usb, needs
each edit while the code it changes is as described above; esp-usb from 1.6.0
has `fsls_only` (through its HAL) and from 1.6.1 the channel error fix.
