/* SPDX-License-Identifier: Apache-2.0 */
#include "wirelink/zephyr/can.h"
#include "wirelink/zephyr/detail/timeout.h"
#include "wirelink/endpoint.h"
#include <errno.h>
#include <string.h>

enum { ACTIVE, STOPPING, TX_ACTIVE, LINK_LOST };

static uint16_t route_max(uint8_t mode) {
  return mode == WL_ZEPHYR_CAN_ID_EXT ? 16383U : 255U;
}

/* Swapping MSG and SESSION is its own inverse. */
static uint8_t swap_priority(uint8_t kind) {
  return kind == WL_WIRE_MSG ? WL_WIRE_SESSION : kind == WL_WIRE_SESSION ? WL_WIRE_MSG : kind;
}

wl_err_t wl_zephyr_can_id_encode(uint8_t mode, const wl_zephyr_can_id_t *f, uint32_t *id) {
  if (!f || !id || mode > WL_ZEPHYR_CAN_ID_EXT || f->kind > WL_WIRE_SESSION ||
      !f->route_id || f->route_id > route_max(mode)) return WL_ERR_INVALID_ARG;
  uint32_t priority = swap_priority(f->kind);
  if (mode == WL_ZEPHYR_CAN_ID_STD) {
    *id = (priority << 8U) | f->route_id;
  } else {
    if (f->dst_node > 63U || f->src_node > 63U) return WL_ERR_INVALID_ARG;
    *id = (priority << 26U) | ((uint32_t)f->route_id << 12U) |
          ((uint32_t)f->dst_node << 6U) | f->src_node;
  }
  return WL_OK;
}

wl_err_t wl_zephyr_can_id_decode(uint8_t mode, uint32_t id, wl_zephyr_can_id_t *f) {
  if (!f || mode > WL_ZEPHYR_CAN_ID_EXT) return WL_ERR_INVALID_ARG;
  bool ext = mode == WL_ZEPHYR_CAN_ID_EXT;
  if (id > (ext ? CAN_EXT_ID_MASK : CAN_STD_ID_MASK)) return WL_ERR_BAD_FRAME;
  uint8_t priority = (uint8_t)(id >> (ext ? 26U : 8U));
  uint16_t route = (uint16_t)((ext ? id >> 12U : id) & route_max(mode));
  if (priority > 4U || !route) return WL_ERR_BAD_FRAME;
  *f = (wl_zephyr_can_id_t){route, swap_priority(priority),
                             ext ? (id >> 6U) & 63U : 0U, ext ? id & 63U : 0U};
  return WL_OK;
}

static bool subscribed(const wl_zephyr_can_t *a, const wl_zephyr_can_id_t *id) {
  if (!a->fallback_filter || !a->rx_route_count) return true;
  size_t lo = 0U, hi = a->rx_route_count;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2U;
    const wl_rx_route_t *r = &a->rx_routes[mid];
    if (r->route_id == id->route_id) return (r->kind_mask & (1U << id->kind)) != 0U;
    if (r->route_id < id->route_id) lo = mid + 1U;
    else hi = mid;
  }
  return false;
}

static void receive(wl_zephyr_can_t *a, const struct can_frame *frame) {
  const wl_zephyr_can_config_t *cfg = &a->config;
  bool ext = cfg->id_mode == WL_ZEPHYR_CAN_ID_EXT;
  wl_zephyr_can_id_t id;
  if ((frame->flags & CAN_FRAME_RTR) || ((frame->flags & CAN_FRAME_IDE) != 0U) != ext ||
      wl_zephyr_can_id_decode(cfg->id_mode, frame->id, &id) != WL_OK ||
      (ext && (id.dst_node != cfg->local_id || id.src_node != cfg->peer_id)) ||
      !subscribed(a, &id)) return;

  const uint8_t *payload = frame->data;
  size_t len = frame->dlc;
  if (len > CAN_MAX_DLC) {
    if (!cfg->fd || !(frame->flags & CAN_FRAME_FDF) || frame->dlc > CANFD_MAX_DLC) return;
    len = *payload++;
    if (len < 9U || len + 1U > can_dlc_to_bytes(frame->dlc)) return;
  }
  size_t total = WL_WIRE_NATIVE_HEADER + len;
  if (total > a->rx_frame_max) return;
  wl_packet_claim_t claim;
  wl_err_t err = wl_packet_rx_claim(a->port, total, &claim);
  if (err == WL_ERR_WOULD_BLOCK) atomic_inc(&a->rx_drops);
  if (err != WL_OK) return;
  (void)wl_wire_frame_seal(claim.span.data, total, id.kind, id.route_id, len);
  memcpy(claim.span.data + WL_WIRE_NATIVE_HEADER, payload, len);
  (void)wl_packet_rx_commit(a->port, &claim, total); /* Publishes and notifies the owner. */
}

/* A driver ISR may already have copied its RX callback/context when a filter
 * is removed on another CPU. Pass a generation, not reclaimable storage.
 * The lock also serializes RX claims from different filter mailboxes. */
static struct k_spinlock rx_lock;
static wl_zephyr_can_t *bindings;
static uintptr_t last_id;

static void received(const struct device *dev, struct can_frame *frame, void *context) {
  (void)dev;
  k_spinlock_key_t key = k_spin_lock(&rx_lock);
  for (wl_zephyr_can_t *a = bindings; a; a = a->next_binding) {
    if (a->binding_id != (uintptr_t)context) continue;
    if (atomic_test_bit(&a->flags, ACTIVE)) receive(a, frame);
    break;
  }
  k_spin_unlock(&rx_lock, key);
}

static void unlink_rx(wl_zephyr_can_t *a) {
  k_spinlock_key_t key = k_spin_lock(&rx_lock);
  wl_zephyr_can_t **p = &bindings;
  while (*p != a) p = &(*p)->next_binding;
  *p = a->next_binding;
  k_spin_unlock(&rx_lock, key);
}

static void state_changed(const struct device *dev, struct can_state_change_callback *cb,
                          enum can_state state, struct can_bus_err_cnt counts) {
  (void)dev;
  (void)counts;
  wl_zephyr_can_t *a = (wl_zephyr_can_t *)((char *)cb - offsetof(wl_zephyr_can_t, state_cb));
  if (state == CAN_STATE_BUS_OFF || state == CAN_STATE_STOPPED) {
    atomic_set_bit(&a->flags, LINK_LOST);
    wl_packet_activity(a->port); /* Calls transport.notify after publication. */
  }
}

static int take_link_loss(wl_transport_t *transport) {
  return atomic_test_and_clear_bit(&((wl_zephyr_can_t *)transport)->flags, LINK_LOST);
}

static void notify(wl_transport_t *transport) {
  k_sem_give(&((wl_zephyr_can_t *)transport)->wake);
}

/* stop() must not release the adapter between the final decrement and notify. */
static struct k_spinlock tx_exit_lock;

static void transmitted(const struct device *dev, int error, void *context) {
  (void)dev;
  wl_zephyr_can_t *a = context;
  atomic_inc(&a->callbacks_active);
  wl_packet_token_t token = a->tx_token;
  /* The owner can submit again immediately upon seeing DRAINED. */
  atomic_clear_bit(&a->flags, TX_ACTIVE);
  (void)wl_packet_tx_publish(a->port, token, error ? WL_PACKET_TX_ERROR : WL_PACKET_DRAINED);
  k_spinlock_key_t key = k_spin_lock(&tx_exit_lock);
  if (atomic_dec(&a->callbacks_active) == 1 && atomic_test_bit(&a->flags, STOPPING))
    notify(&a->transport);
  k_spin_unlock(&tx_exit_lock, key);
}

static wl_packet_submit_t submit(wl_transport_t *transport, const uint8_t *data, size_t length,
                                 wl_packet_token_t token) {
  wl_zephyr_can_t *a = (wl_zephyr_can_t *)transport;
  const wl_zephyr_can_config_t *cfg = &a->config;
  wl_wire_frame_t wire;
  if (!atomic_test_bit(&a->flags, ACTIVE) || atomic_test_bit(&a->flags, STOPPING) ||
      wl_wire_frame_read(data, length, &wire) != WL_OK || wire.length > (cfg->fd ? 63U : 8U))
    return WL_PACKET_FAILED;
  struct can_frame frame = {0};
  wl_zephyr_can_id_t id = {wire.message_id, wire.kind, cfg->peer_id, cfg->local_id};
  if (wl_zephyr_can_id_encode(cfg->id_mode, &id, &frame.id) != WL_OK) return WL_PACKET_FAILED;
  if (cfg->id_mode == WL_ZEPHYR_CAN_ID_EXT) frame.flags |= CAN_FRAME_IDE;
  if (cfg->fd) frame.flags |= CAN_FRAME_FDF | (cfg->brs ? CAN_FRAME_BRS : 0U);
  size_t offset = wire.length > 8U ? 1U : 0U;
  if (offset) frame.data[0] = (uint8_t)wire.length;
  frame.dlc = can_bytes_to_dlc((uint8_t)(wire.length + offset));
  memcpy(frame.data + offset, wire.payload, wire.length); /* Remaining DLC padding is zero. */

  if (atomic_test_and_set_bit(&a->flags, TX_ACTIVE)) return WL_PACKET_BUSY;
  a->tx_token = token;
  int err = can_send(cfg->can, &frame, K_NO_WAIT, transmitted, a);
  a->retry_tx = err == -EAGAIN;
  if (!err) return WL_PACKET_STARTED;
  atomic_clear_bit(&a->flags, TX_ACTIVE);
  return a->retry_tx ? WL_PACKET_BUSY : WL_PACKET_FAILED;
}

static void remove_filters(wl_zephyr_can_t *a) {
  while (a->filter_count)
    can_remove_rx_filter(a->config.can, a->filter_ids[--a->filter_count]);
  a->exact_filters = 0U;
  a->fallback_filter = false;
}

static int add_filter(wl_zephyr_can_t *a, const struct can_filter *filter) {
  int id = can_add_rx_filter(a->config.can, received, (void *)a->binding_id, filter);
  if (id < 0) return id;
  a->filter_ids[a->filter_count++] = id;
  return 0;
}

static int install_filters(wl_zephyr_can_t *a, unsigned pairs) {
  const wl_zephyr_can_config_t *cfg = &a->config;
  bool ext = cfg->id_mode == WL_ZEPHYR_CAN_ID_EXT;
  struct can_filter f = {.flags = ext ? CAN_FILTER_IDE : 0U,
                         .mask = ext ? CAN_EXT_ID_MASK : CAN_STD_ID_MASK};
  if (pairs && pairs <= WL_ZEPHYR_CAN_MAX_FILTERS && !cfg->force_fallback_filter) {
    for (size_t i = 0; i < a->rx_route_count; ++i) {
      const wl_rx_route_t *r = &a->rx_routes[i];
      for (uint8_t kind = 0U; kind <= WL_WIRE_SESSION; ++kind) {
        if (!(r->kind_mask & (1U << kind))) continue;
        wl_zephyr_can_id_t id = {r->route_id, kind, cfg->local_id, cfg->peer_id};
        (void)wl_zephyr_can_id_encode(cfg->id_mode, &id, &f.id);
        int err = add_filter(a, &f);
        if (err == -ENOSPC) goto fallback;
        if (err) return err;
      }
    }
    a->exact_filters = a->filter_count;
    return 0;
  }
fallback:
  remove_filters(a);
  f.id = ext ? ((uint32_t)cfg->local_id << 6U) | cfg->peer_id : 0U;
  f.mask = ext ? 0xfffU : 0U;
  a->fallback_filter = true;
  return add_filter(a, &f);
}

static int start_controller(wl_zephyr_can_t *a) {
  const wl_zephyr_can_config_t *cfg = &a->config;
  const struct device *dev = cfg->can;
  enum can_state state;
  int err = can_get_state(dev, &state, NULL);
  if (err) return err;
  can_mode_t mode = can_get_mode(dev);
  bool change_mode = cfg->fd && !(mode & CAN_MODE_FD);
  if (change_mode) err = can_set_mode(dev, mode | CAN_MODE_FD);
  if (err) return err;
  if (cfg->bitrate) err = can_set_bitrate(dev, cfg->bitrate);
#ifdef CONFIG_CAN_FD_MODE
  if (!err && cfg->bitrate_data) err = can_set_bitrate_data(dev, cfg->bitrate_data);
#endif
  if (!err && state == CAN_STATE_STOPPED) {
    err = can_start(dev);
    a->started_controller = err == 0;
    if (err == -EALREADY) err = 0;
  }
  if (err && change_mode) {
    int restore = can_set_mode(dev, mode);
    if (restore) return restore;
  }
  return err;
}

static wl_err_t driver_error(int err) {
  if (err == -ENOTSUP || err == -ENOSYS) return WL_ERR_NOT_SUPPORTED;
  if (err == -ENOSPC) return WL_ERR_NO_SPACE;
  if (err == -EBUSY) return WL_ERR_BUSY;
  if (err == -EINVAL) return WL_ERR_INVALID_ARG;
  return WL_ERR_IO;
}

static wl_err_t attach(wl_transport_t *transport, const wl_transport_attach_t *info) {
  wl_zephyr_can_t *a = (wl_zephyr_can_t *)transport;
  wl_zephyr_can_config_t cfg = a->config;
  size_t mtu = WL_WIRE_NATIVE_HEADER + (cfg.fd ? 63U : 8U);
  if (!info || !info->port || info->framing != WL_NODE_NATIVE ||
      info->rx_wire_max > mtu || info->tx_wire_max > mtu ||
      (info->rx_route_count && !info->rx_routes) || !cfg.can || !device_is_ready(cfg.can) ||
      cfg.id_mode > WL_ZEPHYR_CAN_ID_EXT || (!cfg.fd && (cfg.brs || cfg.bitrate_data)) ||
      (cfg.id_mode == WL_ZEPHYR_CAN_ID_EXT && (cfg.local_id > 63U || cfg.peer_id > 63U)))
    return WL_ERR_INVALID_ARG;
#ifndef CONFIG_CAN_FD_MODE
  if (cfg.fd) return WL_ERR_NOT_SUPPORTED;
#endif
  unsigned pairs = 0U;
  for (size_t i = 0U; i < info->rx_route_count; ++i) {
    const wl_rx_route_t *r = &info->rx_routes[i];
    if (!r->route_id || r->route_id > route_max(cfg.id_mode)) return WL_ERR_INVALID_ARG;
    if (i && r->route_id <= info->rx_routes[i - 1U].route_id) return WL_ERR_INVALID_ARG;
    for (unsigned k = 0U; k <= WL_WIRE_SESSION; ++k) pairs += (r->kind_mask >> k) & 1U;
  }

  k_spinlock_key_t key = k_spin_lock(&rx_lock);
  for (wl_zephyr_can_t *b = bindings; b; b = b->next_binding) {
    if (b == a) {
      k_spin_unlock(&rx_lock, key);
      return WL_ERR_BUSY;
    }
  }
  if (last_id == UINTPTR_MAX) {
    k_spin_unlock(&rx_lock, key);
    return WL_ERR_ID_EXHAUSTED;
  }
  a->binding_id = ++last_id;
  a->next_binding = bindings;
  atomic_set(&a->flags, 0);
  bindings = a;
  k_spin_unlock(&rx_lock, key);
  a->port = info->port;
  a->rx_frame_max = info->rx_wire_max;
  a->session = info->session_role != WL_SESSION_NONE;
  a->rx_routes = info->rx_routes;
  a->rx_route_count = pairs ? info->rx_route_count : 0U;
  a->service_ms = 0U;
  a->filter_count = a->exact_filters = 0U;
  a->fallback_filter = a->started_controller = a->retry_tx = false;
  atomic_set(&a->callbacks_active, 0);
  atomic_set(&a->rx_drops, 0);
  k_sem_init(&a->wake, 0, 1);

  can_init_state_change_callback(&a->state_cb, state_changed);
  int err = can_add_state_change_callback(cfg.can, &a->state_cb);
  if (!err) err = install_filters(a, pairs);
  /* Start last: failed filter installation never changes the controller. */
  if (!err && !cfg.shared_bus) err = start_controller(a);
  if (err) {
    unlink_rx(a);
    remove_filters(a);
    (void)can_remove_state_change_callback(cfg.can, &a->state_cb);
    return driver_error(err);
  }
  atomic_set_bit(&a->flags, ACTIVE);
  return WL_OK;
}

static wl_err_t stop(wl_transport_t *transport) {
  wl_zephyr_can_t *a = (wl_zephyr_can_t *)transport;
  if (!atomic_test_bit(&a->flags, ACTIVE)) return WL_OK;
  if (!atomic_test_and_set_bit(&a->flags, STOPPING)) {
    unlink_rx(a);
    remove_filters(a);
    int err = can_remove_state_change_callback(a->config.can, &a->state_cb);
    if (err) return driver_error(err);
  }
  if (a->started_controller) {
#ifdef CONFIG_CAN_LOOPBACK
    /* zephyr,can-loopback purges its software TX queue in can_stop without
     * calling its queued completions. Let its worker return our token first. */
#define IS_EMULATED(id) (a->config.can == DEVICE_DT_GET(id)) ||
    if ((DT_FOREACH_STATUS_OKAY(zephyr_can_loopback, IS_EMULATED) false) &&
        atomic_test_bit(&a->flags, TX_ACTIVE)) return WL_ERR_WOULD_BLOCK;
#undef IS_EMULATED
#endif
    int err = can_stop(a->config.can);
    if (err && err != -EALREADY) return driver_error(err);
    a->started_controller = false;
  }
  k_spinlock_key_t key = k_spin_lock(&tx_exit_lock);
  bool pending = atomic_test_bit(&a->flags, TX_ACTIVE) || atomic_get(&a->callbacks_active);
  k_spin_unlock(&tx_exit_lock, key);
  if (pending) return WL_ERR_WOULD_BLOCK;
  atomic_clear_bit(&a->flags, ACTIVE);
  return WL_OK;
}

/* A full shared hardware mailbox need not generate a callback for this peer.
 * Retry only after BUSY, on the next millisecond of the owner's clock. */
static wl_io_readiness_t readiness(const wl_transport_t *transport, uint32_t now) {
  const wl_zephyr_can_t *a = (const wl_zephyr_can_t *)transport;
  wl_io_readiness_t r = a->retry_tx ? wl_io_readiness_at(now == a->service_ms ? 1U : 0U)
                                     : wl_io_readiness_idle();
  r.runnable |= a->session && atomic_test_bit(&a->flags, LINK_LOST);
  r.blocked |= atomic_test_bit(&a->flags, TX_ACTIVE);
  return r;
}

static wl_err_t service(wl_transport_t *transport, uint32_t now) {
  wl_zephyr_can_t *a = (wl_zephyr_can_t *)transport;
  if (a->retry_tx && now != a->service_ms) {
    a->retry_tx = false;
    wl_packet_activity(a->port);
  }
  a->service_ms = now;
  return WL_OK;
}

#ifdef CONFIG_MULTITHREADING
static wl_err_t wait(wl_transport_t *transport, uint32_t ms) {
  wl_zephyr_can_t *a = (wl_zephyr_can_t *)transport;
  return k_sem_take(&a->wake, wl_zephyr_timeout_ms(ms)) == 0 ? WL_OK : WL_ERR_NO_DATA;
}
#endif

static const wl_transport_ops_t ops = {
  .attach = attach, .submit = submit, .notify = notify, .service = service,
  .readiness = readiness, .stop = stop, .take_link_loss = take_link_loss,
#ifdef CONFIG_MULTITHREADING
  .wait = wait,
#endif
};

wl_transport_t *wl_zephyr_can_transport(wl_zephyr_can_t *a, const wl_zephyr_can_config_t *cfg) {
  if (!a || !cfg) return NULL;
  a->transport.ops = &ops;
  a->config = *cfg;
  return &a->transport;
}
