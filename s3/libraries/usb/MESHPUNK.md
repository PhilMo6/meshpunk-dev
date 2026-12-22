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

## MESHPUNK edits: a claim of part of an interface, and the channel counts

ESP-IDF 5.5.6 allocates a pipe, and with it one of the controller's host
channels (8 on the ESP32-S3, 16 on the ESP32-P4's high-speed controller),
for every endpoint of a claimed interface's alternate setting, whether or
not the client ever submits to it. A pipe that finds no free channel is
refused with ESP_ERR_NOT_SUPPORTED, the code an unsupported pipe gets too.

- `include/usb/usb_host.h`, `usb_host.c`:
  `usb_host_interface_claim_endpoints()` claims an interface with only the
  listed endpoint addresses allocated.
  - `interface_claim()` takes the list (NULL: every endpoint, as
    `usb_host_interface_claim()` passes it), leaves the other endpoints'
    entries NULL, and refuses (ESP_ERR_NOT_FOUND) a list with an address the
    alternate setting does not have. `interface_release()` skips the NULL
    entries.
  - A transfer to an endpoint that was not allocated is refused by
    `usbh_ep_get_handle()` (ESP_ERR_NOT_FOUND).
- `include/usb/usb_host.h`, `usb_host.c`, `private_include/hub.h`, `hub.c`,
  `private_include/hcd.h`, `hcd_dwc.c`: `usb_host_lib_channels()`, through
  `hub_root_get_channels()` and `hcd_port_get_channels()`, gives the
  controller's channel count and the number allocated (the HAL's
  `chan_num_total` and `num_allocated`).

The firmware (`src/usb/usb_core.cpp`) uses the first for a driver that names
its endpoints (the driver ABI's `claim_endpoints`), and the second to tell a
claim that failed for want of a channel from one that failed for another
reason. The same edits are in `p4/libraries/usb`.

## MESHPUNK edits: the enumeration filter gets the hub port, and its refusal ends the enumeration

`CONFIG_USB_HOST_ENABLE_ENUM_FILTER_CALLBACK` is on (`sdkconfig.defaults`).
The firmware's filter (`kept_filter` in `src/usb/usb_core.cpp`) refuses a
device behind a hub that the user keeps switched off.

- `usb_host_enum_filter_cb_t` (`include/usb/usb_types_stack.h`) has a third
  argument: the port of the hub the device is behind, 0 for a device on the
  root port. `select_active_configuration()` in `enum.c` passes the
  enumerator's `parent_port_num`. ESP-IDF's callback gets the device
  descriptor only, which does not say where the device is; the firmware
  refuses no device on the root port.
- `enum_process()` in `enum.c` processes the cancel stage after the filter's
  refusal. `select_active_configuration()` calls `enum_cancel()`, which sets
  `ENUM_STAGE_CANCEL` and closes the device. In ESP-IDF `set_next_stage()`
  then reads that stage as the one that just ran and goes to idle:
  `stage_cancel()` does not run and the hub driver gets no
  `ENUM_EVENT_CANCELED`, so nothing disables the port or marks it active. A
  port of an external hub then stays first in `ext_port.c`'s list, and the
  hub's later ports are not handled. With the edit a refusal ends as every
  failed enumeration does: the port is disabled, the device object is
  removed, and the channel of its control pipe is free before the hub's
  next port is handled.

The same edits are in `p4/libraries/usb`.

## MESHPUNK edits: an enumeration request timeout and restart (esp-usb PR #667), and the restart after a failed first request

As in `p4/libraries/usb` (its MESHPUNK.md says why and what each part does):

- `enum.c`, `usbh.c`, `private_include/usbh.h`, `Kconfig`: esp-usb PR #667 at
  its head 275bb31e: each enumeration request bounded by
  `CONFIG_USB_HOST_ENUM_CTRL_TRANSFER_TIMEOUT_MS`, a request past its time
  canceled, and the enumeration restarted after a port reset at most
  `CONFIG_USB_HOST_ENUM_TIMEOUT_RETRIES` times; 5.5.6's one device at a time
  kept.
- MESHPUNK additions: a failed first request (`CHECK_SHORT_DEV_DESC`)
  restarts the same way, after `CONFIG_USB_HOST_ENUM_RETRY_DELAY_MS`, under
  the same count; a refused port reset ends the enumeration, and
  `enum_process()` at the idle stage returns.
- `usb_host.c`, `enum.c`, `private_include/enum.h`:
  `usb_host_device_free_all()` ends an enumeration in progress.
- `include/usb/usb_host.h`, `usb_host.c`, `private_include/usb_private.h`,
  `enum.c`, `hub.c`, `ext_port.c`: `usb_host_config_t.report_cb` (and
  `report_cb_arg`) gets the report lines. The S3 builds use no console, so
  the firmware's USB log is the only place these show.

`enum.c`, `usbh.c`, `ext_port.c`, `ext_hub.c`, `Kconfig`,
`private_include/usbh.h`, `private_include/enum.h`,
`private_include/usb_private.h`, `private_include/ext_port.h` and
`private_include/ext_hub.h` are the same files in both copies.

## MESHPUNK edits: a device refused for want of a channel waits for one

As in `p4/libraries/usb` (its MESHPUNK.md says why and how): a device behind
a hub whose control pipe finds no free channel (ESP_ERR_NOT_SUPPORTED from
`dev_tree_node_new()`) waits, its port disabled
(`ext_hub_port_wait_channel()`, the port driver's `wait_channel`), and is
tried again when a channel comes free (`hub_channel_freed()` from
`usb_host.c`'s `ep_wrapper_free()` and `USBH_EVENT_DEV_FREE`;
`HUB_DRIVER_ACTION_CHANNEL_FREED`; `ext_port_channel_freed()`). Files:
`hub.c`, `private_include/hub.h`, `usb_host.c`, `ext_port.c`,
`private_include/ext_port.h`, `ext_hub.c`, `private_include/ext_hub.h`. The
ESP32-S3 has 8 host channels, so this is where it happens first. With it,
`ext_port.c` sends the hub one request per port at a time (`req_inflight`).

## MESHPUNK edits: a device freed after its hub's release freed its port, and the hub error reports

As in `p4/libraries/usb` (its MESHPUNK.md says why): `ext_hub.c`'s
`ext_hub_port_recycle()` returns ESP_OK for a port that its hub's release
freed before the port's device was freed (ESP-IDF 5.5.6 asserts in
`device_release_port()`; seen here on the T-Deck), and `ext_hub.c` reports a
hub released or stopped for an error.

## MESHPUNK edits: the low-speed gate, in place of the 1 ms wait in the channel interrupt

As in `p4/libraries/usb` (its MESHPUNK.md says why and how): `hcd_dwc.c`'s
low-speed gate (`port_t.ls_gate`) starts a control stage of a low-speed
device behind a full-speed hub at a start of frame, and keeps other control
and bulk activations while such a stage waits or runs; `_buffer_check_done()`
no longer waits 1 ms in the channel interrupt. The port errors it is built
against were measured on the T-Deck with this copy (the records are in
`claudeStuff/meshpunk/plan_2026-12-15_p4_usb_hotplug_enum_and_stop_abort.md`,
section 11).

## MESHPUNK edits: a client cancels its control transfers, and a halt that meets a channel error

As in `p4/libraries/usb` (its MESHPUNK.md says why and how):
`usb_host_device_cancel_control()` (`usb_host.h`, `usb_host.c`, with
`usbh_dev_cancel_ctrl_xfers()` in `usbh.c` taking any device), and in
`hcd_dwc.c` a channel error that comes ahead of a requested halt clears the
HAL's `halt_requested` and notifies the task waiting for the halt.

## MESHPUNK edit: a root port disconnection after its device was freed (esp-usb 1.4.1)

- `hub.c`, `root_port_handle_events()`: ESP_ERR_NOT_FOUND from
  `dev_tree_node_dev_gone(NULL, 0)` is accepted, as in esp-usb 1.4.1 (commit
  e9b2c88) and in `p4/libraries/usb` (its MESHPUNK.md says why).

## MESHPUNK edit: a connection gone at the end of its debounce (esp-usb PR #696)

- `hcd_dwc.c`, `_port_debounce()`, `hcd_port_handle_event()`: as esp-usb PR
  #696 and `p4/libraries/usb` (its MESHPUNK.md says why): a device gone at
  the end of the debounce is a disconnection, and the port recovers.

## MESHPUNK edit: a hub's control buffer sized for the hub driver's requests

- `ext_hub.c`, `EXT_HUB_CTRL_TRANSFER_MAX_DATA_LEN`: 64, one packet of a
  full- or high-speed control endpoint (a hub is never low speed), in place
  of `CONFIG_USB_HOST_CONTROL_TRANSFER_MAX_SIZE` (4096 in this build). The
  hub driver sends five requests through that transfer: device status (2
  bytes of data), the hub descriptor's fixed part (7), hub status (4), port
  status (4) and the port feature requests (no data). A static assert keeps
  the four sizes within the constant. ESP-IDF 5.5.6 and esp-usb 1.7.0 give
  every hub a buffer of the enumeration's size, which the enumeration needs
  for a device's configuration descriptor and a hub does not: internal DMA
  RAM for as long as the hub is attached. The same edit is in
  `p4/libraries/usb`.

## MESHPUNK edit: the transfer descriptor lists and the frame list at their own size

- `hcd_dwc.c`, `dma_list_alloc()`, called by `port_obj_alloc()` (the frame
  list) and `buffer_block_alloc()` (a pipe's two transfer descriptor lists):
  where internal RAM is not behind a cache (the ESP32-S3) and the lists are
  not in PSRAM, the memory is asked for with `MALLOC_CAP_INTERNAL |
  MALLOC_CAP_8BIT` at the 512-byte boundary the controller needs, and a
  block outside the chip's DMA range (`esp_ptr_dma_capable()`; RTC memory
  matches `MALLOC_CAP_INTERNAL`) is refused. ESP-IDF 5.5.6 asks with
  `MALLOC_CAP_DMA | MALLOC_CAP_CACHE_ALIGNED`, and for those capabilities
  ESP-IDF's heap rounds the size up to the alignment asked for
  (`esp_heap_adjust_alignment_to_hw()`, `esp_mm/heap_align_hw.c`): a list of
  24 bytes (control), 16 (bulk), 256 (interrupt) or 128 (the frame list)
  takes 512. The rounding is for memory behind a cache, whose blocks must
  cover whole cache lines for the cache syncs; such targets (the ESP32-P4)
  keep the stock call. The controller reads and writes only the descriptors
  of a list (`HCTSIZ.NTD` gives it the list's length) and the frame list's
  32 entries, so the rest of each 512-byte page can hold other heap blocks.
  The same edit is in `p4/libraries/usb`, where it compiles to the stock
  call.

## Comparing with a newer ESP-IDF

`diff -r -x test_apps -x host_test <idf>/components/usb s3/libraries/usb`
shows the edits. A newer ESP-IDF needs the first while its
`device_enable_int_ep()` enqueues the interrupt URB without testing whether
it is enqueued, the second while its `hcd_urb_enqueue()` checks an
isochronous URB against `XFER_LIST_LEN_ISOC` and `_buffer_fill_isoc()`
asserts against that less `XFER_LIST_ISOC_MARGIN`, the third while its
`hcd_pipe_free()` does not write the frame list back, the fourth while
its `_intr_hdlr_chan()` marks a buffer done on a channel error with none
executing (esp-usb has the fix from 1.6.1), the fifth (UTMI PHY
targets) while its `usb_new_phy()` leaves bit 2 of `USB_UTMI.fc_06` at 0,
the sixth while its `interface_claim()` allocates every endpoint of an
interface and no call gives the channel counts, the seventh while its
`usb_host_enum_filter_cb_t` has no port argument and its `enum_process()`
calls `set_next_stage()` after the filter's refusal, the eighth while its
enumeration has no request timeout (PR #667; a release with it still needs
the restart after a failed first request, the refused port reset's result, the
free-all edit and the reports), the ninth while a device refused for want of
a channel only has its hub port disabled, the tenth while its
`port_gone()` frees a port whose device is not freed yet and its
`device_release_port()` asserts on that port (esp-usb master has both), the
eleventh while its `root_port_handle_events()` aborts on NOT_FOUND from
`dev_tree_node_dev_gone()` (esp-usb has the fix from 1.4.1), the twelfth
while its `hcd_port_handle_event()` reports a connection that the debounce did
not find (PR #696), and the thirteenth while its `_buffer_check_done()` waits
1 ms in the channel interrupt after each low-speed-via-hub control stage
(IDF-12986). The hub's control buffer edit is needed while `ext_hub.c` sizes
that buffer with `CONFIG_USB_HOST_CONTROL_TRANSFER_MAX_SIZE` (esp-usb 1.7.0
does), and `dma_list_alloc()` while `buffer_block_alloc()` and
`port_obj_alloc()` ask for their lists with `MALLOC_CAP_DMA` at a 512-byte
alignment (esp-usb 1.7.0 does).
