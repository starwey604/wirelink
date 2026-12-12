/* SPDX-License-Identifier: Apache-2.0 */
#include "wirelink/zephyr/usb_ctrl.h"
#include "ctrl_device.h"
#include <errno.h>
#include <zephyr/usb/usbd.h>

/* Class registration outlives a node. The lock protects the port lifetime
 * and TX lease; neither USBD allocation nor device enable runs under it. */
static struct k_spinlock lock;
static wl_ctrl_device_t device = {.mtu = 256};

#define CTRL_INTERFACE { .bLength = sizeof(struct usb_if_descriptor), \
  .bDescriptorType = USB_DESC_INTERFACE, .bInterfaceClass = USB_BCC_VENDOR, \
  .bInterfaceSubClass = 0x57, .bInterfaceProtocol = 0x43, \
  .bAlternateSetting = 0, .bNumEndpoints = 0 }
static struct usb_if_descriptor fs = CTRL_INTERFACE, hs = CTRL_INTERFACE;
static const struct usb_desc_header *const fs_desc[] = {(void *)&fs, NULL};
static const struct usb_desc_header *const hs_desc[] = {(void *)&hs, NULL};

static const void *descriptors(struct usbd_class_data *c, enum usbd_speed speed) {
  ARG_UNUSED(c);
  return speed == USBD_SPEED_HS ? hs_desc : fs_desc;
}

static uint8_t number(struct usbd_class_data *c) {
  return usbd_bus_speed(usbd_class_get_ctx(c)) == USBD_SPEED_HS ?
      hs.bInterfaceNumber : fs.bInterfaceNumber;
}

static wl_ctrl_request_t request(const struct usb_setup_packet *s) {
  return (wl_ctrl_request_t){s->bmRequestType, s->bRequest, s->wValue, s->wIndex, s->wLength};
}

static int control_out(struct usbd_class_data *c, const struct usb_setup_packet *s,
                       const struct net_buf *buf) {
  uint8_t iface = number(c);
  k_spinlock_key_t key = k_spin_lock(&lock);
  int rc = wl_ctrl_out(&device, iface, request(s), buf ? buf->data : NULL, buf ? buf->len : 0);
  k_spin_unlock(&lock, key);
  return rc ? -EINVAL : 0;
}

static struct net_buf *control_in(struct usbd_class_data *c, const struct usb_setup_packet *s) {
  if (!s->wLength) {
    /* Chapter 9 skips the NULL-buffer check for no-data requests. */
    errno = -EINVAL;
    return NULL;
  }
  if (s->wLength > WL_CTRL_MAX) return NULL;
  uint8_t iface = number(c);
  struct net_buf *buf = usbd_ep_ctrl_data_in_alloc(usbd_class_get_ctx(c), s->wLength);
  if (!buf) return NULL;
  k_spinlock_key_t key = k_spin_lock(&lock);
  int n = wl_ctrl_in(&device, iface, request(s), net_buf_tail(buf), net_buf_tailroom(buf));
  k_spin_unlock(&lock, key);
  if (n < 0) {
    net_buf_unref(buf);
    return NULL;
  }
  /* USBD adds a terminating ZLP for nonempty short MPS multiples. */
  net_buf_add(buf, n);
  return buf;
}

static void enable(struct usbd_class_data *c) {
  ARG_UNUSED(c);
  K_SPINLOCK(&lock) { wl_ctrl_bus(&device, true, false); }
}
static void disable(struct usbd_class_data *c) {
  ARG_UNUSED(c);
  K_SPINLOCK(&lock) { wl_ctrl_bus(&device, false, false); }
}
static void suspend(struct usbd_class_data *c) {
  ARG_UNUSED(c);
  K_SPINLOCK(&lock) { wl_ctrl_bus(&device, device.enabled, true); }
}
static void resume(struct usbd_class_data *c) {
  ARG_UNUSED(c);
  K_SPINLOCK(&lock) { wl_ctrl_bus(&device, device.enabled, false); }
}

static int init(struct usbd_class_data *c) {
  ARG_UNUSED(c);
  return 0;
}

static const struct usbd_class_api api = {
  .init = init,
  .get_desc = descriptors, .control_to_dev = control_out, .control_to_host = control_in,
  .enable = enable, .disable = disable, .suspended = suspend, .resumed = resume,
  .shutdown = disable
};
USBD_DEFINE_CLASS(wirelink_ctrl_0, &api, NULL, NULL);

static void detach(void) {
  K_SPINLOCK(&lock) {
    wl_ctrl_reset(&device);
    device.port = NULL;
  }
}

static wl_err_t attach(wl_transport_t *t, const wl_transport_attach_t *info) {
  wl_zephyr_usb_ctrl_t *a = (wl_zephyr_usb_ctrl_t *)t;
  uint16_t mtu = a->config.max_frame_size;
  if (info->framing != WL_NODE_NATIVE) return WL_ERR_NOT_SUPPORTED;
  if (info->tx_wire_max > mtu || info->rx_wire_max > mtu) return WL_ERR_FRAME_TOO_LONG;
  a->session = info->session_role != 0;
  k_spinlock_key_t key = k_spin_lock(&lock);
  if (device.port) {
    k_spin_unlock(&lock, key);
    return WL_ERR_BUSY;
  }
  device.mtu = mtu;
  device.port = info->port;
  device.gated = device.loss = false;
  k_spin_unlock(&lock, key);
#ifdef CONFIG_WIRELINK_ZEPHYR_USB_CTRL_DEVICE
  if (a->config.auto_enable && wl_zephyr_usb_ctrl_device_enable() != WL_OK) {
    detach();
    return WL_ERR_IO;
  }
#endif
  return WL_OK;
}

static wl_err_t stop(wl_transport_t *t) {
#ifdef CONFIG_WIRELINK_ZEPHYR_USB_CTRL_DEVICE
  if (((wl_zephyr_usb_ctrl_t *)t)->config.auto_enable &&
      wl_zephyr_usb_ctrl_device_disable() != WL_OK) return WL_ERR_IO;
#else
  ARG_UNUSED(t);
#endif
  detach();
  return WL_OK;
}

static wl_packet_submit_t submit(wl_transport_t *t, const uint8_t *data, size_t n,
                                 wl_packet_token_t token) {
  ARG_UNUSED(t);
  k_spinlock_key_t key = k_spin_lock(&lock);
  wl_packet_submit_t rc = wl_ctrl_submit(&device, data, n, token);
  k_spin_unlock(&lock, key);
  return rc;
}

static void notify(wl_transport_t *t) {
  k_sem_give(&((wl_zephyr_usb_ctrl_t *)t)->wake);
}

static wl_err_t wait(wl_transport_t *t, uint32_t ms) {
  int rc = k_sem_take(&((wl_zephyr_usb_ctrl_t *)t)->wake,
                      ms == UINT32_MAX ? K_FOREVER : K_MSEC(ms));
  return rc ? WL_ERR_NO_DATA : WL_OK;
}

static int take_loss(wl_transport_t *t) {
  ARG_UNUSED(t);
  k_spinlock_key_t key = k_spin_lock(&lock);
  int loss = wl_ctrl_take_loss(&device);
  k_spin_unlock(&lock, key);
  return loss;
}

static wl_err_t service(wl_transport_t *t, uint32_t now) {
  ARG_UNUSED(now);
  K_SPINLOCK(&lock) { wl_ctrl_service(&device, ((wl_zephyr_usb_ctrl_t *)t)->session); }
  return WL_OK;
}

static wl_io_readiness_t readiness(const wl_transport_t *t, uint32_t now) {
  ARG_UNUSED(t);
  ARG_UNUSED(now);
  k_spinlock_key_t key = k_spin_lock(&lock);
  bool pending = device.gated;
  k_spin_unlock(&lock, key);
  return pending ? wl_io_readiness_at(0) : wl_io_readiness_idle();
}

static const wl_transport_ops_t ops = {
  .attach = attach, .submit = submit, .stop = stop, .service = service,
  .notify = notify, .wait = wait, .take_link_loss = take_loss, .readiness = readiness
};

wl_transport_t *wl_zephyr_usb_ctrl_transport(wl_zephyr_usb_ctrl_t *a,
                                            const wl_zephyr_usb_ctrl_config_t *config) {
  if (!a || !config) return NULL;
  a->config = *config;
  if (!a->config.max_frame_size) a->config.max_frame_size = 256;
  if (a->config.max_frame_size < WL_CTRL_MIN || a->config.max_frame_size > WL_CTRL_MAX)
    return NULL;
  k_sem_init(&a->wake, 0, 1);
  a->transport.ops = &ops;
  return &a->transport;
}
