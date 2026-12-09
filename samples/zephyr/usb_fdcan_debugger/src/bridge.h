/* SPDX-License-Identifier: Apache-2.0 */
#ifndef USB_FDCAN_DEBUGGER_BRIDGE_H
#define USB_FDCAN_DEBUGGER_BRIDGE_H

#include <zephyr/drivers/can.h>
#include <zephyr/kernel.h>

/* WLC and the CAN driver both use the tag can_frame. Rename only WLC's tag,
 * as in the generated library build; can_frame_t remains the wire type. */
#define can_frame debugger_can_frame
#include "fdcan_debugger.h"
#undef can_frame

struct captured_frame {
  struct can_frame frame;
  uint32_t timestamp_us;
};

struct bridge {
  device_node_t device;
  const struct device *can;
  struct k_msgq rx;
  char rx_storage[32 * sizeof(struct captured_frame)];
  atomic_t rx_frames;
  atomic_t rx_dropped;
  uint32_t tx_frames;
  uint32_t sequence;
  uint32_t bitrate;
  uint32_t bitrate_data;
  bool fd;
  bool started;
  int filters[2];
};

/* Initialize once, with zero-initialized, lifetime-long storage. */
int bridge_init(struct bridge *bridge, const struct device *can);
void bridge_pump_rx(struct bridge *bridge);

#endif
