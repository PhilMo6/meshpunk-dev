/*
 * MESHPUNK: the application medium (tinyusb_msc_app_medium_t, tinyusb_msc.h).
 * Not part of upstream esp_tinyusb; see ../MESHPUNK.md.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include "esp_err.h"
#include "msc_storage.h"
#include "tinyusb_msc.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Open the storage medium for an application medium
 *
 * @note Only one application medium can be open at a time. To open a new
 * one, the previous one must be closed first.
 *
 * @param[in] app The application's medium (copied).
 * @param[out] medium Pointer to the storage medium.
 *
 * @return
 *    - ESP_OK: Storage API returned successfully.
 *    - ESP_ERR_INVALID_ARG: app or medium is NULL, a callback is missing or the sector size is 0.
 *    - ESP_ERR_INVALID_STATE: an application medium is already open.
 */
esp_err_t storage_app_open_medium(const tinyusb_msc_app_medium_t *app, const storage_medium_t **medium);

/**
 * @brief Pass the USB host's eject to the open application medium's
 *        on_eject callback (nothing when no medium is open or it has none).
 *
 * @note For tud_msc_start_stop_cb() (tinyusb_msc.c).
 */
void storage_app_notify_eject(void);

/**
 * @brief The open application medium's SCSI INQUIRY strings, written into the
 *        caller's fields space-padded and not NUL-terminated, as SCSI wants
 *        them (TinyUSB hands the fields over zero-filled, msc_device.c).
 *        False when no application medium is open or it gives none.
 *
 * @note For tud_msc_inquiry_cb() (tinyusb_msc.c).
 */
bool storage_app_inquiry(uint8_t vendor_id[8], uint8_t product_id[16], uint8_t product_rev[4]);

#ifdef __cplusplus
}
#endif
