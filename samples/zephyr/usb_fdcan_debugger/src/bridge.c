/* SPDX-License-Identifier: Apache-2.0 */
#include "bridge.h"
#include <errno.h>
#include <string.h>

_Static_assert(FRAME_BATCH_MAX_ENCODED_SIZE <= 2048U, "FrameBatch exceeds SDK limit");

int bridge_init(struct bridge *bridge, const struct device *can) {
  if (!device_is_ready(can)) {
    return -ENODEV;
  }
  bridge->can = can;
  bridge->filters[0] = bridge->filters[1] = -1;
  k_msgq_init(&bridge->rx, bridge->rx_storage, sizeof(struct captured_frame),
              sizeof(bridge->rx_storage) / sizeof(struct captured_frame));
#ifdef CONFIG_CAN_FD_MODE
  const struct can_driver_config *defaults = can->config;
  bridge->bitrate_data = defaults->bitrate_data;
#endif
  return 0;
}

static void can_rx_callback(const struct device *can, struct can_frame *frame, void *user) {
  (void)can;
  struct bridge *bridge = user;
  struct captured_frame item = {.frame = *frame, .timestamp_us = k_uptime_get_32() * 1000U};
  if (k_msgq_put(&bridge->rx, &item, K_NO_WAIT) == 0) {
    atomic_inc(&bridge->rx_frames);
  } else {
    atomic_inc(&bridge->rx_dropped);
  }
  wl_node_tx_ready(&bridge->device.node);
}

void bridge_pump_rx(struct bridge *bridge) {
  if (wl_node_session_state(&bridge->device.node) != WL_SESSION_ACTIVE) {
    return;
  }
  frame_batch_t batch = {.sequence = bridge->sequence};
  struct captured_frame item;
  while (batch.frames_count < ARRAY_SIZE(batch.frames) &&
         k_msgq_get(&bridge->rx, &item, K_NO_WAIT) == 0) {
    can_frame_t *out = &batch.frames[batch.frames_count++];
    const uint8_t flags = item.frame.flags;
    out->id = item.frame.id;
    out->timestamp_us = item.timestamp_us;
    out->flags = ((flags & CAN_FRAME_IDE) ? CAN_FLAG_EXT : 0) |
                 ((flags & CAN_FRAME_FDF) ? CAN_FLAG_FD : 0) |
                 ((flags & CAN_FRAME_BRS) ? CAN_FLAG_BRS : 0) |
                 ((flags & CAN_FRAME_RTR) ? CAN_FLAG_RTR : 0);
    size_t len = can_dlc_to_bytes(item.frame.dlc);
    out->data.length = (flags & CAN_FRAME_FDF) ? len : MIN(len, CAN_MAX_DLC);
    /* RTR carries a requested length but has no payload bytes. */
    if (!(flags & CAN_FRAME_RTR)) {
      memcpy(out->data.data, item.frame.data, out->data.length);
    }
  }
  if (batch.frames_count && device_send_frame_batch(&bridge->device, &batch) == WL_OK) {
    ++bridge->sequence;
  }
}

static int stop_capture(struct bridge *bridge) {
  for (size_t i = 0; i < ARRAY_SIZE(bridge->filters); ++i) {
    if (bridge->filters[i] >= 0) {
      can_remove_rx_filter(bridge->can, bridge->filters[i]);
      bridge->filters[i] = -1;
    }
  }
  int err = bridge->started ? can_stop(bridge->can) : 0;
  k_msgq_purge(&bridge->rx);
  if (err != 0 && err != -EALREADY) {
    return err;
  }
  bridge->started = false;
  return 0;
}

static int read_status(struct bridge *bridge, bus_status_t *out) {
  enum can_state state;
  int err = can_get_state(bridge->can, &state, NULL);
  if (err == 0) {
    *out = (bus_status_t){
      .started = bridge->started, .fd = bridge->started && bridge->fd,
      .bitrate = bridge->started ? bridge->bitrate : 0,
      .bitrate_data = bridge->started && bridge->fd ? bridge->bitrate_data : 0,
      .rx_frames = (uint32_t)atomic_get(&bridge->rx_frames), .tx_frames = bridge->tx_frames,
      .rx_dropped = (uint32_t)atomic_get(&bridge->rx_dropped), .bus_state = (uint8_t)state
    };
  }
  return err;
}

int32_t device_on_configure_bus(device_node_t *self, const bus_config_t *req, bus_status_t *resp) {
  struct bridge *bridge = CONTAINER_OF(self, struct bridge, device);
  if (req->bitrate == 0U) {
    return -EINVAL;
  }
  if (req->fd && !IS_ENABLED(CONFIG_CAN_FD_MODE)) {
    return -ENOTSUP;
  }
  int err = stop_capture(bridge);
  if (err != 0) {
    return err;
  }
  can_mode_t mode = CAN_MODE_NORMAL | (req->fd ? CAN_MODE_FD : 0) |
                    (req->loopback ? CAN_MODE_LOOPBACK : 0);
  err = can_set_mode(bridge->can, mode);
  if (err == 0) {
    err = can_set_bitrate(bridge->can, req->bitrate);
  }
#ifdef CONFIG_CAN_FD_MODE
  if (err == 0 && req->fd && req->bitrate_data != 0U) {
    err = can_set_bitrate_data(bridge->can, req->bitrate_data);
    if (err == 0) {
      bridge->bitrate_data = req->bitrate_data;
    }
  }
#endif
  if (err == 0) {
    err = can_start(bridge->can);
  }
  if (err != 0) {
    return err;
  }

  bridge->started = true;
  bridge->bitrate = req->bitrate;
  bridge->fd = req->fd;
  for (size_t i = 0; i < ARRAY_SIZE(bridge->filters); ++i) {
    const struct can_filter filter = {.flags = i == 0 ? 0 : CAN_FILTER_IDE};
    int id = can_add_rx_filter(bridge->can, can_rx_callback, bridge, &filter);
    if (id < 0) {
      err = id;
      break;
    }
    bridge->filters[i] = id;
  }
  if (err == 0) {
    err = read_status(bridge, resp);
  }
  if (err != 0) {
    int stopped = stop_capture(bridge);
    return stopped ? stopped : err;
  }
  return 0;
}

int32_t device_on_get_status(device_node_t *self, const empty_t *req, status_snapshot_t *resp) {
  (void)req;
  return read_status(CONTAINER_OF(self, struct bridge, device), &resp->status);
}

static int send_one(struct bridge *bridge, const can_frame_t *in) {
  bool ext = (in->flags & CAN_FLAG_EXT) != 0;
  bool fd = (in->flags & CAN_FLAG_FD) != 0;
  bool brs = (in->flags & CAN_FLAG_BRS) != 0;
  bool rtr = (in->flags & CAN_FLAG_RTR) != 0;
  if ((in->flags & ~(CAN_FLAG_EXT | CAN_FLAG_FD | CAN_FLAG_BRS | CAN_FLAG_RTR)) ||
      in->id > (ext ? CAN_EXT_ID_MASK : CAN_STD_ID_MASK) ||
      (fd && (!bridge->fd || rtr)) || (brs && !fd) ||
      in->data.length > (fd ? 64U : 8U)) {
    return -EINVAL;
  }
  struct can_frame frame = {
    .id = in->id, .dlc = can_bytes_to_dlc(in->data.length),
    .flags = (ext ? CAN_FRAME_IDE : 0) | (fd ? CAN_FRAME_FDF : 0) |
             (brs ? CAN_FRAME_BRS : 0) | (rtr ? CAN_FRAME_RTR : 0)
  };
  if (!rtr) {
    memcpy(frame.data, in->data.data, in->data.length);
  }
  return can_send(bridge->can, &frame, K_MSEC(10), NULL, NULL);
}

int32_t device_on_send_frames(device_node_t *self, const send_frames_request_t *req,
                              send_frames_result_t *resp) {
  struct bridge *bridge = CONTAINER_OF(self, struct bridge, device);
  if (!bridge->started || bridge->filters[1] < 0) {
    return -ENETDOWN;
  }
  for (size_t i = 0; i < req->batch.frames_count; ++i) {
    if (send_one(bridge, &req->batch.frames[i]) == 0) {
      ++resp->sent;
      ++bridge->tx_frames;
    } else {
      ++resp->failed;
    }
  }
  return 0;
}

void on_host_disconnected(device_node_t *self, uint32_t peer, wl_session_close_reason_t reason) {
  (void)peer;
  (void)reason;
  int err = stop_capture(CONTAINER_OF(self, struct bridge, device));
  if (err != 0) {
    printk("CAN stop: %d\n", err);
  }
}
