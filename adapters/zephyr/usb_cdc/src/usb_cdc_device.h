/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WL_ZEPHYR_USB_CDC_DEVICE_H_
#define WL_ZEPHYR_USB_CDC_DEVICE_H_
#include "wirelink/zephyr/usb_cdc.h"

wl_err_t wl_zephyr_usb_cdc_device_enable(wl_zephyr_usb_cdc_t *adapter);
wl_err_t wl_zephyr_usb_cdc_device_disable(void);
#endif
