/* SPDX-License-Identifier: Apache-2.0 */
#include "wirelink/zephyr/udp.h"
#include "udp_socket_contract.h"
#include <zephyr/net/socket.h>
#include "wirelink/wire.h"
#include "wirelink/endpoint.h"
#include "wirelink/cobs.h"
#include "wirelink/crc.h"
#ifdef CONFIG_NET_MGMT_EVENT
#include <zephyr/net/net_event.h>
#include <zephyr/net/net_if.h>
#endif
#include <limits.h>
#include <string.h>

static const wl_transport_ops_t transport_ops;
static bool valid_peer(const struct net_sockaddr_in *peer) {
  return peer && peer->sin_family == NET_AF_INET && peer->sin_port &&
         peer->sin_addr.s_addr != NET_INADDR_ANY;
}

#ifdef CONFIG_NET_MGMT_EVENT
static void interface_event(struct net_mgmt_event_callback *cb, uint64_t event,
                            struct net_if *iface) {
  wl_zephyr_udp_t *a = CONTAINER_OF(cb, wl_zephyr_udp_t, net_cb);
  if (event == NET_EVENT_IF_DOWN && (a->config.local.sin_addr.s_addr == NET_INADDR_ANY ||
      net_if_ipv4_addr_lookup_by_iface(iface, &a->config.local.sin_addr))) {
    atomic_set(&a->link_lost, 1);
    wl_zephyr_udp_notify(a);
  }
}
#endif

static uint32_t remaining(const wl_zephyr_udp_t *a, uint32_t now) {
  return (int32_t)(now - a->retry_due) >= 0 ? 0U : a->retry_due - now;
}
static wl_err_t open_socket(wl_zephyr_udp_t *a, const wl_zephyr_udp_config_t *c, wl_packet_port_t *port) {
  if (a == NULL || c == NULL || port == NULL || c->clock.now_ms == NULL ||
      c->maximum_datagram_size == 0U || c->maximum_datagram_size > 65507U ||
      c->maximum_datagram_size >= wl_packet_rx_unit_size(port) || c->maximum_tx_datagram_size > 65507U ||
      c->service_budget == 0U ||
      c->service_budget > 16U || c->retry_ms > INT32_MAX)
    return WL_ERR_INVALID_ARG;
  // Initial/reuse storage must be zeroed and previous notifier producers joined.
  if (a->io.opened)
    return WL_ERR_INVALID_STATE;
  const wl_zephyr_udp_config_t saved = *c;
  memset(a, 0, sizeof(*a));
  a->transport.ops = &transport_ops;
  a->config = saved;
  a->port = port;
  if (a->config.maximum_tx_datagram_size == 0U)
    a->config.maximum_tx_datagram_size = saved.maximum_datagram_size;
  if (valid_peer(&saved.peer)) {
    wl_err_t error = wl_zephyr_udp_socket_open(&a->io, &saved.local, &saved.peer);
    a->have_peer = error == WL_OK;
    return error;
  }
  if (saved.learn_peer && !saved.peer.sin_port && !saved.peer.sin_addr.s_addr)
    return wl_zephyr_udp_socket_open_unbound(&a->io, &saved.local);
  return WL_ERR_INVALID_ARG;
}
wl_packet_submit_t wl_zephyr_udp_submit(void *user, const uint8_t *data, size_t length,
                                        wl_packet_token_t token) {
  (void)token;
  wl_zephyr_udp_t *a = user;
  if (a == NULL || !a->io.opened || !a->have_peer || atomic_get(&a->io.stopped) ||
      length > a->config.maximum_tx_datagram_size)
    return WL_PACKET_FAILED;
  if (a->retry_pending && remaining(a, a->config.clock.now_ms(a->config.clock.user_data)))
    return WL_PACKET_BUSY;
  wl_packet_submit_t result = wl_zephyr_udp_socket_send(&a->io, data, length);
  if (result == WL_PACKET_BUSY) {
    a->retry_due = a->config.clock.now_ms(a->config.clock.user_data) +
                   (a->config.retry_ms ? a->config.retry_ms : 1U);
    a->retry_pending = true;
  } else {
    a->retry_pending = false;
    if (result == WL_PACKET_SENT)
      ++a->sent;
    else
      ++a->errors;
  }
  return result;
}
/* Admission replies always go to the sender, never through the TX peer. */
static void reject_session(wl_zephyr_udp_t *a, const struct net_sockaddr_in *source,
                           uint32_t id, wl_err_t reason) {
  uint8_t wire[WL_WIRE_SESSION_FRAME_SIZE + 4U];
  size_t n = WL_WIRE_SESSION_FRAME_SIZE;
  uint8_t *frame = a->framing == WL_NODE_LENGTH16_CRC16 ? wire + 2 : wire;
  if (wl_wire_session_seal(frame, n, WL_WIRE_SESSION_REJECT, id, 0, reason) != WL_OK) return;
  switch (a->framing) {
  case WL_NODE_NATIVE:
    break;
#ifdef CONFIG_WIRELINK_STREAM_LENGTH16_CRC16
  case WL_NODE_LENGTH16_CRC16: {
    wire[0] = (uint8_t)n;
    wire[1] = 0;
    n += 2;
    uint16_t crc = wl_crc16_ccitt_false(wire, n);
    wire[n++] = (uint8_t)(crc >> 8);
    wire[n++] = (uint8_t)crc;
    break;
  }
#endif
#ifdef CONFIG_WIRELINK_STREAM_COBS_CRC16
  case WL_NODE_COBS_CRC16: {
    uint8_t native[WL_WIRE_SESSION_FRAME_SIZE + 2U];
    memcpy(native, frame, n);
    uint16_t crc = wl_crc16_ccitt_false(native, n);
    native[n] = (uint8_t)(crc >> 8);
    native[n + 1] = (uint8_t)crc;
    if (wl_cobs_encode(native, sizeof(native), wire, sizeof(wire) - 1U, &n) != WL_OK) return;
    wire[n++] = 0;
    break;
  }
#endif
  default:
    return;
  }
  if (n <= a->config.maximum_tx_datagram_size &&
      wl_zephyr_udp_socket_send_to(&a->io, wire, n, source) == WL_PACKET_SENT)
    ++a->sent;
}

static bool admit(wl_zephyr_udp_t *a, const struct net_sockaddr_in *source,
                  const uint8_t *data, size_t length) {
  if (a->have_peer && source->sin_port == a->io.peer.sin_port &&
      source->sin_addr.s_addr == a->io.peer.sin_addr.s_addr) return true;
  if (!a->config.learn_peer) return false;
  wl_wire_frame_t frame;
  if (wl_wire_native_none_read(data, length, &frame) != WL_OK) return false;
  if (a->session_server) {
    wl_session_frame_t control;
    wl_rpc_metadata_t rpc;
    bool open = false;
    uint32_t id = 0;
    if (frame.kind == WL_WIRE_SESSION && wl_wire_session_read(&frame, &control) == WL_OK) {
      open = control.op == WL_WIRE_SESSION_OPEN;
      if (open || control.op == WL_WIRE_SESSION_PING) id = control.session;
    } else if (frame.kind == WL_WIRE_RPC_REQ &&
               wl_wire_rpc_read(frame.kind, frame.payload, frame.length, &rpc) == WL_OK) {
      id = rpc.session;
    }
    if (a->have_peer || !open) {
      if (id) reject_session(a, source, id, a->have_peer ? WL_ERR_BUSY : WL_ERR_NOT_CONNECTED);
      return false;
    }
  } else if (a->have_peer) {
    return false;
  }
  a->io.peer = *source;
  a->have_peer = a->peer_learned = true;
  return true;
}

wl_err_t wl_zephyr_udp_service(wl_zephyr_udp_t *a, uint32_t now) {
  if (a == NULL || !a->io.opened)
    return WL_ERR_INVALID_STATE;
  if (atomic_get(&a->io.stopped))
    return WL_ERR_CANCELLED;
  a->more_rx = false;
  if (a->retry_pending && remaining(a, now) == 0U) {
    a->retry_pending = false;
    wl_packet_activity(a->port);
  }
  for (unsigned i = 0U; i < a->config.service_budget; ++i) {
    if (!wl_zephyr_udp_socket_readable(&a->io))
      return WL_OK;
    wl_packet_claim_t claim;
    wl_err_t error =
        wl_packet_rx_claim(a->port, a->config.maximum_datagram_size + 1U, &claim);
    if (error == WL_ERR_WOULD_BLOCK)
      return WL_OK;
    if (error != WL_OK)
      return error;
    size_t length = 0U;
    struct net_sockaddr_in source;
    error = wl_zephyr_udp_socket_receive_from(&a->io, claim.span.data, claim.span.length,
                                              a->config.maximum_datagram_size, &length, &source);
    if (error == WL_OK && a->config.decode &&
        a->config.decode(claim.span.data, length, &length) != WL_OK) error = WL_ERR_BAD_FRAME;
    if (error == WL_OK && length > a->rx_frame_max) error = WL_ERR_FRAME_TOO_LONG;
    if (error == WL_OK && !admit(a, &source, claim.span.data, length)) error = WL_ERR_BAD_FRAME;
    if (error == WL_OK) {
      error = wl_packet_rx_commit(a->port, &claim, length);
      if (error != WL_OK) {
        (void)wl_packet_rx_abort(a->port, &claim);
        return error;
      }
      ++a->received;
    } else {
      (void)wl_packet_rx_abort(a->port, &claim);
      if (error == WL_ERR_NO_DATA)
        return WL_OK;
      if (error == WL_ERR_BAD_FRAME || error == WL_ERR_FRAME_TOO_LONG || error == WL_ERR_CRC ||
          error == WL_ERR_COBS_DECODE)
        ++a->rejected;
      else {
        ++a->errors;
        return error;
      }
    }
  }
  a->more_rx = true;
  return WL_OK;
}
wl_io_readiness_t wl_zephyr_udp_readiness(const wl_zephyr_udp_t *a, uint32_t now) {
  wl_io_readiness_t r = wl_io_readiness_idle();
  if (a == NULL || !a->io.opened || atomic_get(&a->io.stopped))
    return r;
  if (a->more_rx || wl_zephyr_udp_socket_readable(&a->io)) {
    r.runnable = wl_packet_rx_available(a->port);
    r.blocked = !r.runnable;
  }
  if (a->session && atomic_get(&a->link_lost)) r.runnable = true;
  if (a->retry_pending)
    wl_io_readiness_merge(&r, wl_io_readiness_at(remaining(a, now)));
  return r;
}
wl_err_t wl_zephyr_udp_wait(wl_zephyr_udp_t *a, uint32_t maximum) {
  if (a == NULL || !a->io.opened)
    return WL_ERR_INVALID_STATE;
  if (atomic_get(&a->io.stopped))
    return WL_ERR_CANCELLED;
  wl_io_readiness_t r = wl_zephyr_udp_readiness(a, a->config.clock.now_ms(a->config.clock.user_data));
  if (r.runnable)
    return WL_OK;
  if (r.next_deadline_ms < maximum)
    maximum = r.next_deadline_ms;
  return wl_zephyr_udp_socket_wait(&a->io, wl_packet_rx_available(a->port), maximum);
}
void wl_zephyr_udp_notify(void *user) {
  wl_zephyr_udp_t *a = user;
  if (a != NULL && a->io.opened)
    (void)wl_zephyr_udp_socket_notify(&a->io);
}
wl_err_t wl_zephyr_udp_request_stop(wl_zephyr_udp_t *a) {
  return a != NULL ? wl_zephyr_udp_socket_request_stop(&a->io) : WL_ERR_INVALID_ARG;
}
wl_err_t wl_zephyr_udp_close(wl_zephyr_udp_t *a) {
  if (a == NULL)
    return WL_ERR_INVALID_ARG;
  if (!a->io.opened)
    return WL_OK;
#ifdef CONFIG_NET_MGMT_EVENT
  /* Zephyr holds its callback-list mutex throughout dispatch. Removing under
   * that same mutex joins any in-flight notification before closing wake_fd. */
  net_mgmt_del_event_callback(&a->net_cb);
#endif
  wl_packet_stop(a->port);
  return wl_zephyr_udp_socket_close(&a->io);
}
uint16_t wl_zephyr_udp_local_port(const wl_zephyr_udp_t *a) {
  struct net_sockaddr_in address;
  net_socklen_t length = sizeof(address);
  return a != NULL && a->io.opened &&
                 zsock_getsockname(a->io.socket_fd, (struct net_sockaddr *)&address, &length) == 0
             ? net_ntohs(address.sin_port)
             : 0U;
}

static wl_err_t transport_attach(wl_transport_t *transport, const wl_transport_attach_t *info) {
  wl_zephyr_udp_t *adapter = (wl_zephyr_udp_t *)transport;
  wl_zephyr_udp_config_t config = adapter->config;
  if (info->framing == WL_NODE_LENGTH16) return WL_ERR_INVALID_ARG;
  if (info->framing == WL_NODE_LENGTH16_CRC16 && !config.decode) {
#ifdef CONFIG_WIRELINK_STREAM_LENGTH16_CRC16
    config.decode = wl_packet_length16_crc16_decode;
#else
    return WL_ERR_INVALID_ARG;
#endif
  }
  if (info->framing == WL_NODE_COBS_CRC16 && !config.decode) {
#ifdef CONFIG_WIRELINK_STREAM_COBS_CRC16
    config.decode = wl_packet_cobs_crc16_decode;
#else
    return WL_ERR_INVALID_ARG;
#endif
  }
  if (!config.maximum_datagram_size) config.maximum_datagram_size = info->rx_wire_max;
  if (!config.maximum_tx_datagram_size) config.maximum_tx_datagram_size = info->tx_wire_max;
  if (config.maximum_datagram_size > info->rx_wire_max) return WL_ERR_INVALID_ARG;
  wl_err_t error = open_socket(adapter, &config, info->port);
  if (error == WL_OK) {
    adapter->rx_frame_max = info->stream ? info->stream->config.maximum_rx_frame_size
                                         : info->rx_wire_max;
    adapter->session = info->session_role != WL_SESSION_NONE;
    adapter->session_server = info->session_role == WL_SESSION_SERVER;
    adapter->framing = info->framing;
#ifdef CONFIG_NET_MGMT_EVENT
    net_mgmt_init_event_callback(&adapter->net_cb, interface_event, NET_EVENT_IF_DOWN);
    net_mgmt_add_event_callback(&adapter->net_cb);
#endif
  }
  return error;
}

wl_err_t wl_zephyr_udp_set_peer(wl_zephyr_udp_t *a, const struct net_sockaddr_in *peer) {
  if (!a || !a->io.opened || !valid_peer(peer)) return WL_ERR_INVALID_ARG;
  a->io.peer = *peer;
  a->have_peer = true;
  a->peer_learned = a->retry_pending = false;
  wl_packet_activity(a->port);
  return WL_OK;
}

static void transport_reset_peer(wl_transport_t *transport) {
  wl_zephyr_udp_t *a = (wl_zephyr_udp_t *)transport;
  if (!a->io.opened || !a->have_peer || !a->peer_learned) return;
  a->have_peer = a->peer_learned = a->retry_pending = false;
  memset(&a->io.peer, 0, sizeof(a->io.peer));
  wl_packet_borrow_t stale;
  while (wl_packet_rx_borrow(a->port, &stale) == WL_OK)
    (void)wl_packet_rx_release(a->port, &stale);
}

static int transport_take_link_loss(wl_transport_t *transport) {
  return atomic_set(&((wl_zephyr_udp_t *)transport)->link_lost, 0) != 0;
}

static wl_packet_submit_t transport_submit(wl_transport_t *transport, const uint8_t *data,
                                            size_t length, wl_packet_token_t token) {
  return wl_zephyr_udp_submit(transport, data, length, token);
}
static void transport_notify(wl_transport_t *transport) {
  wl_zephyr_udp_notify(transport);
}
static wl_err_t transport_service(wl_transport_t *transport, uint32_t now) {
  return wl_zephyr_udp_service((wl_zephyr_udp_t *)transport, now);
}
static wl_io_readiness_t transport_readiness(const wl_transport_t *transport, uint32_t now) {
  return wl_zephyr_udp_readiness((const wl_zephyr_udp_t *)transport, now);
}
static wl_err_t transport_wait(wl_transport_t *transport, uint32_t maximum_ms) {
  return wl_zephyr_udp_wait((wl_zephyr_udp_t *)transport, maximum_ms);
}
static wl_err_t transport_stop(wl_transport_t *transport) {
  wl_zephyr_udp_t *adapter = (wl_zephyr_udp_t *)transport;
  return wl_zephyr_udp_close(adapter);
}

static const wl_transport_ops_t transport_ops = {
  .attach = transport_attach, .submit = transport_submit, .notify = transport_notify,
  .service = transport_service, .readiness = transport_readiness,
  .wait = transport_wait, .stop = transport_stop,
  .reset_peer = transport_reset_peer, .take_link_loss = transport_take_link_loss,
};

wl_transport_t *wl_zephyr_udp_transport(wl_zephyr_udp_t *adapter,
    const wl_zephyr_udp_config_t *config) {
  if (adapter == NULL || config == NULL) return NULL;
  adapter->transport.ops = &transport_ops;
  adapter->config = *config;
  return &adapter->transport;
}
