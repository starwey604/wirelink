/* SPDX-License-Identifier: Apache-2.0 */
#include "wirelink/endpoint.h"

#include <limits.h>
#include <string.h>

/* Keep session bookkeeping out of the stateless XIP/IRAM hot path. */
#if defined(__GNUC__) || defined(__clang__)
#define WL_NOINLINE __attribute__((noinline))
#define WL_UNLIKELY(x) __builtin_expect(!!(x), 0)
#else
#define WL_NOINLINE
#define WL_UNLIKELY(x) (!!(x))
#endif

enum { FREE, BUILDING, READY, LEASED };
enum { CALL_FREE = 0U, CALL_WAITING = 1U, CALL_TERMINAL = 2U, CALL_ARMED = 4U, CALL_SENT = 8U };
#define NONE UINT8_MAX
#define SESSION_FLIGHT WL_ENDPOINT_TX_SLOTS_MAX
#define CALL_PREFIX (WL_WIRE_NATIVE_HEADER + WL_WIRE_RPC_HEADER_DATA)

/* Only lease-enabled layouts reference this table. Keeping the
 * implementations private here lets section GC discard the entire machine
 * without maintaining a second copy of the owner loop. */
struct wl_endpoint_session_ops {
  void (*tick)(wl_endpoint_t *, uint32_t);
  int (*pending)(wl_endpoint_t *);
  int (*submit)(wl_endpoint_t *, wl_err_t *);
  wl_err_t (*complete)(wl_endpoint_t *, unsigned);
  wl_err_t (*dispatch)(wl_endpoint_t *, const wl_wire_frame_t *, uint32_t);
  int (*ready)(const wl_endpoint_t *, uint32_t, int *, uint32_t *);
  void (*end)(wl_endpoint_t *, wl_session_close_reason_t);
};

static uint32_t instance(const wl_endpoint_t *endpoint) {
  return endpoint->port->config.instance;
}

static int expired(uint32_t now, uint32_t deadline) {
  return (uint32_t)(now - deadline) <= INT32_MAX;
}

static uint8_t *tx_buf(const wl_endpoint_t *endpoint, unsigned index) {
  if (index < endpoint->request_slots)
    return endpoint->storage.requests + index * (size_t)endpoint->storage.request_stride;
  if (index < endpoint->message_first)
    return endpoint->storage.replies + (index - endpoint->request_slots) * (size_t)endpoint->storage.reply_stride;
  return endpoint->storage.message + (index - endpoint->message_first) * (size_t)endpoint->storage.message_capacity;
}

static int free_tx(const wl_endpoint_t *endpoint, unsigned first, unsigned end) {
  for (unsigned i = first; i < end; ++i)
    if (endpoint->storage.tx[i].state == FREE) return (int)i;
  return -1;
}

/* Admission order across requests, replies and ordinary messages is observable
 * by applications (e.g. Progress followed by Control STOP). RPC-first changes only the
 * choice of the next submission, never the order within a priority class. */
static void queue_push(wl_endpoint_t *endpoint, unsigned index) {
  unsigned tail = (endpoint->tx_head + endpoint->tx_count) & WL_ENDPOINT_TX_QUEUE_MASK;
  endpoint->tx_queue[tail] = (uint8_t)index;
  ++endpoint->tx_count;
}

static void queue_pop(wl_endpoint_t *endpoint) {
  endpoint->tx_head = (uint8_t)((endpoint->tx_head + 1U) & WL_ENDPOINT_TX_QUEUE_MASK);
  --endpoint->tx_count;
}

static void queue_remove(wl_endpoint_t *endpoint, unsigned index) {
  if (endpoint->tx_queue[endpoint->tx_head] == index) {
    queue_pop(endpoint);
    return;
  }
  unsigned kept = 0U, count = endpoint->tx_count;
  for (unsigned n = 0U; n < count; ++n) {
    uint8_t value = endpoint->tx_queue[(endpoint->tx_head + n) & WL_ENDPOINT_TX_QUEUE_MASK];
    if (value != index) {
      endpoint->tx_queue[(endpoint->tx_head + kept) & WL_ENDPOINT_TX_QUEUE_MASK] = value;
      ++kept;
    }
  }
  endpoint->tx_count = (uint8_t)kept;
}

static wl_err_t seal_and_queue(wl_endpoint_t *endpoint, unsigned index, uint8_t *frame,
                               size_t capacity, uint8_t kind, uint16_t id,
                               size_t wire_payload) {
  wl_err_t error = wl_wire_frame_seal(frame, capacity, kind, id, wire_payload);
  if (error != WL_OK) return error;
  wl_endpoint_tx_t *tx = &endpoint->storage.tx[index];
  tx->message_id = id;
  tx->length = (uint16_t)(WL_WIRE_NATIVE_HEADER + wire_payload);
  tx->state = READY;
  queue_push(endpoint, index);
  return WL_OK;
}

static void fail_call(wl_endpoint_call_t *call, wl_rpc_outcome_t outcome,
                      int32_t status) {
  if (call->flags & CALL_WAITING) {
    call->flags = CALL_TERMINAL | (call->flags & CALL_SENT);
    call->outcome = (uint8_t)outcome;
    call->status = status;
  }
}

static void fail_session_calls(wl_endpoint_t *ep, wl_rpc_outcome_t outcome, int32_t status) {
  for (unsigned i = 0; i < ep->request_slots; ++i)
    fail_call(&ep->storage.client->calls[i], outcome, status);
}

static void end_session(wl_endpoint_t *ep, wl_session_close_reason_t reason) {
  wl_endpoint_session_t *s = ep->session;
  wl_rpc_outcome_t outcome = WL_RPC_CLOSED;
  int32_t status = WL_ERR_NOT_CONNECTED;
  if (reason == WL_SESSION_CLOSE_TIMEOUT) outcome = WL_RPC_TIMED_OUT;
  if (reason == WL_SESSION_CLOSE_LINK_LOST) outcome = WL_RPC_LOCAL_ERROR;
  if (reason == WL_SESSION_CLOSE_REJECTED) {
    status = s->last_reject_status;
    outcome = status == WL_ERR_NOT_CONNECTED ? WL_RPC_CLOSED : WL_RPC_LOCAL_ERROR;
  }
  fail_session_calls(ep, outcome, status);
  /* No unsent frame may escape to the next peer; leave physical leases alone. */
  ep->msg_claim_slot = NONE;
  while (ep->tx_count) {
    ep->storage.tx[ep->tx_queue[ep->tx_head]].state = FREE;
    queue_pop(ep);
  }
  /* A request retained for reply credit also belongs to the departing peer. */
  if (ep->rx_blocked && ep->rx_held) {
    (void)wl_packet_rx_release(ep->port, &ep->rx);
    ep->rx_held = ep->rx_blocked = 0;
  }
  s->close_peer = s->peer_session;
  s->close_pending = reason;
  s->peer_reset_pending = s->config.role == WL_SESSION_SERVER;
  s->peer_session = 0;
  s->state = WL_SESSION_IDLE;
  s->timers_armed = 0;
  s->pending.op = 0;
}

void wl_endpoint_link_lost(wl_endpoint_t *ep) {
  if (ep && ep->session && !ep->closed) ep->session->link_lost_pending = 1;
}

wl_err_t wl_endpoint_session_close(wl_endpoint_t *ep) {
  if (!ep) return WL_ERR_INVALID_ARG;
  wl_endpoint_session_t *s = ep->session;
  if (!s) return WL_ERR_NOT_SUPPORTED;
  if (s->state == WL_SESSION_ACTIVE) {
    fail_session_calls(ep, WL_RPC_CLOSED, WL_ERR_NOT_CONNECTED);
    s->state = WL_SESSION_CLOSING;
    s->pending = (wl_session_frame_t){WL_WIRE_SESSION_CLOSE, s->peer_session,
                                      0, WL_SESSION_CLOSE_LOCAL};
  } else if (s->state == WL_SESSION_CONNECTING) {
    s->state = WL_SESSION_IDLE;
    s->timers_armed = 0;
    s->pending.op = 0;
  }
  return WL_OK;
}

static uint32_t keepalive_interval(uint32_t lease) {
  return lease < 3U ? 1U : lease / 3U;
}

WL_NOINLINE static void session_tick(wl_endpoint_t *ep, uint32_t now) {
  wl_endpoint_session_t *s = ep->session;
  if (s->link_lost_pending) {
    s->link_lost_pending = 0;
    if (s->state == WL_SESSION_ACTIVE || s->state == WL_SESSION_CLOSING)
      end_session(ep, WL_SESSION_CLOSE_LINK_LOST);
    /* The owner has released any retained request. Even an idle listener
     * may have an OPEN queued by the previous attachment. */
    s->open_pending = 0;
    (void)wl_packet_rx_purge(ep->port);
  }
  if (s->state == WL_SESSION_ACTIVE && s->timers_armed && expired(now, s->lease_deadline)) {
    end_session(ep, WL_SESSION_CLOSE_TIMEOUT);
    return;
  }
  if (s->config.role != WL_SESSION_CLIENT ||
      (s->timers_armed && !expired(now, s->next_tx_due))) return;
  uint32_t interval;
  if (s->state == WL_SESSION_CONNECTING) {
    interval = s->config.lease_ms / 4U;
    if (interval < 10U) interval = s->config.lease_ms < 10U ? 1U : 10U;
    if (interval > 100U) interval = 100U;
    s->pending = (wl_session_frame_t){WL_WIRE_SESSION_OPEN, instance(ep), s->config.lease_ms, 0};
  } else if (s->state == WL_SESSION_ACTIVE) {
    interval = keepalive_interval(s->granted_lease_ms);
    s->pending = (wl_session_frame_t){WL_WIRE_SESSION_PING, instance(ep), s->granted_lease_ms, 0};
  } else return;
  s->timers_armed = 1;
  s->next_tx_due = now + interval;
}

static void activate(wl_endpoint_session_t *s, uint32_t peer, uint32_t lease, uint32_t now) {
  s->state = WL_SESSION_ACTIVE;
  s->open_pending = peer;
  s->peer_session = peer;
  s->granted_lease_ms = lease;
  s->timers_armed = 1;
  s->lease_deadline = now + lease;
}

static void reject_peer(wl_endpoint_session_t *s, uint32_t peer) {
  if (s->pending.op && s->pending.op != WL_WIRE_SESSION_REJECT) return;
  s->pending = (wl_session_frame_t){WL_WIRE_SESSION_REJECT, peer, 0,
      s->state == WL_SESSION_ACTIVE ? WL_ERR_BUSY : WL_ERR_NOT_CONNECTED};
}

static void session_control(wl_endpoint_t *ep, const wl_session_frame_t *f, uint32_t now) {
  wl_endpoint_session_t *s = ep->session;
  if (s->config.role == WL_SESSION_SERVER) {
    if (f->op == WL_WIRE_SESSION_OPEN || f->op == WL_WIRE_SESSION_PING) {
      if (s->state == WL_SESSION_IDLE && f->op == WL_WIRE_SESSION_OPEN)
        activate(s, f->session, f->lease_ms < s->config.lease_ms ?
                 f->lease_ms : s->config.lease_ms, now);
      if (s->state == WL_SESSION_ACTIVE && s->peer_session == f->session) {
        s->lease_deadline = now + s->granted_lease_ms;
        s->pending = (wl_session_frame_t){WL_WIRE_SESSION_ACK, f->session, s->granted_lease_ms, 0};
      } else reject_peer(s, f->session);
    } else if (f->op == WL_WIRE_SESSION_CLOSE && s->state == WL_SESSION_ACTIVE &&
               s->peer_session == f->session) end_session(ep, WL_SESSION_CLOSE_PEER);
    return;
  }
  if (f->session != instance(ep)) return;
  if (s->state == WL_SESSION_CONNECTING) {
    if (f->op == WL_WIRE_SESSION_ACK) {
      activate(s, f->session, f->lease_ms, now);
      s->last_reject_status = 0;
      s->pending.op = 0;
      s->next_tx_due = now + keepalive_interval(f->lease_ms);
    } else if (f->op == WL_WIRE_SESSION_REJECT) s->last_reject_status = f->status;
  } else if (s->state == WL_SESSION_ACTIVE) {
    if (f->op == WL_WIRE_SESSION_ACK) s->lease_deadline = now + s->granted_lease_ms;
    if (f->op == WL_WIRE_SESSION_CLOSE) end_session(ep, WL_SESSION_CLOSE_PEER);
    if (f->op == WL_WIRE_SESSION_REJECT) {
      s->last_reject_status = f->status;
      end_session(ep, WL_SESSION_CLOSE_REJECTED);
    }
  }
}

static void fail_tx_call(wl_endpoint_t *endpoint, unsigned index, wl_err_t status) {
  if (index < endpoint->request_slots) {
    const wl_endpoint_tx_t *tx = &endpoint->storage.tx[index];
    wl_endpoint_call_t *call = &endpoint->storage.client->calls[tx->call_slot];
    if (call->generation == endpoint->storage.client->flight_generation)
      fail_call(call, WL_RPC_LOCAL_ERROR, status);
  }
}

static wl_err_t find_call_slot(const wl_endpoint_t *endpoint, int *out_slot) {
  if (endpoint->storage.client->operation == UINT32_MAX) return WL_ERR_ID_EXHAUSTED;
  int exhausted = 0;
  for (unsigned i = 0U; i < WL_ENDPOINT_CALLS; ++i) {
    if (endpoint->storage.client->calls[i].flags == CALL_FREE) {
      if (endpoint->storage.client->calls[i].generation != UINT32_MAX) {
        *out_slot = (int)i;
        return WL_OK;
      }
      exhausted = 1;
    }
  }
  return exhausted ? WL_ERR_ID_EXHAUSTED : WL_ERR_WOULD_BLOCK;
}

static int valid_storage(const uint8_t *data, uint16_t capacity, uint16_t minimum) {
  return data == NULL ? capacity == 0U : capacity >= minimum;
}

wl_err_t wl_endpoint_init(wl_endpoint_t *endpoint, const wl_endpoint_config_t *config) {
  if (endpoint == NULL || config == NULL || config->port == NULL ||
      config->port->config.instance == 0U ||
      config->tx_priority > WL_TX_PRIORITY_RPC_FIRST || config->msg_policy > WL_MSG_POLICY_OVERWRITE ||
      (config->storage.requests && !config->storage.client) ||
      (config->storage.reply_slots && (!config->storage.replies ||
       (config->storage.reply_slots != 1U && config->storage.reply_slots != WL_ENDPOINT_REPLIES))) ||
      config->storage.message_slots > WL_ENDPOINT_MSG_SLOTS_MAX ||
      (!config->storage.message && config->storage.message_slots) ||
      !valid_storage(config->storage.requests, config->storage.request_stride, CALL_PREFIX) ||
      !valid_storage(config->storage.replies, config->storage.reply_stride,
                     WL_WIRE_NATIVE_HEADER + WL_WIRE_RPC_HEADER_ERR) ||
      !valid_storage(config->storage.message, config->storage.message_capacity,
                     WL_WIRE_NATIVE_HEADER))
    return WL_ERR_INVALID_ARG;
  if (config->session) {
    const wl_endpoint_session_config_t *session = &config->session_config;
    if (!session->ops || (session->role != WL_SESSION_CLIENT && session->role != WL_SESSION_SERVER) ||
        !session->lease_ms || session->lease_ms > INT32_MAX)
      return WL_ERR_INVALID_ARG;
  }
  const wl_endpoint_storage_t *storage = &config->storage;
  uint8_t requests = storage->requests ? WL_ENDPOINT_CALLS : 0U;
  uint8_t replies = storage->reply_slots;
  uint8_t messages = storage->message_slots;
  if (storage->replies && !replies) replies = WL_ENDPOINT_REPLIES;
  if (storage->message && !messages) messages = 1U;
  uint8_t total = (uint8_t)(requests + replies + messages);
  if (total && (!storage->tx || total > storage->tx_capacity)) return WL_ERR_INVALID_ARG;
  const wl_endpoint_config_t value = *config;
  memset(endpoint, 0, sizeof(*endpoint));
  endpoint->session = value.session;
  if (value.session) {
    *value.session = (wl_endpoint_session_t){.config = value.session_config,
        .state = value.session_config.role == WL_SESSION_CLIENT ? WL_SESSION_CONNECTING : WL_SESSION_IDLE};
  }
  endpoint->port = value.port;
  endpoint->storage = value.storage;
  endpoint->request_slots = requests;
  endpoint->message_first = (uint8_t)(requests + replies);
  endpoint->tx_slots = total;
  if (requests) *value.storage.client = (wl_endpoint_client_t){0};
  if (total) memset(value.storage.tx, 0, total * sizeof(*value.storage.tx));
  endpoint->msg_claim_slot = NONE;
  endpoint->msg_policy = value.msg_policy;
  endpoint->tx_priority = value.tx_priority;
  endpoint->route = value.route;
  endpoint->on_error = value.on_error;
  endpoint->user = value.user;
  endpoint->flight = NONE;
  return WL_OK;
}

WL_HOT_ATTR wl_err_t wl_endpoint_msg_claim(wl_endpoint_t *endpoint,
                                         uint8_t **out_frame,
                                         size_t *out_capacity) {
  if (endpoint == NULL || out_frame == NULL) return WL_ERR_INVALID_ARG;
  if (endpoint->closed) return WL_ERR_INVALID_STATE;
  if (WL_UNLIKELY(endpoint->session && endpoint->session->state != WL_SESSION_ACTIVE))
    return WL_ERR_NOT_CONNECTED;
  if (endpoint->message_first == endpoint->tx_slots) return WL_ERR_NOT_SUPPORTED;
  int slot = free_tx(endpoint, endpoint->message_first, endpoint->tx_slots);
  if (slot < 0 && endpoint->msg_policy == WL_MSG_POLICY_OVERWRITE) {
    for (unsigned n = 0; n < endpoint->tx_count; ++n) {
      unsigned index = endpoint->tx_queue[(endpoint->tx_head + n) & WL_ENDPOINT_TX_QUEUE_MASK];
      if (index >= endpoint->message_first && endpoint->storage.tx[index].state == READY) {
        queue_remove(endpoint, index);
        endpoint->storage.tx[index].state = FREE;
        slot = (int)index;
        break;
      }
    }
  }
  if (slot < 0) return WL_ERR_WOULD_BLOCK;
  endpoint->msg_claim_slot = (uint8_t)slot;
  *out_frame = tx_buf(endpoint, (unsigned)slot);
  if (out_capacity != NULL) *out_capacity = endpoint->storage.message_capacity;
  return WL_OK;
}

WL_HOT_ATTR wl_err_t wl_endpoint_msg_commit(wl_endpoint_t *endpoint,
                                          size_t frame_length) {
  if (endpoint == NULL || frame_length < WL_WIRE_NATIVE_HEADER)
    return WL_ERR_INVALID_ARG;
  if (endpoint->closed) return WL_ERR_INVALID_STATE;
  if (WL_UNLIKELY(endpoint->session && endpoint->session->state != WL_SESSION_ACTIVE))
    return WL_ERR_NOT_CONNECTED;
  if (endpoint->message_first == endpoint->tx_slots) return WL_ERR_NOT_SUPPORTED;
  unsigned slot = endpoint->msg_claim_slot;
  if (slot < endpoint->message_first || slot >= endpoint->tx_slots ||
      endpoint->storage.tx[slot].state != FREE) return WL_ERR_WOULD_BLOCK;
  if (frame_length - WL_WIRE_NATIVE_HEADER > WL_WIRE_MAX_PAYLOAD)
    return WL_ERR_PAYLOAD_TOO_LONG;
  if (frame_length > endpoint->storage.message_capacity)
    return WL_ERR_BUF_TOO_SMALL;
  uint8_t *frame = tx_buf(endpoint, slot);
  uint16_t id = (uint16_t)frame[2] | ((uint16_t)frame[3] << 8U);
  if (frame[0] != WL_WIRE_MAGIC || frame[1] != WL_WIRE_MSG || id == 0U)
    return WL_ERR_BAD_FRAME;
  wl_endpoint_tx_t *tx = &endpoint->storage.tx[slot];
  tx->message_id = id;
  tx->length = (uint16_t)frame_length;
  tx->state = READY;
  queue_push(endpoint, slot);
  endpoint->msg_claim_slot = NONE;
  return WL_OK;
}

WL_HOT_ATTR wl_err_t wl_endpoint_call_claim(wl_endpoint_t *endpoint,
                                          uint8_t *out_slot,
                                          uint8_t **out_payload,
                                          size_t *out_capacity) {
  if (endpoint == NULL || out_slot == NULL || out_payload == NULL)
    return WL_ERR_INVALID_ARG;
  if (endpoint->closed) return WL_ERR_INVALID_STATE;
  if (WL_UNLIKELY(endpoint->session && endpoint->session->state != WL_SESSION_ACTIVE))
    return WL_ERR_NOT_CONNECTED;
  if (endpoint->storage.requests == NULL) return WL_ERR_NOT_SUPPORTED;
  int call_slot = -1;
  wl_err_t error = find_call_slot(endpoint, &call_slot);
  if (error != WL_OK) return error;
  int tx_index = free_tx(endpoint, 0U, WL_ENDPOINT_CALLS);
  if (tx_index < 0) return WL_ERR_WOULD_BLOCK;
  *out_slot = (uint8_t)tx_index;
  *out_payload = tx_buf(endpoint, (unsigned)tx_index) + CALL_PREFIX;
  if (out_capacity != NULL)
    *out_capacity = (size_t)endpoint->storage.request_stride - CALL_PREFIX;
  return WL_OK;
}

WL_HOT_ATTR static int terminal(wl_endpoint_t *endpoint, uint32_t now, uint32_t last_operation);

WL_HOT_ATTR wl_err_t wl_endpoint_call_commit(
    wl_endpoint_t *endpoint, uint8_t slot, uint16_t request_id,
    uint16_t response_id, size_t body_length, uint32_t now, uint32_t timeout, uint8_t has_now,
    wl_endpoint_complete_fn complete, void (*callback)(void), void *user,
    wl_call_handle_t *out) {
  if (out != NULL) *out = (wl_call_handle_t){0};
  if (endpoint == NULL || slot >= WL_ENDPOINT_CALLS ||
      request_id == 0U || response_id == 0U || request_id == response_id ||
      complete == NULL || callback == NULL || timeout == 0U ||
      timeout > INT32_MAX)
    return WL_ERR_INVALID_ARG;
  if (endpoint->closed) return WL_ERR_INVALID_STATE;
  if (WL_UNLIKELY(endpoint->session && endpoint->session->state != WL_SESSION_ACTIVE))
    return WL_ERR_NOT_CONNECTED;
  if (endpoint->storage.requests == NULL) return WL_ERR_NOT_SUPPORTED;
  wl_endpoint_tx_t *tx = &endpoint->storage.tx[slot];
  if (tx->state != FREE) return WL_ERR_INVALID_STATE;
  int call_slot = -1;
  wl_err_t error = find_call_slot(endpoint, &call_slot);
  if (error != WL_OK) return error;
  if (body_length > WL_WIRE_MAX_PAYLOAD - WL_WIRE_RPC_HEADER_DATA)
    return WL_ERR_PAYLOAD_TOO_LONG;
  uint8_t *frame = tx_buf(endpoint, slot);
  error = seal_and_queue(endpoint, slot, frame, endpoint->storage.request_stride,
                         WL_WIRE_RPC_REQ, request_id,
                         WL_WIRE_RPC_HEADER_DATA + body_length);
  if (error != WL_OK) return error;
  uint32_t operation = endpoint->storage.client->operation + 1U;
  wl_wire_put_u32(frame + WL_WIRE_NATIVE_HEADER, instance(endpoint));
  wl_wire_put_u32(frame + WL_WIRE_NATIVE_HEADER + 4U, operation);
  wl_endpoint_call_t *call = &endpoint->storage.client->calls[call_slot];
  ++call->generation;
  call->operation = operation;
  call->response_id = response_id;
  call->deadline = has_now ? now + timeout : timeout;
  call->flags = CALL_WAITING | (has_now ? CALL_ARMED : 0U);
  call->complete = complete;
  call->callback = callback;
  call->user = user;
  ++endpoint->active_calls;
  tx->call_slot = (uint8_t)call_slot;
  endpoint->storage.client->operation = operation;
  /* Link terminal dispatch only when the application actually issues calls. */
  endpoint->storage.client->terminal = terminal;
  if (out != NULL) *out = (wl_call_handle_t){
      instance(endpoint), call->generation, operation, (uint8_t)call_slot};
  return WL_OK;
}

wl_err_t wl_endpoint_cancel(wl_endpoint_t *endpoint, wl_call_handle_t handle) {
  if (endpoint == NULL) return WL_ERR_INVALID_ARG;
  if (handle.instance != instance(endpoint) || handle.slot >= endpoint->request_slots)
    return WL_ERR_NOT_FOUND;
  wl_endpoint_call_t *call = &endpoint->storage.client->calls[handle.slot];
  if (!(call->flags & CALL_WAITING) || call->generation != handle.generation ||
      call->operation != handle.operation)
    return WL_ERR_NOT_FOUND;
  fail_call(call, WL_RPC_CANCELLED, WL_ERR_CANCELLED);
  return WL_OK;
}

WL_HOT_ATTR wl_err_t wl_endpoint_reply_claim(
    wl_endpoint_t *endpoint, uint16_t response_id,
    const wl_rpc_metadata_t *request, uint8_t *out_slot,
    uint8_t **out_payload, size_t *out_capacity) {
  if (endpoint == NULL || !endpoint->in_step || endpoint->closed)
    return WL_ERR_INVALID_STATE;
  if (response_id == 0U || request == NULL || request->session == 0U ||
      request->operation == 0U || out_slot == NULL || out_payload == NULL)
    return WL_ERR_INVALID_ARG;
  if (endpoint->storage.replies == NULL) return WL_ERR_NOT_SUPPORTED;
  int index = free_tx(endpoint, endpoint->request_slots, endpoint->message_first);
  if (index < 0) return WL_ERR_WOULD_BLOCK;
  uint8_t *frame = tx_buf(endpoint, (unsigned)index);
  endpoint->storage.tx[index].state = BUILDING;
  endpoint->storage.tx[index].message_id = response_id;
  wl_wire_put_u32(frame + WL_WIRE_NATIVE_HEADER, request->session);
  wl_wire_put_u32(frame + WL_WIRE_NATIVE_HEADER + 4U, request->operation);
  *out_slot = (uint8_t)index;
  *out_payload = frame + CALL_PREFIX;
  if (out_capacity != NULL)
    *out_capacity = (size_t)endpoint->storage.reply_stride - CALL_PREFIX;
  return WL_OK;
}

WL_HOT_ATTR void wl_endpoint_reply_abort(wl_endpoint_t *endpoint, uint8_t slot) {
  if (endpoint != NULL && slot >= endpoint->request_slots && slot < endpoint->message_first &&
      endpoint->storage.tx[slot].state == BUILDING)
    endpoint->storage.tx[slot].state = FREE;
}

static wl_err_t reply_finish(wl_endpoint_t *endpoint, uint8_t slot, uint8_t kind,
                             size_t wire_payload, int32_t status) {
  if (endpoint == NULL || !endpoint->in_step || slot < endpoint->request_slots ||
      slot >= endpoint->message_first || endpoint->storage.tx[slot].state != BUILDING)
    return WL_ERR_INVALID_ARG;
  wl_endpoint_tx_t *tx = &endpoint->storage.tx[slot];
  if (kind == WL_WIRE_RPC_ERR) {
    if (status == 0) {
      tx->state = FREE;
      return WL_ERR_INVALID_ARG;
    }
    wl_wire_put_u32(tx_buf(endpoint, slot) + CALL_PREFIX, (uint32_t)status);
  }
  wl_err_t error = seal_and_queue(endpoint, slot, tx_buf(endpoint, slot),
                                  endpoint->storage.reply_stride, kind,
                                  tx->message_id, wire_payload);
  if (error != WL_OK) tx->state = FREE;
  return error;
}

WL_HOT_ATTR wl_err_t wl_endpoint_reply_commit(wl_endpoint_t *endpoint, uint8_t slot,
                                            size_t body_length) {
  if (body_length > WL_WIRE_MAX_PAYLOAD - WL_WIRE_RPC_HEADER_DATA) {
    wl_endpoint_reply_abort(endpoint, slot);
    return WL_ERR_PAYLOAD_TOO_LONG;
  }
  return reply_finish(endpoint, slot, WL_WIRE_RPC_RESP,
                      WL_WIRE_RPC_HEADER_DATA + body_length, 0);
}

WL_HOT_ATTR wl_err_t wl_endpoint_reply_error(wl_endpoint_t *endpoint, uint8_t slot,
                                           int32_t status) {
  return reply_finish(endpoint, slot, WL_WIRE_RPC_ERR,
                      WL_WIRE_RPC_HEADER_ERR, status);
}

static void finish_call(wl_endpoint_t *endpoint, unsigned slot,
                        wl_rpc_result_t result, const uint8_t *body,
                        size_t length) {
  wl_endpoint_call_t saved = endpoint->storage.client->calls[slot];
  /* Release logical ownership before callback so it may create another call.
   * Physical LEASED bytes keep their separate generation until DRAINED. */
  endpoint->storage.client->calls[slot].flags = CALL_FREE;
  --endpoint->active_calls;
  /* submit_tx removes the request from the queue before setting sent. */
  if (!(saved.flags & CALL_SENT)) {
    for (unsigned i = 0U; i < WL_ENDPOINT_CALLS; ++i)
      if (endpoint->storage.tx[i].state == READY && endpoint->storage.tx[i].call_slot == slot) {
        endpoint->storage.tx[i].state = FREE;
        queue_remove(endpoint, i);
      }
  }
  saved.complete(endpoint, &saved, result, body, length);
}

WL_HOT_ATTR wl_err_t wl_endpoint_response(wl_endpoint_t *endpoint,
                                        const wl_wire_frame_t *frame) {
  if (endpoint == NULL || frame == NULL) return WL_ERR_INVALID_ARG;
  if (!endpoint->in_step) return WL_ERR_INVALID_STATE;
  if (frame->kind != WL_WIRE_RPC_RESP && frame->kind != WL_WIRE_RPC_ERR)
    return WL_ERR_CORRUPT_PAYLOAD;
  wl_rpc_metadata_t metadata;
  wl_err_t error =
      wl_wire_rpc_read(frame->kind, frame->payload, frame->length, &metadata);
  if (error != WL_OK) return error;
  if (!endpoint->active_calls || metadata.session != instance(endpoint)) return WL_OK;
  for (unsigned i = 0U; i < WL_ENDPOINT_CALLS; ++i) {
    wl_endpoint_call_t *call = &endpoint->storage.client->calls[i];
    if (!(call->flags & CALL_WAITING) || !(call->flags & CALL_SENT) ||
        call->operation != metadata.operation ||
        call->response_id != frame->message_id)
      continue;
    wl_rpc_result_t result = {
        metadata.status == 0 ? WL_RPC_SUCCESS : WL_RPC_REJECTED,
        metadata.status};
    finish_call(endpoint, i, result, metadata.body, metadata.length);
    break;
  }
  return WL_OK;
}

static wl_err_t report(wl_endpoint_t *endpoint, uint16_t id, wl_err_t error) {
  if (error != WL_OK && endpoint->on_error != NULL)
    endpoint->on_error(endpoint->user, id, error);
  return error;
}

WL_NOINLINE static wl_err_t session_complete_tx(wl_endpoint_t *endpoint, unsigned flags) {
  wl_endpoint_session_t *s = endpoint->session;
  uint16_t op = s->ctrl_tx[2]; /* All session opcodes fit in one byte. */
  if (flags & WL_PACKET_DRAINED) {
    endpoint->flight = NONE;
    endpoint->tx_blocked = 0;
    if (s->state == WL_SESSION_CLOSING && op == WL_WIRE_SESSION_CLOSE &&
        s->pending.op != WL_WIRE_SESSION_CLOSE)
      end_session(endpoint, WL_SESSION_CLOSE_LOCAL);
  }
  return flags & WL_PACKET_TX_ERROR ? report(endpoint, op, WL_ERR_IO) : WL_OK;
}

WL_HOT_ATTR static wl_err_t complete_tx(wl_endpoint_t *endpoint) {
  wl_packet_token_t token;
  unsigned flags = wl_packet_tx_take(endpoint->port, &token);
  if (flags == 0U || endpoint->flight == NONE) return WL_OK;
  if (token.instance != endpoint->flight_token.instance ||
      token.sequence != endpoint->flight_token.sequence)
    return WL_ERR_INVALID_STATE;
  if (WL_UNLIKELY(endpoint->flight == SESSION_FLIGHT))
    return endpoint->session->config.ops->complete(endpoint, flags);
  wl_endpoint_tx_t *tx = &endpoint->storage.tx[endpoint->flight];
  wl_err_t error = WL_OK;
  if ((flags & WL_PACKET_TX_ERROR) != 0U) {
    fail_tx_call(endpoint, endpoint->flight, WL_ERR_IO);
    error = report(endpoint, tx->message_id, WL_ERR_IO);
  }
  if ((flags & WL_PACKET_DRAINED) != 0U) {
    tx->state = FREE;
    endpoint->flight = NONE;
    endpoint->tx_blocked = 0U;
  }
  return error;
}

WL_HOT_ATTR static int terminal(wl_endpoint_t *endpoint, uint32_t now,
                                uint32_t last_operation) {
  for (unsigned n = 0U; n < WL_ENDPOINT_CALLS; ++n) {
    unsigned slot = endpoint->call_cursor++ & WL_ENDPOINT_CALLS_MASK;
    wl_endpoint_call_t *call = &endpoint->storage.client->calls[slot];
    if (call->flags == CALL_FREE || call->operation > last_operation)
      continue;
    if ((call->flags & CALL_WAITING) &&
        (!(call->flags & CALL_ARMED) || !expired(now, call->deadline))) continue;
    wl_rpc_result_t result =
        (call->flags & CALL_TERMINAL)
            ? (wl_rpc_result_t){call->outcome, call->status}
            : (wl_rpc_result_t){WL_RPC_TIMED_OUT, WL_ERR_TIMEOUT};
    finish_call(endpoint, slot, result, NULL, 0U);
    return 1;
  }
  return 0;
}

WL_NOINLINE static int session_submit_tx(wl_endpoint_t *endpoint, wl_err_t *out_error) {
  wl_endpoint_session_t *s = endpoint->session;
  wl_session_frame_t f = s->pending;
  (void)wl_wire_session_seal(s->ctrl_tx, sizeof(s->ctrl_tx), f.op, f.session, f.lease_ms, f.status);
  wl_err_t error = wl_packet_tx_submit(endpoint->port, s->ctrl_tx, sizeof(s->ctrl_tx),
                                       &endpoint->flight_token);
  if (error == WL_ERR_WOULD_BLOCK) endpoint->tx_blocked = 1;
  else {
    if (s->pending.op == f.op) s->pending.op = 0;
    if (error == WL_OK) endpoint->flight = SESSION_FLIGHT;
    else {
      if (f.op == WL_WIRE_SESSION_CLOSE) end_session(endpoint, WL_SESSION_CLOSE_LOCAL);
      *out_error = report(endpoint, f.op, error);
    }
  }
  return 1;
}

WL_HOT_ATTR static int submit_tx(wl_endpoint_t *endpoint, wl_err_t *out_error) {
  if (endpoint->closed || endpoint->tx_blocked || wl_packet_tx_active(endpoint->port))
    return 0;
  wl_endpoint_client_t *client = endpoint->storage.client;
  wl_endpoint_session_t *s = endpoint->session;
  if (WL_UNLIKELY(s != NULL && s->pending.op != 0))
    return s->config.ops->submit(endpoint, out_error);
  if (WL_UNLIKELY(s && s->state != WL_SESSION_ACTIVE)) return 0;
  while (endpoint->tx_count != 0U) {
    unsigned index = endpoint->tx_queue[endpoint->tx_head];
    if (endpoint->tx_priority == WL_TX_PRIORITY_RPC_FIRST && index >= endpoint->message_first) {
      for (unsigned n = 1U; n < endpoint->tx_count; ++n) {
        unsigned candidate = endpoint->tx_queue[(endpoint->tx_head + n) & WL_ENDPOINT_TX_QUEUE_MASK];
        if (candidate < endpoint->message_first) {
          index = candidate;
          break;
        }
      }
    }
    wl_endpoint_tx_t *tx = &endpoint->storage.tx[index];
    if (tx->state == READY && index < endpoint->request_slots &&
        !(client->calls[tx->call_slot].flags & CALL_WAITING))
      tx->state = FREE;
    if (tx->state != READY) {
      queue_remove(endpoint, index);
      continue;
    }
    /* Only the submitted request needs a generation across callbacks. */
    if (index < endpoint->request_slots)
      client->flight_generation = client->calls[tx->call_slot].generation;
    /* A submit callback can enqueue a message. Protect its input from
     * overwrite as soon as we hand out the pointer, even before return. */
    tx->state = LEASED;
    wl_err_t error = wl_packet_tx_submit(endpoint->port, tx_buf(endpoint, index),
                                         tx->length, &endpoint->flight_token);
    if (error == WL_ERR_WOULD_BLOCK) {
      tx->state = READY;
      endpoint->tx_blocked = 1U;
      return 1;
    }
    queue_remove(endpoint, index);
    if (error == WL_OK) {
      endpoint->flight = (uint8_t)index;
      if (index < endpoint->request_slots) {
        wl_endpoint_call_t *call = &client->calls[tx->call_slot];
        if ((call->flags & CALL_WAITING) && call->generation == client->flight_generation)
          call->flags |= CALL_SENT;
      }
    } else {
      fail_tx_call(endpoint, index, error);
      tx->state = FREE;
      *out_error = report(endpoint, tx->message_id, error);
    }
    return 1;
  }
  return 0;
}

WL_NOINLINE static wl_err_t session_dispatch(wl_endpoint_t *ep, const wl_wire_frame_t *frame,
                                             uint32_t now) {
  wl_endpoint_session_t *s = ep->session;
  if (frame->kind == WL_WIRE_SESSION) {
    wl_session_frame_t control;
    wl_err_t error = wl_wire_session_read(frame, &control);
    if (error == WL_OK) session_control(ep, &control, now);
    return error;
  }
  if (frame->kind == WL_WIRE_MSG && s->state != WL_SESSION_ACTIVE) return WL_OK;
  if ((s->config.role == WL_SESSION_SERVER && frame->kind == WL_WIRE_RPC_REQ) ||
      (s->config.role == WL_SESSION_CLIENT && (frame->kind == WL_WIRE_RPC_RESP ||
                                               frame->kind == WL_WIRE_RPC_ERR))) {
    wl_rpc_metadata_t rpc;
    wl_err_t error = wl_wire_rpc_read(frame->kind, frame->payload, frame->length, &rpc);
    if (error != WL_OK) return error;
    if (s->state != WL_SESSION_ACTIVE || s->peer_session != rpc.session) {
      if (s->config.role == WL_SESSION_SERVER) reject_peer(s, rpc.session);
      return WL_OK;
    }
    s->lease_deadline = now + s->granted_lease_ms;
  }
  wl_err_t error = ep->route ? ep->route(ep, frame) : WL_ERR_NOT_SUPPORTED;
  if (error == WL_OK && frame->kind == WL_WIRE_MSG && s->config.role == WL_SESSION_CLIENT)
    s->lease_deadline = now + s->granted_lease_ms;
  return error;
}

WL_HOT_ATTR static int receive(wl_endpoint_t *endpoint, uint32_t now, wl_err_t *out_error) {
  if (endpoint->rx_blocked && !endpoint->closed &&
      free_tx(endpoint, endpoint->request_slots, endpoint->message_first) < 0)
    return 0;
  if (!endpoint->rx_held) {
    if (wl_packet_rx_borrow(endpoint->port, &endpoint->rx) != WL_OK) return 0;
    endpoint->rx_held = 1U;
  }
  wl_wire_frame_t frame = {0};
  wl_err_t error = WL_OK;
  if (!endpoint->closed) {
    error = wl_wire_frame_read(endpoint->rx.data, endpoint->rx.length, &frame);
    if (error == WL_OK) {
      if (WL_UNLIKELY(endpoint->session != NULL)) {
        error = endpoint->session->config.ops->dispatch(endpoint, &frame, now);
      } else if (frame.kind == WL_WIRE_SESSION) {
        error = WL_ERR_NOT_SUPPORTED;
      } else {
        error = endpoint->route != NULL ? endpoint->route(endpoint, &frame) : WL_ERR_NOT_SUPPORTED;
      }
    }
  }
  if (error == WL_ERR_WOULD_BLOCK) {
    endpoint->rx_blocked = 1U;
    return 1;
  }
  endpoint->rx_blocked = 0U;
  endpoint->rx_held = 0U;
  (void)wl_packet_rx_release(endpoint->port, &endpoint->rx);
  if (error != WL_OK) *out_error = report(endpoint, frame.message_id, error);
  return 1;
}

WL_NOINLINE static int session_step_pending(wl_endpoint_t *endpoint) {
  wl_endpoint_session_t *s = endpoint->session;
  if (s->open_pending) {
    uint32_t peer = s->open_pending;
    s->open_pending = 0;
    if (s->config.on_open) s->config.on_open(s->config.session_user, peer);
    return 1;
  }
  if (s->close_pending) {
    wl_session_close_reason_t reason = s->close_pending;
    s->close_pending = 0;
    if (s->config.on_close) s->config.on_close(s->config.session_user, s->close_peer, reason);
    /* Return to the node for physical peer reset before accepting another OPEN. */
    return s->peer_reset_pending ? -1 : 1;
  }
  return 0;
}

WL_HOT_ATTR wl_err_t wl_endpoint_step(wl_endpoint_t *endpoint, uint32_t now,
                                    unsigned budget) {
  if (endpoint == NULL || budget == 0U || budget > WL_ENDPOINT_BUDGET)
    return WL_ERR_INVALID_ARG;
  if (endpoint->in_step) return WL_ERR_REENTRANT;
  endpoint->in_step = 1U;
  /* Operation IDs are strictly increasing and never wrap within an instance.
   * One watermark excludes calls created by callbacks, even on slot reuse. */
  wl_endpoint_client_t *client = endpoint->storage.client;
  uint32_t last_operation = endpoint->active_calls ? client->operation : 0U;
  if (last_operation) {
    for (unsigned i = 0U; i < WL_ENDPOINT_CALLS; ++i) {
      wl_endpoint_call_t *call = &client->calls[i];
      if ((call->flags & CALL_WAITING) && !(call->flags & CALL_ARMED)) {
        call->deadline += now;
        call->flags |= CALL_ARMED;
      }
    }
  }
  if (wl_packet_take_activity(endpoint->port)) endpoint->tx_blocked = 0U;
  wl_endpoint_session_t *s = endpoint->session;
  if (WL_UNLIKELY(s != NULL)) s->config.ops->tick(endpoint, now);
  unsigned count = 0U;
  wl_err_t result = WL_OK;
  while (count < budget) {
    if (WL_UNLIKELY(s != NULL && (s->open_pending || s->close_pending))) {
      int pending = s->config.ops->pending(endpoint);
      if (pending != 0) {
        ++count;
        if (pending < 0) break;
        continue;
      }
    }
    unsigned before = count;
    wl_err_t error = WL_OK;
    if (endpoint->flight != NONE && wl_packet_tx_ready(endpoint->port)) {
      error = complete_tx(endpoint);
      ++count;
    }
    /* Every eligible terminal in this step's operation snapshot precedes
     * RX. If the budget ends here, leave RX queued for a later owner pass. */
    if (last_operation) {
      while (count < budget && client->terminal(endpoint, now, last_operation)) ++count;
    }
    /* Single-site alternating TX/RX phase loop preserves budget=1 turn
     * fairness without duplicating the receive() call inside step(). */
    if (WL_UNLIKELY(s && s->close_pending)) {
      if (result == WL_OK) result = error;
      continue;
    }
    uint8_t do_rx = endpoint->rx_turn;
    for (unsigned phase = 0U; phase < 2U && count < budget; ++phase) {
      int progressed = do_rx
          ? ((endpoint->rx_held || wl_packet_rx_ready(endpoint->port)) &&
             receive(endpoint, now, &error))
          : ((endpoint->tx_count || WL_UNLIKELY(s && s->pending.op)) && submit_tx(endpoint, &error));
      if (progressed) {
        ++count;
        endpoint->rx_turn = (uint8_t)!do_rx;
        if (!do_rx && count < budget && endpoint->flight != NONE &&
            wl_packet_tx_ready(endpoint->port)) {
          wl_err_t tx_err = complete_tx(endpoint);
          if (error == WL_OK) error = tx_err;
          ++count;
        }
      }
      if (WL_UNLIKELY(s && (s->open_pending || s->close_pending))) break;
      do_rx = !do_rx;
    }
    if (result == WL_OK) result = error;
    if (before == count) break;
  }
  endpoint->in_step = 0U;
  return result;
}

static int deadline_ready(uint32_t now, uint32_t due, int *has_deadline, uint32_t *deadline) {
  if (expired(now, due)) return 1;
  if (!*has_deadline || due - now < *deadline - now) {
    *has_deadline = 1;
    *deadline = due;
  }
  return 0;
}

WL_NOINLINE static int session_ready(const wl_endpoint_t *endpoint, uint32_t now,
                                     int *has_deadline, uint32_t *deadline) {
  const wl_endpoint_session_t *s = endpoint->session;
  int ready = 0;
  if (s->open_pending || s->close_pending || s->link_lost_pending ||
      (s->pending.op && !wl_packet_tx_active(endpoint->port) &&
       (!endpoint->tx_blocked || wl_packet_activity_pending(endpoint->port)))) ready = 1;
  if (s->state == WL_SESSION_CONNECTING || s->state == WL_SESSION_ACTIVE) {
    if (!s->timers_armed) ready = 1;
    else {
      if (s->state == WL_SESSION_ACTIVE)
        ready |= deadline_ready(now, s->lease_deadline, has_deadline, deadline);
      if (s->config.role == WL_SESSION_CLIENT)
        ready |= deadline_ready(now, s->next_tx_due, has_deadline, deadline);
    }
  }
  return ready;
}

WL_HOT_ATTR int wl_endpoint_ready(const wl_endpoint_t *endpoint, uint32_t now,
                                int *has_deadline, uint32_t *deadline) {
  *has_deadline = 0;
  int ready = endpoint->flight != NONE && wl_packet_tx_ready(endpoint->port);
  if (WL_UNLIKELY(endpoint->session != NULL))
    ready |= endpoint->session->config.ops->ready(endpoint, now, has_deadline, deadline);
  if (endpoint->active_calls != 0U) {
    for (unsigned i = 0U; i < WL_ENDPOINT_CALLS; ++i) {
      const wl_endpoint_call_t *call = &endpoint->storage.client->calls[i];
      if (call->flags == CALL_FREE) continue;
      if ((call->flags & CALL_WAITING) && !(call->flags & CALL_ARMED)) {
        ready = 1;
        continue;
      }
      if (call->flags & CALL_TERMINAL) ready = 1;
      else ready |= deadline_ready(now, call->deadline, has_deadline, deadline);
    }
  } else if (ready != 0) {
    return 1;
  }
  if (wl_packet_rx_ready(endpoint->port) &&
      (!endpoint->rx_blocked || endpoint->closed ||
       free_tx(endpoint, endpoint->request_slots, endpoint->message_first) >= 0))
    ready = 1;
  if (!endpoint->closed && endpoint->tx_count != 0U &&
      !wl_packet_tx_active(endpoint->port) &&
      (!endpoint->tx_blocked || wl_packet_activity_pending(endpoint->port)))
    ready = 1; /* Only queued READY frames remain between steps. */
  return ready;
}

wl_err_t wl_endpoint_close(wl_endpoint_t *endpoint) {
  if (endpoint == NULL) return WL_ERR_INVALID_ARG;
  if (endpoint->in_step) return WL_ERR_REENTRANT;
  wl_endpoint_session_t *s = endpoint->session;
  if (s) {
    if (s->state == WL_SESSION_ACTIVE || s->state == WL_SESSION_CLOSING)
      s->config.ops->end(endpoint, WL_SESSION_CLOSE_LOCAL);
    s->state = WL_SESSION_IDLE;
    s->timers_armed = 0;
    s->pending.op = 0;
  }
  endpoint->closed = 1U;
  endpoint->msg_claim_slot = NONE;
  endpoint->tx_count = 0U;
  wl_packet_stop(endpoint->port);
  for (unsigned i = 0U; i < endpoint->request_slots; ++i)
    fail_call(&endpoint->storage.client->calls[i], WL_RPC_CLOSED, WL_ERR_INVALID_STATE);
  for (unsigned i = 0U; i < endpoint->tx_slots; ++i)
    if (endpoint->storage.tx[i].state != LEASED) endpoint->storage.tx[i].state = FREE;
  return WL_OK;
}

int wl_endpoint_quiescent(const wl_endpoint_t *endpoint) {
  if (endpoint->session && (endpoint->session->close_pending || endpoint->session->open_pending)) return 0;
  if (!endpoint->closed || endpoint->in_step || endpoint->flight != NONE || !wl_packet_quiescent(endpoint->port))
    return 0;
  return endpoint->active_calls == 0U;
}

const wl_endpoint_session_ops_t wl_endpoint_session_ops = {
  .tick = session_tick, .pending = session_step_pending,
  .submit = session_submit_tx, .complete = session_complete_tx,
  .dispatch = session_dispatch, .ready = session_ready, .end = end_session
};
