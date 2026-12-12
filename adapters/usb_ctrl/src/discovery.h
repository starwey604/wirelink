/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WL_USB_CTRL_DISCOVERY_H
#define WL_USB_CTRL_DISCOVERY_H
#include <libusb.h>
#include <stdbool.h>
#include "wirelink/types.h"

/* Only active configurations are eligible. Reject ambiguity within a
 * device and across devices that pass the caller's identity filters. */
static inline wl_err_t wl_usb_ctrl_scan(const struct libusb_config_descriptor *active,
                                        int wanted, bool previous, uint8_t *number) {
  wl_err_t result = WL_ERR_NOT_FOUND;
  for (unsigned i = 0; i < active->bNumInterfaces; ++i) {
    const struct libusb_interface *iface = &active->interface[i];
    for (int j = 0; j < iface->num_altsetting; ++j) {
      const struct libusb_interface_descriptor *a = &iface->altsetting[j];
      if ((wanted >= 0 && a->bInterfaceNumber != wanted) || a->bInterfaceClass != 0xff ||
          a->bInterfaceSubClass != 0x57 || a->bInterfaceProtocol != 0x43 ||
          a->bAlternateSetting || a->bNumEndpoints) continue;
      if (previous || result == WL_OK) return WL_ERR_BUSY;
      *number = a->bInterfaceNumber;
      result = WL_OK;
    }
  }
  return result;
}
#endif
