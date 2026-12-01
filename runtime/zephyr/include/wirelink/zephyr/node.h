/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WIRELINK_ZEPHYR_NODE_H_
#define WIRELINK_ZEPHYR_NODE_H_

#include "wirelink/node.h"
#include <zephyr/kernel.h>

static inline wl_time_ms_t wl_zephyr_now_ms(void *user) {
  (void)user;
  return k_uptime_get_32();
}

static inline wl_clock_t wl_zephyr_clock(void) {
  wl_clock_t clock = {wl_zephyr_now_ms, NULL};
  return clock;
}

static inline wl_err_t wl_zephyr_node_poll(wl_node_t *node, uint32_t timeout_ms) {
  return wl_node_poll(node, wl_zephyr_clock(), timeout_ms);
}

/* Keep node and transport storage alive on timeout. A later close can finish. */
static inline wl_err_t wl_zephyr_node_close(wl_node_t *node, uint32_t timeout_ms) {
  const uint32_t start = k_uptime_get_32();
  for (;;) {
    const wl_err_t err = wl_node_close(node, k_uptime_get_32());
    if (wl_node_quiescent(node)) return WL_OK;
    if (err != WL_OK && err != WL_ERR_BUSY && err != WL_ERR_WOULD_BLOCK) return err;
    if (k_uptime_get_32() - start >= timeout_ms) return WL_ERR_TIMEOUT;
    k_msleep(1);
  }
}

typedef bool (*wl_zephyr_error_fn)(wl_err_t error, void *user);

/* Run on the node's owner. Discard malformed frames and retry backpressure.
 * For other poll errors, on_error may return true to continue. Otherwise
 * close for up to five seconds and return the poll error, or the close error
 * if shutdown failed. Keep storage alive until the node is quiescent. */
static inline wl_err_t wl_zephyr_node_run(wl_node_t *node, wl_zephyr_error_fn on_error, void *user) {
  for (;;) {
    wl_err_t err = wl_zephyr_node_poll(node, UINT32_MAX);
    if (err == WL_OK || err == WL_ERR_WOULD_BLOCK || wl_err_is_recoverable_frame(err)) continue;
    if (on_error && on_error(err, user)) continue;
    wl_err_t closed = wl_zephyr_node_close(node, 5000U);
    return closed == WL_OK ? err : closed;
  }
}
#endif
