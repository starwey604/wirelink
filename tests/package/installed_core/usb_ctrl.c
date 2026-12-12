/* SPDX-License-Identifier: Apache-2.0 */
#include <wirelink/usb_ctrl.h>
#include <assert.h>

static int disconnected(void *user, uint8_t type, uint8_t request, uint16_t value,
                        uint16_t index, uint8_t *data, uint16_t length, uint32_t timeout) {
  assert(!user && type == 0xc1 && request == 0x50 && !value && index == 1);
  assert(data && length == 12 && timeout);
  return WL_USB_CTRL_DISCONNECTED;
}

int main(void) {
  wl_usb_ctrl_t *adapter;
  wl_usb_ctrl_io_t io = {.control = disconnected};
  wl_usb_ctrl_config_t cfg = {.io = &io, .interface_number = 1};
  assert(wl_usb_ctrl_open(&adapter, &cfg) == WL_ERR_IO && !adapter);
  return 0;
}
