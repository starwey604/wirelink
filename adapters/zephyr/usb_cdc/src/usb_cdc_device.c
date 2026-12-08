/* SPDX-License-Identifier: Apache-2.0 */
#include "usb_cdc_device.h"

#include <errno.h>
#include <zephyr/devicetree.h>
#include <zephyr/device.h>
#include <zephyr/usb/usbd.h>

#define WL_USB_DT_NODE DT_COMPAT_GET_ANY_STATUS_OKAY(wirelink_usb_cdc)
#define WL_USB_UDC COND_CODE_1(DT_NODE_HAS_PROP(WL_USB_DT_NODE, udc), \
    (DT_PHANDLE(WL_USB_DT_NODE, udc)), (DT_NODELABEL(zephyr_udc0)))
USBD_DEVICE_DEFINE(wl_usbd_cdc, DEVICE_DT_GET(WL_USB_UDC),
                   DT_PROP(WL_USB_DT_NODE, vid), DT_PROP(WL_USB_DT_NODE, pid));
USBD_DESC_LANG_DEFINE(language);
USBD_DESC_MANUFACTURER_DEFINE(manufacturer, DT_PROP(WL_USB_DT_NODE, manufacturer));
USBD_DESC_PRODUCT_DEFINE(product, DT_PROP(WL_USB_DT_NODE, product));
#if defined(CONFIG_HWINFO)
USBD_DESC_SERIAL_NUMBER_DEFINE(serial);
#endif
USBD_CONFIGURATION_DEFINE(full_speed, 0, DT_PROP(WL_USB_DT_NODE, max_power), NULL);
USBD_CONFIGURATION_DEFINE(high_speed, 0, DT_PROP(WL_USB_DT_NODE, max_power), NULL);

static K_MUTEX_DEFINE(device_lock);
static bool configured, initialized, enabled, vbus_present;
static wl_zephyr_usb_cdc_t *active;

#define WL_CDC_UART DT_PHANDLE(WL_USB_DT_NODE, uart)
BUILD_ASSERT(DT_NODE_HAS_COMPAT(WL_CDC_UART, zephyr_cdc_acm_uart), "Expected a CDC-ACM UART");
#define DT_DRV_COMPAT zephyr_cdc_acm_uart
#define WL_CDC_CLASS(n) IF_ENABLED(DT_SAME_NODE(WL_CDC_UART, DT_DRV_INST(n)), ("cdc_acm_" #n))
static const char class_name[] = DT_INST_FOREACH_STATUS_OKAY(WL_CDC_CLASS);

static wl_err_t connection_result(int err) {
  return err == 0 || err == -EALREADY ? WL_OK : WL_ERR_IO;
}

static wl_err_t set_enabled(struct usbd_context *ctx, bool on) {
  if (enabled == on) return WL_OK;
  wl_err_t result = connection_result(on ? usbd_enable(ctx) : usbd_disable(ctx));
  if (result == WL_OK) enabled = on;
  return result;
}

static void usb_message(struct usbd_context *ctx, const struct usbd_msg *msg) {
  k_mutex_lock(&device_lock, K_FOREVER);
  switch (msg->type) {
  case USBD_MSG_VBUS_READY:
    vbus_present = true;
    if (active && usbd_can_detect_vbus(ctx)) (void)set_enabled(ctx, true);
    break;
  case USBD_MSG_VBUS_REMOVED:
    vbus_present = false;
    if (active && usbd_can_detect_vbus(ctx)) (void)set_enabled(ctx, false);
    wl_zephyr_usb_cdc_notify_link_loss(active);
    break;
  case USBD_MSG_RESET:
  case USBD_MSG_SUSPEND:
    wl_zephyr_usb_cdc_notify_link_loss(active);
    break;
  case USBD_MSG_CDC_ACM_CONTROL_LINE_STATE:
    if (active && msg->dev == active->config.uart) wl_zephyr_usb_cdc_notify_line_state(active);
    break;
  default:
    break;
  }
  k_mutex_unlock(&device_lock);
}

static int add_configuration(enum usbd_speed speed, struct usbd_config_node *config) {
  int err = usbd_add_configuration(&wl_usbd_cdc, speed, config);
  if (err != 0) return err;
  err = usbd_register_class(&wl_usbd_cdc, class_name, speed, 1);
  if (err != 0) return err;
  return usbd_device_set_code_triple(&wl_usbd_cdc, speed, USB_BCC_MISCELLANEOUS, 0x02, 0x01);
}

static int setup(void) {
  struct usbd_desc_node *const descriptors[] = {
    &language, &manufacturer, &product,
#if defined(CONFIG_HWINFO)
    &serial,
#endif
  };
  for (size_t i = 0; i < ARRAY_SIZE(descriptors); ++i) {
    int err = usbd_add_descriptor(&wl_usbd_cdc, descriptors[i]);
    if (err != 0 && err != -EALREADY) return err;
  }
  if (USBD_SUPPORTS_HIGH_SPEED && usbd_caps_speed(&wl_usbd_cdc) == USBD_SPEED_HS) {
    int err = add_configuration(USBD_SPEED_HS, &high_speed);
    if (err != 0) return err;
  }
  int err = add_configuration(USBD_SPEED_FS, &full_speed);
  if (err == 0) err = usbd_msg_register_cb(&wl_usbd_cdc, usb_message);
  return err;
}

wl_err_t wl_zephyr_usb_cdc_device_enable(wl_zephyr_usb_cdc_t *adapter) {
  if (adapter->config.uart != DEVICE_DT_GET(WL_CDC_UART)) return WL_ERR_INVALID_ARG;
  k_mutex_lock(&device_lock, K_FOREVER);
  if (active) {
    k_mutex_unlock(&device_lock);
    return WL_ERR_BUSY;
  }
  if (!initialized) {
    /* The controller can fail initialization after the descriptors and class
     * are registered. Retry the controller, not the class registration. */
    if (!configured) configured = setup() == 0;
    if (!configured || usbd_init(&wl_usbd_cdc) != 0) {
      k_mutex_unlock(&device_lock);
      return WL_ERR_IO;
    }
    initialized = true;
  }

  wl_err_t result = WL_OK;
  if (!usbd_can_detect_vbus(&wl_usbd_cdc) || vbus_present)
    result = set_enabled(&wl_usbd_cdc, true);
  if (result == WL_OK) active = adapter;
  k_mutex_unlock(&device_lock);
  return result;
}

wl_err_t wl_zephyr_usb_cdc_device_disable(void) {
  k_mutex_lock(&device_lock, K_FOREVER);
  active = NULL;
  wl_err_t result = set_enabled(&wl_usbd_cdc, false);
  k_mutex_unlock(&device_lock);
  return result;
}
