/* SPDX-License-Identifier: Apache-2.0 */
#include "backend.h"
#include "discovery.h"
#include <stdlib.h>
#include <string.h>

typedef struct {
  libusb_context *context;
  libusb_device_handle *handle;
  int claimed;
} backend_t;

static int control(void *user, uint8_t type, uint8_t request, uint16_t value, uint16_t index,
                   uint8_t *data, uint16_t length, uint32_t timeout) {
  backend_t *b = user;
  int n = libusb_control_transfer(b->handle, type, request, value, index, data, length, timeout);
  switch (n) {
    case LIBUSB_ERROR_PIPE: return WL_USB_CTRL_STALL;
    case LIBUSB_ERROR_TIMEOUT: return WL_USB_CTRL_TIMEOUT;
    case LIBUSB_ERROR_NO_DEVICE: return WL_USB_CTRL_DISCONNECTED;
    default: return n < 0 ? WL_USB_CTRL_IO_ERROR : n;
  }
}

static void release(void *user) {
  backend_t *b = user;
  if (b->claimed >= 0) libusb_release_interface(b->handle, b->claimed);
  if (b->handle) libusb_close(b->handle);
  libusb_exit(b->context);
  free(b);
}

static wl_err_t select_device(backend_t *b, const wl_usb_ctrl_config_t *cfg,
                              libusb_device **list, uint8_t *number) {
  const char *serial = cfg->serial_number;
  for (; *list; ++list) {
    struct libusb_device_descriptor d;
    if (libusb_get_device_descriptor(*list, &d) < 0 ||
        (cfg->vid && cfg->vid != d.idVendor) || (cfg->pid && cfg->pid != d.idProduct) ||
        (serial && *serial && !d.iSerialNumber)) continue;
    struct libusb_config_descriptor *active;
    if (libusb_get_active_config_descriptor(*list, &active) < 0) continue;
    uint8_t candidate = 0;
    wl_err_t match = wl_usb_ctrl_scan(active, cfg->interface_number, b->handle != NULL, &candidate);
    libusb_free_config_descriptor(active);
    if (match == WL_ERR_NOT_FOUND) continue;

    libusb_device_handle *handle;
    if (libusb_open(*list, &handle) < 0) return WL_ERR_IO;
    if (serial && *serial) {
      unsigned char value[256];
      int n = libusb_get_string_descriptor_ascii(handle, d.iSerialNumber, value, sizeof(value));
      if (n < 0 || (size_t)n != strlen(serial) || memcmp(value, serial, (size_t)n)) {
        libusb_close(handle);
        if (n < 0) return WL_ERR_IO;
        continue;
      }
    }
    if (match != WL_OK) {
      libusb_close(handle);
      return WL_ERR_BUSY;
    }
    b->handle = handle;
    *number = candidate;
  }
  if (!b->handle) return WL_ERR_NOT_FOUND;
  if (libusb_claim_interface(b->handle, *number) < 0) return WL_ERR_IO;
  b->claimed = *number;
  return WL_OK;
}

wl_err_t wl_usb_ctrl_discover(const wl_usb_ctrl_config_t *cfg, wl_usb_ctrl_io_t *io,
                              uint8_t *number) {
  backend_t *b = calloc(1, sizeof(*b));
  if (!b) return WL_ERR_NO_MEM;
  b->claimed = -1;
  if (libusb_init(&b->context) < 0) {
    free(b);
    return WL_ERR_IO;
  }
  libusb_device **list;
  wl_err_t err = WL_ERR_IO;
  if (libusb_get_device_list(b->context, &list) >= 0) {
    err = select_device(b, cfg, list, number);
    libusb_free_device_list(list, 1);
  }
  if (err != WL_OK) release(b);
  else *io = (wl_usb_ctrl_io_t){b, control, release};
  return err;
}
