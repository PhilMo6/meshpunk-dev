/*
 * MESHPUNK: the application medium (tinyusb_msc_app_medium_t, tinyusb_msc.h):
 * a storage_medium_t whose reads and writes are the application's own
 * callbacks. Not part of upstream esp_tinyusb; see MESHPUNK.md.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <string.h>
#include "esp_log.h"
#include "esp_err.h"
#include "esp_check.h"
#include "storage_app.h"

static const char *TAG = "storage_app";

static tinyusb_msc_app_medium_t s_app;
static bool s_open = false;

// The application owns the filesystem on this medium: it is exposed to the
// USB host only, so there is nothing to mount here.
static esp_err_t storage_app_mount(BYTE pdrv)
{
    (void)pdrv;
    ESP_LOGE(TAG, "an application medium is not mounted by this component");
    return ESP_ERR_NOT_SUPPORTED;
}

static esp_err_t storage_app_unmount(void)
{
    return ESP_OK;
}

static esp_err_t storage_app_read(uint32_t lba, uint32_t offset, size_t size, void *dest)
{
    return s_app.read(lba, offset, size, dest);
}

static esp_err_t storage_app_write(uint32_t lba, uint32_t offset, size_t size, const void *src)
{
    return s_app.write(lba, offset, size, src);
}

static esp_err_t storage_app_get_info(storage_info_t *info)
{
    ESP_RETURN_ON_FALSE(info, ESP_ERR_INVALID_ARG, TAG, "Storage info pointer can't be NULL");

    info->total_sectors = s_app.sector_count;
    info->sector_size = s_app.sector_size;
    return ESP_OK;
}

static void storage_app_close(void)
{
    memset(&s_app, 0, sizeof(s_app));
    s_open = false;
}

static const storage_medium_t app_storage_medium = {
    .type = STORAGE_MEDIUM_TYPE_APP,
    .mount = &storage_app_mount,
    .unmount = &storage_app_unmount,
    .read = &storage_app_read,
    .write = &storage_app_write,
    .get_info = &storage_app_get_info,
    .close = &storage_app_close,
};

void storage_app_notify_eject(void)
{
    if (s_open && s_app.on_eject != NULL) {
        s_app.on_eject();
    }
}

// A SCSI INQUIRY text field: the string, then spaces to the field's width.
static void copy_field(uint8_t *dst, size_t cap, const char *src)
{
    size_t n = strlen(src);
    memset(dst, ' ', cap);
    memcpy(dst, src, n < cap ? n : cap);
}

bool storage_app_inquiry(uint8_t vendor_id[8], uint8_t product_id[16], uint8_t product_rev[4])
{
    if (!s_open || s_app.vendor_id == NULL || s_app.product_id == NULL || s_app.product_rev == NULL) {
        return false;
    }
    copy_field(vendor_id, 8, s_app.vendor_id);
    copy_field(product_id, 16, s_app.product_id);
    copy_field(product_rev, 4, s_app.product_rev);
    return true;
}

esp_err_t storage_app_open_medium(const tinyusb_msc_app_medium_t *app, const storage_medium_t **medium)
{
    ESP_RETURN_ON_FALSE(medium != NULL, ESP_ERR_INVALID_ARG, TAG, "Storage API pointer can't be NULL");
    ESP_RETURN_ON_FALSE(app != NULL, ESP_ERR_INVALID_ARG, TAG, "Application medium can't be NULL");
    ESP_RETURN_ON_FALSE(app->read != NULL && app->write != NULL, ESP_ERR_INVALID_ARG, TAG,
                        "Application medium needs read and write callbacks");
    ESP_RETURN_ON_FALSE(app->sector_size != 0, ESP_ERR_INVALID_ARG, TAG,
                        "Application medium sector size can't be 0");
    ESP_RETURN_ON_FALSE(!s_open, ESP_ERR_INVALID_STATE, TAG, "An application medium is already open");

    s_app = *app;
    s_open = true;
    *medium = &app_storage_medium;
    return ESP_OK;
}
