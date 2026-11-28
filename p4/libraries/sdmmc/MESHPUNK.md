# sdmmc — ESP-IDF's SD/MMC protocol layer, vendored for the stop command after a failed transfer

Upstream: ESP-IDF **v5.5.6** `components/sdmmc` (Apache-2.0, the ESP-IDF
license), the copy in the PlatformIO package `framework-espidf`
(`version.txt` 5.5.6) that the P4 and S3 projects build against. Listed in
EXTRA_COMPONENT_DIRS of the four ESP-IDF 5 projects (`p4/CMakeLists.txt`,
`s3/CMakeLists.txt`, `p4/updater/CMakeLists.txt`,
`s3/updater/CMakeLists.txt`), so each builds it in place of IDF's
`components/sdmmc`. The Arduino 2 builds (root `platformio.ini`) link the
SDK's prebuilt `libsdmmc.a` and do not see it.

Copied: every file but `test_apps/` (checked identical with `diff -r` before
the first edit). One file is edited: `sdmmc_cmd.c`.

## MESHPUNK edits: `sdmmc_cmd.c`

ESP-IDF 5.5.6 leaves a card as a failed read or write command left it:
`sdmmc_read_sectors_dma` and `sdmmc_write_sectors_dma` read the card's
status and return, and the host driver sends the stop command (CMD12) by
itself only with a multiple-block command that completes
(`esp_driver_sdmmc`, `sdmmc_transaction.c`: `send_auto_stop`). A card left
sending data (state 5 of the card status) or receiving it (state 6) answers
every later read and write with ILLEGAL_COMMAND until it gets the stop
command or is reset.

- `sdmmc_stop_after_failed_transfer()` (new, static): for a card whose status
  shows state 5 or 6, sends CMD12, reads the status again and polls until the
  card reports the transfer state (`sdmmc_wait_for_idle`, 5 s at most). It
  goes by the state, not by the command that failed. A card in any other
  state gets no stop command: one left programming (state 7) is waited for
  by the multiple-block write's own `sdmmc_wait_for_idle`, and not at all
  after a single-block write that failed (as in ESP-IDF). Each step is an
  `ESP_LOGE` line that names the calling function; `s_stops_after_failure`
  counts the stop commands sent and is printed with the first. SD mode only
  (the callers test `host_is_spi()`).
- `sdmmc_read_sectors_dma`: calls it in the error branch, after the log
  lines, when the status command answered.
- `sdmmc_write_sectors_dma`: calls it at the start of the error branch; the
  multiple-block branch's own `sdmmc_wait_for_idle` is skipped when the stop
  command was sent (the new function has waited then, or found no status to
  wait on). The result of the written-blocks count (ACMD22) has its
  own variable, `err_acmd22`: ESP-IDF 5.5.6 stores it in `err`, which the
  branch returns, so a failed write whose count the card answered returned
  ESP_OK.

Both functions return the failed command's error. A card that does not answer
the status command gets no stop command.

## Comparing with a newer ESP-IDF

`diff -r -x test_apps <idf>/components/sdmmc p4/libraries/sdmmc` shows the
edits. A newer ESP-IDF needs them while its `sdmmc_read_sectors_dma` and
`sdmmc_write_sectors_dma` return from their error branches without sending
`MMC_STOP_TRANSMISSION`, and the `err_acmd22` edit while its write function
assigns the count's result to `err`.
