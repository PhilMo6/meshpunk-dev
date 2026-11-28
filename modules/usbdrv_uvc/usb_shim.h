#pragma once

// Minimal USB descriptor definitions for DRIVER MODULE builds (no IDF
// headers available). Wire-format packed structs with IDF's
// usb/usb_types_ch9.h names. Descriptor layout is fixed by the USB 2.0 spec.

#include <stdint.h>

typedef struct __attribute__((packed)) {
    uint8_t bLength;
    uint8_t bDescriptorType;
} usb_standard_desc_t;

typedef struct __attribute__((packed)) {
    uint8_t  bLength;
    uint8_t  bDescriptorType;
    uint16_t bcdUSB;
    uint8_t  bDeviceClass;
    uint8_t  bDeviceSubClass;
    uint8_t  bDeviceProtocol;
    uint8_t  bMaxPacketSize0;
    uint16_t idVendor;
    uint16_t idProduct;
    uint16_t bcdDevice;
    uint8_t  iManufacturer;
    uint8_t  iProduct;
    uint8_t  iSerialNumber;
    uint8_t  bNumConfigurations;
} usb_device_desc_t;

typedef struct __attribute__((packed)) {
    uint8_t  bLength;
    uint8_t  bDescriptorType;
    uint16_t wTotalLength;
    uint8_t  bNumInterfaces;
    uint8_t  bConfigurationValue;
    uint8_t  iConfiguration;
    uint8_t  bmAttributes;
    uint8_t  bMaxPower;
} usb_config_desc_t;

typedef struct __attribute__((packed)) {
    uint8_t bLength;
    uint8_t bDescriptorType;
    uint8_t bInterfaceNumber;
    uint8_t bAlternateSetting;
    uint8_t bNumEndpoints;
    uint8_t bInterfaceClass;
    uint8_t bInterfaceSubClass;
    uint8_t bInterfaceProtocol;
    uint8_t iInterface;
} usb_intf_desc_t;

typedef struct __attribute__((packed)) {
    uint8_t  bLength;
    uint8_t  bDescriptorType;
    uint8_t  bEndpointAddress;
    uint8_t  bmAttributes;
    uint16_t wMaxPacketSize;
    uint8_t  bInterval;
} usb_ep_desc_t;

#define USB_B_DESCRIPTOR_TYPE_INTERFACE 4
#define USB_B_DESCRIPTOR_TYPE_ENDPOINT  5

#define USB_CLASS_VIDEO 0x0E

#define USB_TRANSFER_TYPE_ISOC 1
#define USB_TRANSFER_TYPE_BULK 2

#define USB_EP_DESC_GET_XFERTYPE(e) ((e)->bmAttributes & 0x03)
#define USB_EP_DESC_GET_EP_DIR(e)   (((e)->bEndpointAddress & 0x80) ? 1 : 0)
#define USB_EP_DESC_GET_MPS(e)      ((e)->wMaxPacketSize & 0x7FF)
// Additional transactions a microframe of a high-speed isochronous endpoint.
#define USB_EP_DESC_GET_MULT(e)     (((e)->wMaxPacketSize >> 11) & 0x03)

// Walk to the next descriptor within the config blob — same call shape as
// IDF's usb_parse_next_descriptor (start with d = (usb_standard_desc_t*)cfg
// and offset = 0; NULL at the end). A descriptor is returned only when all
// of its bLength bytes lie inside wTotalLength: one cut short ends the walk.
static inline const usb_standard_desc_t*
usb_parse_next_descriptor(const usb_standard_desc_t* cur,
                          uint16_t wTotalLength, int* offset) {
    if (!cur || cur->bLength < 2) return 0;
    const int next = *offset + cur->bLength;
    if (next + 2 > (int)wTotalLength) return 0;
    const usb_standard_desc_t* d =
        (const usb_standard_desc_t*)((const uint8_t*)cur + cur->bLength);
    if (d->bLength < 2 || next + d->bLength > (int)wTotalLength) return 0;
    *offset = next;
    return d;
}
