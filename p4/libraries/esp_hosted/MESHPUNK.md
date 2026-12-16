# esp_hosted — vendored for the T-Display P4

Upstream: `espressif/esp_hosted` **2.12.13** from the ESP Component Registry
(esp-hosted-mcu commit `dd0176e5fc959d79b306f6677a2f878123c58e9a`),
Apache-2.0. Used by `p4/main/idf_component.yml` through `override_path`.

Copied: `CMakeLists.txt`, `Kconfig`, `idf_component.yml`, `LICENSE`,
`README.md`, `CHANGELOG.md`, `sdkconfig.rename`, `host/`, `common/`.
Left out (not part of the host build): `docs/`, `examples/`, `slave/`,
`tools/`, `sdkconfig.ci.all_features_enabled`.

The C6 runs LilyGo's esp-hosted 2.12.3 slave image
(`p4/c6_fw/`, written by rung 7d).

## MESHPUNK patch: co-processor reset callback

The T-Display P4 drives the C6's EN line through an XL9535 expander (IO14),
not a GPIO. Upstream resets the co-processor by pulsing its configured reset
GPIO (54 by default on the P4, a user-header pin on this board) and asserts
that one is set. The patch follows the shape of LilyGo's fork
(Llgok/esp-hosted-mcu, Apache-2.0, commits e47ae3c1 and 719343ba):

- `Kconfig`: `ESP_HOSTED_AUTO_INIT` (default y) — off = the boot-time
  constructor that calls `esp_hosted_init()` is not built.
- `CMakeLists.txt`: `port_esp_hosted_host_init.c` built only with
  `CONFIG_ESP_HOSTED_AUTO_INIT`.
- `host/api/include/esp_hosted_transport_config.h`:
  `esp_hosted_sdio_reset_fn_t`, `esp_hosted_sdio_set_reset_callback()`,
  `esp_hosted_sdio_get_reset_callback()`.
- `host/api/src/esp_hosted_transport_config.c`: the callback storage and
  the two functions.
- `host/drivers/transport/sdio/sdio_drv.c`: `transport_gpio_reset()` drives
  each level through the callback when one is registered and configures the
  reset GPIO only otherwise; both callers report a failed reset and stop.
- `host/port/esp/freertos/src/port_esp_hosted_host_sdio.c`: the transport
  log names `Slave_Reset[callback]` instead of the unused GPIO.

## MESHPUNK patch: block size of the shared transmit pool

`host/drivers/transport/transport_drv.c`,
`transport_drv_common_mempool_create()`: the pool that holds the station and
access-point frames on their way to the bus has blocks of
`MAX_TRANSPORT_BUFFER_SIZE` (1536 on SDIO) where upstream has
`ESP_TRANSPORT_MAX_BUF_SIZE` (1600).

The frames are sent from these blocks without a copy, as SDIO block
transfers. The SDMMC host accepts a buffer for a block transfer only when
its address is a multiple of the cache line of the memory it lies in
(`sdmmc_host_check_buffer_alignment` in ESP-IDF's `esp_driver_sdmmc`);
`sdmmc_io_write_blocks` returns `ESP_ERR_INVALID_ARG` otherwise. With
`CONFIG_ESP_HOSTED_MEMPOOL_PREFER_SPIRAM` the pool is in PSRAM, whose cache
line is 128 bytes under `CONFIG_CACHE_L2_CACHE_LINE_128B`
(`p4/sdkconfig.defaults` has both). The pool starts on that line and its
blocks follow one another, so with 1600-byte blocks every second one
starts 64 bytes off it. The pool hands out its first free block, which is
the first block whenever one frame at a time is in flight; a second frame
in flight takes the second block, the write fails, esp-hosted retries the
same buffer once (`MAX_SDIO_WRITE_RETRY`), logs
`Unrecoverable host sdio state` and restarts the host
(`CONFIG_ESP_HOSTED_TRANSPORT_RESTART_ON_FAILURE`). 1536 is a multiple of
128.

A block holds the payload header and a frame of up to `MAX_PAYLOAD_SIZE`
(1524) bytes. In the same file, `transport_drv_sta_tx()` and
`transport_drv_ap_tx()` refuse a longer frame (error log, `ESP_FAIL`)
before they copy it into the block. Upstream leaves that length to
`esp_hosted_tx()`, which the two functions call after the copy and which
refuses it the same way.

## MESHPUNK patch: the streaming receive buffers, allocated once

In SDIO streaming mode (`CONFIG_ESP_HOSTED_SDIO_OPTIMIZATION_RX_STREAMING_MODE`,
the P4's setting) one read takes everything the co-processor has queued
for the host, and the driver reads it into one of two receive buffers,
used in turn (`double_buf`).

Upstream allocates each buffer on the first read. In `sdio_rx_get_buffer()`
it replaces a buffer with a larger one whenever a longer read comes: the
read's length rounded up to whole 512-byte blocks, in PSRAM with
`CONFIG_ESP_HOSTED_MEMPOOL_PREFER_SPIRAM`. Each replacement is a new
block, placed wherever a free block fits at that moment. On the P4 these
blocks landed in the free space between the LoRa protocol blocks, and the
next LoRa block landed elsewhere: once 241,668 B higher, which took 512 KB
off the largest free PSRAM block while MeshCore ran
(`dev_docs/measurements/2026-12-15_p4_esp_hosted_rx_buffer_growth.md`).

- `host/port/esp/freertos/include/port_esp_hosted_host_config.h`:
  `H_SDIO_RX_STREAM_SLAVE_TX_Q`, the most packets the co-processor holds
  queued for the host. The C6 image in `p4/c6_fw/` (esp-hosted 2.12.3)
  reports 20 in its INIT event.
- `host/drivers/transport/sdio/sdio_drv.c`:
  - `H_SDIO_RX_STREAM_BUF_SIZE` = `H_SDIO_RX_STREAM_SLAVE_TX_Q` ×
    `MAX_SDIO_BUFFER_SIZE` (20 × 1536 = 30,720 B, a whole number of
    blocks, checked at build time).
  - `bus_init_internal()` allocates both buffers at that size before the
    read thread starts and logs their addresses
    (`stream receive buffers: 2 x 30720 B at ...`).
  - `sdio_rx_get_buffer()` keeps upstream's replacement for a read longer
    than the buffer, and logs an error when it happens.
- `host/drivers/transport/transport_drv.c`, the INIT event: an error when
  the co-processor reports a send queue longer than
  `H_SDIO_RX_STREAM_SLAVE_TX_Q`.

A read cannot be split to fit a smaller buffer: the streaming parser
(`sdio_push_data_to_queue()`) drops the rest of a read whose last packet
is cut short.

Every changed spot carries a `MESHPUNK` comment.
