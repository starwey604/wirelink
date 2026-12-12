/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WL_USB_CTRL_BACKEND_H
#define WL_USB_CTRL_BACKEND_H
#include "wirelink/usb_ctrl.h"

wl_err_t wl_usb_ctrl_discover(const wl_usb_ctrl_config_t *, wl_usb_ctrl_io_t *, uint8_t *);

#endif
