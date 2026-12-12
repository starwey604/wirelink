/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WIRELINK_ZEPHYR_USB_CTRL_H
#define WIRELINK_ZEPHYR_USB_CTRL_H
#include <zephyr/kernel.h>
#include "wirelink/transport.h"

#ifdef __cplusplus
extern "C" {
#endif
#define WL_ZEPHYR_USB_CTRL_CLASS_NAME "wirelink_ctrl_0"

typedef struct {
  uint16_t max_frame_size; /* Zero selects 256. */
  bool auto_enable;
} wl_zephyr_usb_ctrl_config_t;

typedef struct {
  wl_transport_t transport;
  struct k_sem wake;
  wl_zephyr_usb_ctrl_config_t config;
  bool session;
} wl_zephyr_usb_ctrl_t;

/* One active binding. The application registers the class in composite mode. */
wl_transport_t *wl_zephyr_usb_ctrl_transport(wl_zephyr_usb_ctrl_t *,
                                            const wl_zephyr_usb_ctrl_config_t *);
#ifdef CONFIG_WIRELINK_ZEPHYR_USB_CTRL_DEVICE
wl_err_t wl_zephyr_usb_ctrl_device_enable(void);
wl_err_t wl_zephyr_usb_ctrl_device_disable(void);
#endif
#ifdef __cplusplus
}
#endif
#endif
