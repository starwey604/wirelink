/* SPDX-License-Identifier: Apache-2.0 */
#include <errno.h>
#include <zephyr/drivers/usb/udc.h>
#include <zephyr/usb/usbd.h>
#include <zephyr/ztest.h>
#include <wirelink/zephyr.h>
#include <string.h>

WL_ZEPHYR_TRANSPORT_DT_DEFINE(ctrl, DT_NODELABEL(wl_usb));
BUILD_ASSERT(IS_ENABLED(CONFIG_WIRELINK_ZEPHYR_USB_CTRL_DEVICE) !=
             DT_PROP(DT_NODELABEL(wl_usb), composite_device));

static bool allocation_failure;
struct net_buf *__real_usbd_ep_ctrl_data_in_alloc(const struct usbd_context *, size_t);
struct net_buf *__wrap_usbd_ep_ctrl_data_in_alloc(const struct usbd_context *ctx, size_t size) {
  return allocation_failure ? NULL : __real_usbd_ep_ctrl_data_in_alloc(ctx, size);
}

int __wrap_udc_ep_enqueue(const struct device *dev, struct net_buf *buf) {
  ARG_UNUSED(dev);
  ARG_UNUSED(buf);
  return 0;
}

static struct usbd_class_data *find_class(void) {
  STRUCT_SECTION_FOREACH_ALTERNATE(usbd_class_fs, usbd_class_node, entry) {
    if (!strcmp(entry->c_data->name, WL_ZEPHYR_USB_CTRL_CLASS_NAME)) return entry->c_data;
  }
  return NULL;
}

ZTEST(usb_ctrl, test_control_callbacks) {
  static struct usb_device_descriptor desc = {.bMaxPacketSize0 = 64};
  static struct usbd_context ctx = {.fs_desc = &desc, .dev = DEVICE_DT_GET(DT_NODELABEL(zephyr_udc0))};
  struct usbd_class_data *c = find_class();
  zassert_not_null(c);
#ifdef CONFIG_WIRELINK_ZEPHYR_USB_CTRL_DEVICE
  /* Exercise registration with the virtual UDC before driving callbacks. */
  zassert_ok(wl_zephyr_usb_ctrl_device_enable());
  zassert_not_null(c->uds_ctx);
  zassert_ok(wl_zephyr_usb_ctrl_device_disable());
#endif
  struct usbd_context *saved = c->uds_ctx;
  c->uds_ctx = &ctx;
  ctx.status.speed = USBD_SPEED_FS;
  const void *const *headers = c->api->get_desc(c, USBD_SPEED_FS);
  struct usb_if_descriptor *iface = (void *)headers[0];
  zassert_is_null(headers[1]);
  zassert_equal(iface->bInterfaceClass, 0xff);
  zassert_equal(iface->bInterfaceSubClass, 0x57);
  zassert_equal(iface->bInterfaceProtocol, 0x43);
  zassert_equal(iface->bNumEndpoints, 0);
  zassert_equal(iface->bAlternateSetting, 0);
  iface->bInterfaceNumber = 1;
  static wl_node_t node;
  static wl_packet_rx_meta_t meta[2];
  static uint8_t storage[2][257];
  wl_node_layout_t layout = {.rx_meta = meta, .rx_storage = storage[0],
    .rx_storage_size = sizeof(storage), .rx_wire_max = 256, .tx_wire_max = 256};
  ctrl.config.auto_enable = false;
  zassert_ok(wl_node_bind_transport(&node, &layout, wl_zephyr_transport_dt(ctrl)));
  zassert_ok(c->api->init(c));
  c->api->enable(c);
  struct usb_setup_packet *r = &ctx.ch9_data.setup;
  *r = (struct usb_setup_packet){.bmRequestType = 0xc1, .bRequest = 0x52,
                                 .wIndex = 1, .wLength = 256};
  static uint8_t frame[256] = {0x57, 0, 1, 0};
  const size_t lengths[] = {0, 63, 64, 65, 127, 128, 192, 255, 256};
  for (unsigned i = 0; i < ARRAY_SIZE(lengths); ++i) {
    size_t n = lengths[i];
    wl_packet_token_t token;
    if (n) {
      zassert_ok(wl_packet_tx_submit(&node.port, frame, n, &token));
      allocation_failure = true;
      zassert_is_null(c->api->control_to_host(c, r));
      allocation_failure = false;
      zassert_false(wl_packet_tx_ready(&node.port));
    }
    struct net_buf *buf = c->api->control_to_host(c, r);
    zassert_not_null(buf);
    zassert_equal(buf->len, n);
    zassert_mem_equal(buf->data, frame, n);
    zassert_false(udc_get_buf_info(buf)->zlp);
    zassert_ok(usbd_ep_ctrl_enqueue(&ctx, buf));
    zassert_equal(!!udc_get_buf_info(buf)->zlp, n && n < 256 && !(n % 64));
    if (n) zassert_equal(wl_packet_tx_take(&node.port, &token), WL_PACKET_CONSUMED | WL_PACKET_DRAINED);
    net_buf_unref(buf);
  }
  r->wLength = 0;
  errno = 0;
  zassert_is_null(c->api->control_to_host(c, r));
  zassert_equal(errno, -EINVAL);
  errno = 0;
  r->wLength = 256;
  r->bmRequestType = 0x41;
  r->bRequest = 0x51;
  struct net_buf *out = usbd_ep_ctrl_data_in_alloc(&ctx, 256);
  zassert_not_null(out);
  net_buf_add_mem(out, frame, 256);
  zassert_ok(c->api->control_to_dev(c, r, NULL));
  zassert_false(wl_packet_rx_ready(&node.port));
  zassert_ok(c->api->control_to_dev(c, r, out));
  zassert_true(c->api->control_to_dev(c, r, out) < 0);
  net_buf_unref(out);
  c->api->suspended(c);
  c->api->resumed(c);
  zassert_ok(wl_node_step(&node, 0));
  zassert_false(wl_packet_rx_ready(&node.port));
  c->api->disable(c);
  zassert_ok(wl_node_close(&node, 1));
  c->uds_ctx = saved;
}
ZTEST_SUITE(usb_ctrl, NULL, NULL, NULL, NULL, NULL);
