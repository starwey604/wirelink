/* SPDX-License-Identifier: Apache-2.0 */
#include "bridge.h"
#include <errno.h>
#include <wirelink/packet_loopback.h>
#include <wirelink/zephyr/node.h>
#include <zephyr/ztest.h>

static struct bridge bridge;
static host_node_t host;
static wl_packet_loopback_t cable;
static bus_status_t status;
static send_frames_result_t counts;
static frame_batch_t captured;
static wl_rpc_result_t result;
static bool replied;
static const bus_config_t config = {
  .bitrate = 500000, .bitrate_data = 2000000, .fd = true, .loopback = true
};

void host_on_frame_batch(host_node_t *self, const frame_batch_t *batch) {
  (void)self;
  captured = *batch;
}

static void configured(host_node_t *self, wl_rpc_result_t rpc, const bus_status_t *resp) {
  (void)self;
  replied = true;
  result = rpc;
  if (resp) {
    status = *resp;
  }
}

static void got_status(host_node_t *self, wl_rpc_result_t rpc, const status_snapshot_t *resp) {
  configured(self, rpc, resp ? &resp->status : NULL);
}

static void sent(host_node_t *self, wl_rpc_result_t rpc, const send_frames_result_t *resp) {
  (void)self;
  replied = true;
  result = rpc;
  if (resp) {
    counts = *resp;
  }
}

/* Drive both owners through a complete loopback request/reply round trip. */
static void exchange(void) {
  for (unsigned i = 0; i < 4; ++i) {
    zassert_ok(wl_node_step(&host.node, k_uptime_get_32()));
    zassert_ok(wl_node_step(&bridge.device.node, k_uptime_get_32()));
  }
}

static void expect_rpc(wl_rpc_outcome_t outcome, int32_t business_status) {
  exchange();
  zassert_true(replied);
  replied = false;
  zassert_equal(result.outcome, outcome);
  zassert_equal(result.status, business_status);
}

static void connect(uint32_t peer) {
  zassert_ok(wl_packet_loopback_init(&cable, NULL, NULL));
  zassert_ok(device_bind(&bridge.device, wl_packet_loopback_transport(&cable, 0)));
  zassert_ok(host_bind_instance(&host, peer, wl_packet_loopback_transport(&cable, 1)));
  exchange();
  zassert_equal(wl_node_session_state(&host.node), WL_SESSION_ACTIVE);
  zassert_equal(wl_node_peer_session(&bridge.device.node), peer);
}

static void configure(void) {
  zassert_ok(host_call_configure_bus(&host, &config, configured));
  expect_rpc(WL_RPC_SUCCESS, 0);
  zassert_true(status.started && status.fd);
  zassert_equal(status.bitrate, config.bitrate);
  zassert_equal(status.bitrate_data, config.bitrate_data);
}

static void disconnect(void) {
  zassert_ok(wl_node_session_close(&host.node));
  exchange();
  zassert_equal(wl_node_session_state(&bridge.device.node), WL_SESSION_IDLE);
  enum can_state state;
  zassert_ok(can_get_state(bridge.can, &state, NULL));
  zassert_equal(state, CAN_STATE_STOPPED);
  zassert_equal(k_msgq_num_used_get(&bridge.rx), 0);
  /* Closing either end stops the loopback cable; use a fresh pair on reconnect. */
  zassert_ok(wl_zephyr_node_close(&host.node, 100));
  zassert_ok(wl_zephyr_node_close(&bridge.device.node, 100));
}

ZTEST(usb_fdcan_debugger, test_capture_and_reconnect) {
  zassert_ok(bridge_init(&bridge, DEVICE_DT_GET(DT_ALIAS(fdcan_bus))));
  connect(100);
  static send_frames_request_t req;
  zassert_ok(host_call_send_frames(&host, &req, sent));
  expect_rpc(WL_RPC_REJECTED, -ENETDOWN);
  configure();

  frame_batch_t *batch = &req.batch;
  batch->frames_count = 3;
  batch->frames[0].id = 0x123;
  batch->frames[1].id = 0x1abcde;
  batch->frames[1].flags = CAN_FLAG_FD | CAN_FLAG_EXT | CAN_FLAG_BRS;
  batch->frames[2].id = 0x456;
  batch->frames[2].flags = CAN_FLAG_FD;
  const size_t lengths[] = {8, 27, 64};
  for (size_t i = 0; i < batch->frames_count; ++i) {
    batch->frames[i].data.length = lengths[i];
    for (size_t j = 0; j < lengths[i]; ++j) {
      batch->frames[i].data.data[j] = (uint8_t)(0x80 * i + j);
    }
  }
  zassert_ok(host_call_send_frames(&host, &req, sent));
  expect_rpc(WL_RPC_SUCCESS, 0);
  zassert_equal(counts.sent, 3);
  zassert_equal(counts.failed, 0);
  /* The loopback driver acknowledges TX before dispatching the RX callback. */
  zassert_true(WAIT_FOR(k_msgq_num_used_get(&bridge.rx) == 3, 100000, k_msleep(1)));
  bridge_pump_rx(&bridge);
  exchange();
  zassert_equal(captured.sequence, 0);
  zassert_equal(captured.frames_count, 3);
  for (size_t i = 0; i < captured.frames_count; ++i) {
    const can_frame_t *rx = &captured.frames[i];
    zassert_equal(rx->id, batch->frames[i].id);
    zassert_equal(rx->flags, batch->frames[i].flags);
    zassert_equal(rx->data.length, i == 1 ? 32 : lengths[i]);
    zassert_mem_equal(rx->data.data, batch->frames[i].data.data, lengths[i]);
    for (size_t j = lengths[i]; j < rx->data.length; ++j) {
      zassert_equal(rx->data.data[j], 0);
    }
  }
  empty_t empty = {0};
  zassert_ok(host_call_get_status(&host, &empty, got_status));
  expect_rpc(WL_RPC_SUCCESS, 0);
  zassert_true(status.started);
  zassert_equal(status.rx_frames, 3);
  zassert_equal(status.tx_frames, 3);
  zassert_equal(status.rx_dropped, 0);

  bus_config_t invalid = config;
  invalid.bitrate = 0;
  zassert_ok(host_call_configure_bus(&host, &invalid, configured));
  expect_rpc(WL_RPC_REJECTED, -EINVAL);

  /* Invalid config leaves the bus running. Reject a 9-byte Classic frame
   * but send its valid neighbor; leave that capture queued for teardown. */
  batch->frames_count = 2;
  batch->frames[0].data.length = 9;
  zassert_ok(host_call_send_frames(&host, &req, sent));
  expect_rpc(WL_RPC_SUCCESS, 0);
  zassert_equal(counts.failed, 1);
  zassert_equal(counts.sent, 1);
  zassert_true(WAIT_FOR(k_msgq_num_used_get(&bridge.rx) == 1, 100000, k_msleep(1)));
  disconnect();

  connect(101);
  configure();
  /* A driver timing error after teardown must not leave capture half running. */
  invalid.bitrate = UINT32_MAX;
  zassert_ok(host_call_configure_bus(&host, &invalid, configured));
  exchange();
  zassert_true(replied);
  replied = false;
  zassert_equal(result.outcome, WL_RPC_REJECTED);
  zassert_true(result.status < 0);
  zassert_ok(host_call_get_status(&host, &empty, got_status));
  expect_rpc(WL_RPC_SUCCESS, 0);
  zassert_false(status.started);
  zassert_equal(status.bus_state, CAN_STATE_STOPPED);
  configure();
  disconnect();
}

ZTEST_SUITE(usb_fdcan_debugger, NULL, NULL, NULL, NULL, NULL);
