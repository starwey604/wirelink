/* SPDX-License-Identifier: Apache-2.0 */
#include "bridge.h"
#include <wirelink/zephyr.h>

WL_ZEPHYR_TRANSPORT_DT_DEFINE(wl_link, DT_NODELABEL(wl_link));
static struct bridge bridge;

int main(void) {
  int err = bridge_init(&bridge, DEVICE_DT_GET(DT_ALIAS(fdcan_bus)));
  if (err != 0) {
    printk("CAN init: %d\n", err);
    return 1;
  }
  err = device_bind(&bridge.device, wl_zephyr_transport_dt(wl_link));
  if (err != WL_OK) {
    printk("USB bind: %d\n", err);
    return 1;
  }

  wl_clock_t clock = wl_zephyr_clock();
  do {
    bridge_pump_rx(&bridge);
    err = wl_node_poll(&bridge.device.node, clock, 50);
  } while (err == WL_OK || err == WL_ERR_WOULD_BLOCK || wl_err_is_recoverable_frame(err) ||
           (IS_ENABLED(CONFIG_WIRELINK_ZEPHYR_USB_CDC) && err == WL_ERR_IO));

  printk("USB poll: %d\n", err);
  (void)wl_zephyr_node_close(&bridge.device.node, UINT32_MAX);
  return 1;
}
