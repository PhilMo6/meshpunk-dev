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
  the port; `_port_cmd_reset()` programs HCFG.FSLSSupp at the start of every
  port reset, before `usb_dwc_hal_port_toggle_reset()`, as ESP-IDF master's
  `usb_dwc_hal_port_toggle_reset()` does. The speed is settled during the
  reset (a high-speed device chirps then), and a reset comes only after a
  connection, with the core in host mode. A core soft reset
  (`hcd_port_recover()`, after a disconnection or a port error) clears HCFG
  and forces host mode, which takes at least 25 ms to take effect; a write
  at the power-on that follows the recovery at once did not hold, and the
  next device then ran at high speed (a hub unplugged and plugged in again
  came back at high speed while the firmware still ran full speed only).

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
reason. The same edits are in `s3/libraries/usb`.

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

The same edits are in `s3/libraries/usb`.

## MESHPUNK edits: an enumeration request timeout and restart (esp-usb PR #667), and the restart after a failed first request

ESP-IDF 5.5.6 makes one attempt at each enumeration request and bounds none.
A device that fails its first request (the first 8 bytes of its device
descriptor, `CHECK_SHORT_DEV_DESC`) is not used until it is plugged in again.
A request the device never finishes (the controller retries a NAK in
hardware) holds the enumeration, and every device after it, until the device
leaves.

- `enum.c`, `usbh.c`, `private_include/usbh.h`, `Kconfig`: esp-usb PR #667 at
  its head 275bb31e (`claudeStuff/meshpunk/dev_docs/esp-usb/pr667_275bb31e.diff`),
  with its names, stages and options:
  - A one-shot FreeRTOS timer bounds each enumeration request by
    `CONFIG_USB_HOST_ENUM_CTRL_TRANSFER_TIMEOUT_MS`. `enum_process()` runs no
    stage while a request is in flight; a request past its time is canceled
    (`usbh_dev_cancel_ctrl_xfers()`: the EP0 flush, dequeue and clear of a
    transfer error) and its check stage returns ESP_ERR_TIMEOUT.
  - The restart: the device object back to address 0, its EP0 size and
    descriptors reset (`usbh_dev_enum_reset()`), a port reset (stages
    `RECOVERY_RESET`, `RECOVERY_RESET_COMPLETE`), then `GET_SHORT_DEV_DESC`
    again, at most `CONFIG_USB_HOST_ENUM_TIMEOUT_RETRIES` times per device;
    then the enumeration is canceled.
  - The PR's tree opens the device under enumeration by its UID and queues the
    devices waiting for enumeration. 5.5.6 opens it at address 0 and
    enumerates one device at a time (`usbh_devs_add()` refuses a second device
    at address 0; `ext_port_process()` serves one port of one list for all
    hubs), which this port keeps: a device put back to address 0 cannot meet
    another one there.
- MESHPUNK additions to the PR (`enum.c`, `Kconfig`):
  - A failed first request (a STALL, a transaction error, an overflow, a
    short or malformed reply at `CHECK_SHORT_DEV_DESC`) restarts the same way,
    after `CONFIG_USB_HOST_ENUM_RETRY_DELAY_MS`, under the same count. A
    failure at a later stage cancels the enumeration, as in 5.5.6.
  - A refused port reset ends the enumeration: `usb_host.c` passes
    `hub_port_reset()`'s result back (`enum_event_data_t.reset_req.result`),
    and the reset stage (`SECOND_RESET`, `RECOVERY_RESET`) fails on it. 5.5.6
    drops that result and waits for `enum_proceed()` forever. A reset that
    was accepted is awaited without a bound (`single_thread.reset_pending`:
    `enum_process()` runs no stage meanwhile): it ends with its completion,
    or with the device's or hub's disconnection (`enum_cancel()`); a
    completion that no enumeration awaits is dropped. The wait has no bound
    because a hub port in mid-reset cannot be disabled: a cancel there would
    leave the device object at address 0, where it refuses every later
    device.
  - `enum_process()` at `ENUM_STAGE_IDLE` returns ESP_OK (5.5.6 aborts): the
    timeout timer and `enum_end_for_free_all()` can leave a processing
    request behind an enumeration that has ended since.
- `usb_host.c`, `enum.c`, `private_include/enum.h`:
  `usb_host_device_free_all()` ends an enumeration in progress
  (`enum_end_for_free_all()`: `enum_cancel()`, and the cancel of the request
  in flight), so its device is freed with the others. In 5.5.6 that device
  stays open until its enumeration ends, which a request that never finishes
  does not do, and a host stop then waits for ALL_FREE in vain.
- `include/usb/usb_host.h`, `usb_host.c`, `private_include/usb_private.h`,
  `enum.c`, `hub.c`, `ext_port.c`: `usb_host_config_t.report_cb` (and
  `report_cb_arg`) gets one line of text (`usb_host_report()`, at most 95
  characters) when an enumeration starts, when an attempt fails, when an
  enumeration ends without a device (a refusal by the enumeration filter
  excepted), for a root port disconnection, port error, overcurrent or failed
  reset, for a device a port does not add (with the channel counts), and for
  a hub port's errors. In 5.5.6 these are console lines only. The firmware
  writes them to its USB log.

The settings are in `sdkconfig.defaults`. The same edits are in
`s3/libraries/usb`.

## MESHPUNK edits: a device refused for want of a channel waits for one

ESP-IDF 5.5.6 allocates a host channel for a new device's control pipe in
`dev_tree_node_new()`. When none is free, `hcd_pipe_alloc()` refuses it with
ESP_ERR_NOT_SUPPORTED (for a device's control pipe behind a hub, the only
cause), `hub.c` disables the hub port, and the port stays disabled with the
device attached until its connection changes: the device is not used even
after channels come free.

- `hub.c`, `ext_port_event_callback()`: on ESP_ERR_NOT_SUPPORTED from
  `dev_tree_node_new()` the port is disabled through
  `ext_hub_port_wait_channel()` (`ext_hub.c`, `private_include/ext_hub.h`),
  and the device waits.
- `ext_port.c`, `private_include/ext_port.h`: the port driver's
  `wait_channel` entry disables the port as `disable` does, and puts the
  port in a list of ports whose device waits for a channel (its own list
  entry, `wait_entry`; flags `wait_channel`, `retry_due`).
  `ext_port_channel_freed()` tries each waiting port again: the port is
  handled as a new connection (status, reset, `EXT_PORT_CONNECTED`); a port
  that is being handled gets `retry_due` and is tried where its handling
  would complete (`handle_port_state()`, DISABLED). A port leaves the list
  on a connection change and when its hub is gone; `port_delete()` asserts
  it is not in the list, and `ext_port_uninstall()` refuses while the list
  is not empty.
- `hub.c`, `private_include/hub.h`, `usb_host.c`: `hub_channel_freed()` sets
  the hub driver's `HUB_DRIVER_ACTION_CHANNEL_FREED`, and `hub_process()` then
  calls `ext_port_channel_freed()`. `usb_host.c` calls it after each freed
  channel: in `ep_wrapper_free()` (an interface's endpoint) and on
  `USBH_EVENT_DEV_FREE` (the device's control pipe, freed before the event).
- Report lines: `Hub <address> port <number>: no free channel (<n> of <m> in
  use); device waits`, and on each retry `...: a channel is free; port
  reset`.

- `ext_port.c`, one request per port with the hub: `req_inflight` is set
  when a status or feature request for the port goes to the hub and cleared
  when it returns (`set_status()`, `req_process()`); `ext_port_process()`
  sends no status request while it is set. 5.5.6 handles a port only between
  the completion of the hub's interrupt URB and its re-enqueue, so the hub
  cannot report a change in mid-handling. A retry runs with that URB on the
  bus, and the hub reports the retry's own port reset: `get_status()` then
  asked for a second request on the hub's one control URB, which overwrote
  the first, was refused and released the hub, and the first request's
  completion reached `handle_device()`'s `abort()`. A disable outside a
  status change (`hub_port_disable()` for a port switched off) had the same
  exposure. Not covered: an error of the hub's interrupt transfer while a
  port is handled with that URB on the bus.
- `ext_port.c`: `port_wait_channel()` clears `has_enum_device` (it can be
  left from a device the port had before), and the end of a wait clears
  `waiting_recycle` (the refused device has no device object, so no recycle
  comes): either one left set kept the port first in the pending list.

5.5.6 handles one port at a time, so waiting ports are tried one after
another; one that finds no free channel waits again. Nothing is tried again
without a freed channel. The same edits are in `s3/libraries/usb`.

## MESHPUNK edits: a device freed after its hub's release freed its port, and the hub error reports

- `ext_hub.c`, `ext_hub_port_recycle()`: when the hub is being released and
  the port's record is already freed, the device's free returns ESP_OK. A
  port whose device has left it (a disable or a disconnection: `dev_state`
  NOT_PRESENT, the device object not freed yet) is freed at once by
  `port_gone()` when its hub is released; the device's free then reaches
  `device_release_port()` for that port, which in ESP-IDF 5.5.6 (and esp-usb
  master) asserts `ports[port_idx] != NULL`. Seen on the T-Deck: a host stop
  and start with a hub, a gamepad, a display adapter and a mouse attached,
  then `assert failed: device_release_port ext_hub.c:485`, reached from
  `USBH_EVENT_DEV_FREE` while the adapter's driver started.
- `ext_hub.c`: report lines (`usb_host_report()`) where the hub driver
  releases a hub for an error (`device_error()`'s three callers: an
  interrupt transfer that failed, an interrupt URB or a control request that
  was not submitted) and where a failed stage stops a hub until it is
  unplugged (`device_set_next_stage()`). In 5.5.6 these are console lines
  only.

The same edits are in `s3/libraries/usb` (`ext_hub.c` is the same file in
both copies).

## MESHPUNK edit: a root port disconnection after its device was freed (esp-usb 1.4.1)

- `hub.c`, `root_port_handle_events()`: ESP_ERR_NOT_FOUND from
  `dev_tree_node_dev_gone(NULL, 0)` is accepted, as in esp-usb 1.4.1 (commit
  e9b2c88, `claudeStuff/meshpunk/dev_docs/esp-usb/commit_e9b2c88_1.4.1.diff`):
  the device was freed and its node removed through the recycle path before
  the port's disconnection was handled. 5.5.6 aborts there (ESP_ERROR_CHECK);
  a device unplugged while `usb_host_device_free_all()` frees it reaches that
  line. The port then stays in recovery until the library is uninstalled.
  The same edit is in `s3/libraries/usb`.

## MESHPUNK edit: a connection gone at the end of its debounce (esp-usb PR #696)

- `hcd_dwc.c`, `_port_debounce()`, `hcd_port_handle_event()`: as esp-usb PR
  #696 (`claudeStuff/meshpunk/dev_docs/esp-usb/pr696.diff`). A device gone at
  the end of the debounce leaves the port in HCD_PORT_STATE_RECOVERY with the
  debounce lock kept, and the event is a disconnection: the hub driver
  recovers the port. 5.5.6 reports the connection anyway (the event's value
  is set before the debounce runs), the hub driver's reset of the empty port
  fails ("Root port reset failed") and the port waits, disconnected, with the
  lock released. The same edit is in `s3/libraries/usb`.

## MESHPUNK edits: the low-speed gate, in place of the 1 ms wait in the channel interrupt

ESP-IDF 5.5.6 waits 1 ms in the channel interrupt (`esp_rom_delay_us(1000)`
in `_buffer_check_done()`) after each control stage of a low-speed device
behind a full-speed hub (`ep_char.ls_via_fs_hub`; its note: "The HW can't
handle two transactions with preamble in one frame", IDF-12986). Each stage
then starts 1 ms after the previous one ended: later in the frame by that
stage's length. On the T-Deck (ESP32-S3), a low-speed mouse behind a hub
with a gamepad and a display adapter on the same hub gave port errors at
host start (the controller disables the port, `HCD_PORT_EVENT_ERROR`). In
each one recorded transfer by transfer, a full-speed control stage had
started while a low-speed-via-hub stage was on the bus; in two, the
low-speed stage had also started less than 160 us before a frame's end and
ended in the next frame.

- `hcd_dwc.c`, the low-speed gate (`port_t.ls_gate`, `pipe_t.gate`, the
  `_gate_*` functions): `_buffer_exec()` and `_buffer_exec_cont()` activate
  a channel through `_gate_activate()`.
  - A control stage of a low-speed device behind a full-speed hub is kept
    (its descriptor list, length and start index, in the pipe) and the
    start-of-frame interrupt (GINTMSK.Sof) is enabled. At a start of frame
    (`intr_hdlr_main()` reads GINTSTS.Sof before the HAL's decode, which
    clears every core interrupt bit) `_gate_sof()` starts the first kept
    low-speed stage if none is on the bus and at least
    `LS_GATE_MIN_FRAME_LEFT_US` (600 us) of the frame is left; otherwise it
    waits for the next start of frame. One low-speed stage is on the bus at a
    time. The interrupt is disabled when none waits. The frame's length in
    PHY clocks (the unit of HFNUM.FrRem) comes from the PHY's clock
    (`_gate_frame_clocks()`: 48000 on the full-speed PHY, 30000 on this
    board's UTMI PHY), not from HFIR.FrInt: nothing writes that register on
    the UTMI PHY, and it reads its reset value, 60000, while the frames are
    30000 clocks long.
  - While a low-speed stage waits or runs, a control or bulk activation of
    any other pipe is kept the same way. When the low-speed stage's channel
    event comes (done, error, halted), or it is dropped while still kept and
    none is on the bus (`_gate_forget()`), `_gate_release()` starts the kept
    ones in the order they came. Transfers already running go on. Interrupt and
    isochronous transfers are not kept: the controller runs them from the
    frame list at the start of each frame.
  - `_buffer_check_done()` no longer waits: the next stage of a low-speed
    transfer is kept for a later start of frame.
  - A pipe halted with its activation kept leaves the gate
    (`_pipe_cmd_halt()`, `_gate_forget()`): its channel was never active, so
    the HAL reports it halted at once, and the flush finishes its buffer as
    an executing one (`_pipe_cmd_clear()` asserts that the flush came
    first). A pipe is freed only after that, so the gate is empty at
    `hcd_port_recover()` (asserted).
  - The console line at a low-speed-via-hub pipe's allocation says so
    ("Low-speed via hub: control stages start at a start of frame (low-speed
    gate)").
- Costs: a low-speed stage waits up to 1 ms for a start of frame (0.5 ms on
  average; 5.5.6 waits 1 ms between stages, spinning in the interrupt).
  Other devices' new control and bulk transfers wait while a low-speed stage
  waits or runs: up to about 1.2 ms per stage, a few ms per low-speed control
  transfer, and as long as the low-speed device answers a stage with NAKs,
  until the transfer is canceled: after 1000 ms in an enumeration, and by the
  firmware where it gives up on a driver's request (the section on a
  client's cancel below). The start-of-frame interrupt comes once per ms
  only while a low-speed stage waits. With no low-speed device behind a hub
  nothing changes.
- Limits: the gate places a stage's first packet. A data stage of several
  packets (8 bytes each at low speed) runs on over the frames it needs, and
  a NAKed stage is repeated by the controller wherever in a frame it falls,
  as in 5.5.6. Periodic transfers run first in each frame, so an
  isochronous device that fills most of a frame moves the low-speed stage
  later in it. A transfer already running when a stage starts goes on
  beside it.
- On this ESP32-P4 the gate engages in full/low-speed-only mode: a hub runs at
  full speed there, and a low-speed device behind it gets `ls_via_fs_hub`.
- Seen: on the T-Deck, 13 host starts with the gamepad, the adapter and the
  mouse behind the hub gave no port error (2 at each start before); on this
  board in full/low-speed-only mode, the same three devices enumerated and
  their drivers started at 11 host starts of 11.

The same edits are in `s3/libraries/usb`.

## MESHPUNK edits: a client cancels its control transfers, and a halt that meets a channel error

ESP-IDF 5.5.6 gives a client no way to end a control transfer the device
never finishes (the controller repeats a NAKed stage), and
`usb_host_device_close()` asserts on a device with one in flight
(`usbh_dev_close()`). With the low-speed gate, such a stage of a low-speed
device behind a hub also keeps every other pipe's control and bulk
activations waiting.

- `include/usb/usb_host.h`, `usb_host.c`: `usb_host_device_cancel_control()`
  for a device the client has opened. `usbh.c`, `private_include/usbh.h`:
  `usbh_dev_cancel_ctrl_xfers()` (from PR #667) takes any device, not only
  one locked for enumeration: the EP0 flush, dequeue and clear. Every control
  transfer in flight on the device returns canceled through its callback.
- `hcd_dwc.c`, `_intr_hdlr_chan()`, the error case: when the error came ahead
  of a requested halt, the HAL's `halt_requested` is cleared and the task
  waiting in `_pipe_cmd_halt()` is notified. The HAL reports the error, not
  the halt (`usb_dwc_hal_chan_decode_intr()`), and leaves `halt_requested`
  set; 5.5.6 notifies the waiting task only for the halt event, so it waited
  for good. The cancels (the enumeration's timeout, a free-all during an
  enumeration, a client's cancel) use that halt on a channel that may error.

The firmware (`src/usb/usb_core.cpp`) cancels a control transfer where it
gives up on it, and waits for the given-up transfers before it closes a
device. The same edits are in `s3/libraries/usb`.

## MESHPUNK edit: a hub's control buffer sized for the hub driver's requests

- `ext_hub.c`, `EXT_HUB_CTRL_TRANSFER_MAX_DATA_LEN`: 64, one packet of a
  full- or high-speed control endpoint (a hub is never low speed), in place
  of `CONFIG_USB_HOST_CONTROL_TRANSFER_MAX_SIZE` (4096 in this build). The
  hub driver sends five requests through that transfer: device status (2
  bytes of data), the hub descriptor's fixed part (7), hub status (4), port
  status (4) and the port feature requests (no data). A static assert keeps
  the four sizes within the constant. ESP-IDF 5.5.6 and esp-usb 1.7.0 give
  every hub a buffer of the enumeration's size, which the enumeration needs
  for a device's configuration descriptor and a hub does not. The same edit
  is in `s3/libraries/usb`.

## MESHPUNK edit: the transfer descriptor lists and the frame list through one allocation function

- `hcd_dwc.c`, `dma_list_alloc()`, called by `port_obj_alloc()` (the frame
  list) and `buffer_block_alloc()` (a pipe's two transfer descriptor lists).
  On the ESP32-P4 internal RAM is behind a cache
  (`SOC_CACHE_INTERNAL_MEM_VIA_L1CACHE`), so the function makes the stock
  call (`heap_caps_aligned_calloc()` with `MALLOC_CAP_DMA |
  MALLOC_CAP_CACHE_ALIGNED`) and this build allocates as ESP-IDF 5.5.6 does.
  The function's other branch is for the ESP32-S3 (`s3/libraries/usb`, its
  MESHPUNK.md says what it does there); it is here so the two copies of the
  file differ only by the full/low-speed-only edits.

## Comparing with a newer ESP-IDF

`diff -r -x test_apps -x host_test <idf>/components/usb p4/libraries/usb`
shows the edits; `diff -r p4/libraries/usb s3/libraries/usb` shows only the
full/low-speed-only edits and this file. A newer ESP-IDF, or esp-usb, needs
each edit while the code it changes is as described above; esp-usb from 1.4.1
has the `dev_tree_node_dev_gone()` fix, from 1.6.0 `fsls_only` (through its
HAL) and from 1.6.1 the channel error fix. PR #667 and PR #696 were open on
2026-12-15; a release with PR #667 still needs the restart after a failed
first request, the refused port reset's result, the free-all edit and the
reports. The wait for a free channel is needed while a refused device's hub
port is only disabled, and the low-speed gate while `_buffer_check_done()`
waits 1 ms in the channel interrupt after each low-speed-via-hub control
stage (IDF-12986).
