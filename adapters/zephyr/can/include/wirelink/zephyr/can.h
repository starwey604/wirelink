/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WIRELINK_ZEPHYR_CAN_H_
#define WIRELINK_ZEPHYR_CAN_H_

#include <zephyr/drivers/can.h>
#include <zephyr/kernel.h>
#include "wirelink/transport.h"
#include "wirelink/zephyr/detail/callback_storage.h"
#include "wirelink/wire.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WL_ZEPHYR_CAN_MAX_FILTERS 16U
enum { WL_ZEPHYR_CAN_ID_STD, WL_ZEPHYR_CAN_ID_EXT };

typedef struct {
  uint16_t route_id;
  uint8_t kind; /* WL_WIRE_* */
  uint8_t dst_node, src_node; /* Ignored in standard IDs; decoded as zero. */
} wl_zephyr_can_id_t;

wl_err_t wl_zephyr_can_id_encode(uint8_t mode, const wl_zephyr_can_id_t *fields, uint32_t *id);
wl_err_t wl_zephyr_can_id_decode(uint8_t mode, uint32_t id, wl_zephyr_can_id_t *fields);

typedef struct {
  const struct device *can;
  uint32_t bitrate, bitrate_data; /* Zero keeps the controller setting. */
  uint8_t id_mode, local_id, peer_id;
  bool fd, brs;
  bool shared_bus; /* Application owns mode, timing, start and stop. */
  bool force_fallback_filter;
} wl_zephyr_can_config_t;

typedef struct wl_zephyr_can {
  wl_transport_t transport;
  struct wl_zephyr_cb_node binding;
  const wl_rx_route_t *rx_routes;
  uint16_t rx_route_count;
  wl_zephyr_can_config_t config;
  wl_packet_port_t *port;
  size_t rx_frame_max;
  wl_packet_token_t tx_token;
  struct can_state_change_callback state_cb;
  struct k_sem wake;
  atomic_t flags, rx_drops;
  wl_zephyr_inflight_t inflight;
  int filter_ids[WL_ZEPHYR_CAN_MAX_FILTERS];
  uint8_t filter_count, exact_filters;
  bool fallback_filter, started_controller;
  bool retry_tx, session;
  uint32_t service_ms;
} wl_zephyr_can_t;

/* Configure before binding. Keep adapter and node alive through quiescent close. */
wl_transport_t *wl_zephyr_can_transport(wl_zephyr_can_t *adapter,
                                        const wl_zephyr_can_config_t *config);

#ifdef __cplusplus
}
#endif
#endif
