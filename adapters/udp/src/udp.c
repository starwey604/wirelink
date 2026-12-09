/* SPDX-License-Identifier: Apache-2.0 */
#include "wirelink/udp.h"
#include "wirelink/cobs.h"
#include "wirelink/crc.h"
#include "wirelink/endpoint.h"
#include <limits.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
typedef SOCKET socket_t;
typedef int socket_len_t;
typedef WSAPOLLFD poll_fd_t;
#define poll_fds WSAPoll
#define close_fd closesocket
#define socket_error() WSAGetLastError()
#define ERR_INTERRUPTED WSAEINTR
#define ERR_NO_BUFFERS WSAENOBUFS
#define ERR_PEER_UNREACHABLE WSAECONNRESET
#define ERR_MESSAGE_SIZE WSAEMSGSIZE
static bool would_block(int err) { return err == WSAEWOULDBLOCK; }
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/eventfd.h>
#endif
typedef int socket_t;
typedef socklen_t socket_len_t;
typedef struct pollfd poll_fd_t;
#define INVALID_SOCKET (-1)
#define poll_fds poll
#define close_fd close
#define socket_error() errno
#define ERR_INTERRUPTED EINTR
#define ERR_NO_BUFFERS ENOBUFS
#define ERR_PEER_UNREACHABLE ECONNREFUSED
#define ERR_MESSAGE_SIZE EMSGSIZE
static bool would_block(int err) { return err == EAGAIN || err == EWOULDBLOCK; }
#endif

#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || \
    defined(__OpenBSD__) || defined(__DragonFly__)
#define UDP_BSD 1
#endif

typedef struct {
  union {
    struct sockaddr_storage storage;
    struct sockaddr addr;
    struct sockaddr_in v4;
    struct sockaddr_in6 v6;
  } u;
  socket_len_t len;
} endpoint_t;

struct wl_udp {
  wl_transport_t transport; /* First member: transport callbacks receive this address. */
  socket_t data_fd, wake_read, wake_write;
  endpoint_t bound, peer;
  wl_packet_port_t *port;
  wl_udp_stats_t stats;
  wl_packet_claim_t rx_claim;
  size_t maximum_datagram_size, maximum_tx_datagram_size, maximum_rx_frame;
  unsigned service_budget;
  wl_err_t (*decode)(uint8_t *, size_t, size_t *);
  uint8_t framing;
  bool started, connected, have_peer, peer_learned, learn_peer, session_server;
  bool verify_source_until_empty, rx_claimed, tx_blocked, more_rx;
  wl_atomic_bool_t waiting, wake;
};

#ifdef _MSC_VER
static __declspec(thread) wl_udp_t *owner_service;
#else
static _Thread_local wl_udp_t *owner_service;
#endif

static bool parse_endpoint(endpoint_t *ep, const char *address, uint16_t port) {
  *ep = (endpoint_t){0};
  if (inet_pton(AF_INET, address, &ep->u.v4.sin_addr) == 1) {
    ep->u.v4.sin_family = AF_INET;
    ep->u.v4.sin_port = htons(port);
    ep->len = sizeof(ep->u.v4);
#ifdef UDP_BSD
    ep->u.v4.sin_len = sizeof(ep->u.v4);
#endif
    return true;
  }

  /* inet_pton parses the address, not the IPv6 zone suffix. */
  const char *zone = strchr(address, '%');
  char literal[INET6_ADDRSTRLEN];
  if (zone) {
    size_t n = (size_t)(zone - address);
    if (n >= sizeof(literal) || !zone[1]) return false;
    memcpy(literal, address, n);
    literal[n] = '\0';
    address = literal;
    ++zone;
  }
  if (inet_pton(AF_INET6, address, &ep->u.v6.sin6_addr) != 1) return false;
  if (zone) {
    uint32_t scope = 0;
#ifndef _WIN32
    if (*zone < '0' || *zone > '9') {
      scope = if_nametoindex(zone);
      if (!scope) return false;
    } else
#endif
    {
      for (; *zone; ++zone) {
        unsigned digit = (unsigned)(*zone - '0');
        if (digit > 9 || scope > (UINT32_MAX - digit) / 10) return false;
        scope = scope * 10 + digit;
      }
    }
    ep->u.v6.sin6_scope_id = scope;
  }
  ep->u.v6.sin6_family = AF_INET6;
  ep->u.v6.sin6_port = htons(port);
  ep->len = sizeof(ep->u.v6);
#ifdef UDP_BSD
  ep->u.v6.sin6_len = sizeof(ep->u.v6);
#endif
  return true;
}

static bool same_endpoint(const endpoint_t *a, const endpoint_t *b) {
  if (a->u.addr.sa_family != b->u.addr.sa_family) return false;
  if (a->u.addr.sa_family == AF_INET)
    return a->u.v4.sin_port == b->u.v4.sin_port &&
           a->u.v4.sin_addr.s_addr == b->u.v4.sin_addr.s_addr;
  return a->u.addr.sa_family == AF_INET6 && a->u.v6.sin6_port == b->u.v6.sin6_port &&
         a->u.v6.sin6_scope_id == b->u.v6.sin6_scope_id &&
         memcmp(&a->u.v6.sin6_addr, &b->u.v6.sin6_addr, sizeof(a->u.v6.sin6_addr)) == 0;
}

static uint16_t endpoint_port(const endpoint_t *ep) {
  return ntohs(ep->u.addr.sa_family == AF_INET ? ep->u.v4.sin_port : ep->u.v6.sin6_port);
}

static int local_endpoint(socket_t fd, endpoint_t *ep) {
  ep->len = sizeof(ep->u.storage);
  return getsockname(fd, &ep->u.addr, &ep->len);
}

static int configure_fd(socket_t fd) {
#ifdef _WIN32
  u_long nonblocking = 1;
  return ioctlsocket(fd, FIONBIO, &nonblocking);
#else
  int flags = fcntl(fd, F_GETFL);
  if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) return -1;
  flags = fcntl(fd, F_GETFD);
  return flags < 0 ? -1 : fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
#endif
}

/* One poll waits for both data and owner notifications. Only Winsock needs
 * a second socket; POSIX poll also accepts eventfd and pipe descriptors. */
static int open_wake(wl_udp_t *udp) {
#ifdef _WIN32
  endpoint_t loopback;
  (void)parse_endpoint(&loopback, "127.0.0.1", 0);
  udp->wake_read = udp->wake_write = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (udp->wake_read == INVALID_SOCKET ||
      bind(udp->wake_read, &loopback.u.addr, loopback.len) < 0 ||
      local_endpoint(udp->wake_read, &loopback) < 0 ||
      connect(udp->wake_read, &loopback.u.addr, loopback.len) < 0)
    return -1;
  return configure_fd(udp->wake_read);
#elif defined(__linux__)
  udp->wake_read = udp->wake_write = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  return udp->wake_read < 0 ? -1 : 0;
#else
  int ends[2];
  if (pipe(ends) < 0) return -1;
  udp->wake_read = ends[0];
  udp->wake_write = ends[1];
  if (configure_fd(ends[0]) < 0) return -1;
  return configure_fd(ends[1]);
#endif
}

static void wake_signal(socket_t fd) {
#ifdef _WIN32
  const char byte = 0;
  (void)send(fd, &byte, 1, 0);
#else
#ifdef __linux__
  const uint64_t one = 1;
#else
  const char one = 1;
#endif
  while (write(fd, &one, sizeof(one)) < 0 && errno == EINTR) {}
  /* A full nonblocking wake channel already wakes the owner. */
#endif
}

static void wake_drain(socket_t fd) {
#ifdef _WIN32
  char bytes[64];
  while (recv(fd, bytes, sizeof(bytes), 0) > 0) {}
#elif defined(__linux__)
  uint64_t count;
  while (read(fd, &count, sizeof(count)) < 0 && errno == EINTR) {}
#else
  char bytes[64];
  ssize_t n;
  do {
    n = read(fd, bytes, sizeof(bytes));
  } while (n > 0 || (n < 0 && errno == EINTR));
#endif
}

static int open_data(wl_udp_t *udp, const endpoint_t *local) {
  udp->data_fd = socket(local->u.addr.sa_family, SOCK_DGRAM, IPPROTO_UDP);
  if (udp->data_fd == INVALID_SOCKET) return -1;
#ifdef _WIN32
  BOOL report = FALSE;
  DWORD returned;
  if (WSAIoctl(udp->data_fd, SIO_UDP_CONNRESET, &report, sizeof(report), NULL, 0,
               &returned, NULL, NULL) == SOCKET_ERROR) return -1;
  if (local->u.addr.sa_family == AF_INET6) {
    DWORD v6_only = 0;
    (void)setsockopt(udp->data_fd, IPPROTO_IPV6, IPV6_V6ONLY,
                     (const char *)&v6_only, sizeof(v6_only));
  }
#endif
  /* Capacity hint for RX bursts: leave a larger system default alone. */
  const int burst = 512 * 1024;
  int current;
  socket_len_t len = sizeof(current);
  if (getsockopt(udp->data_fd, SOL_SOCKET, SO_RCVBUF, (char *)&current, &len) == 0 &&
      current < burst)
    (void)setsockopt(udp->data_fd, SOL_SOCKET, SO_RCVBUF, (const char *)&burst, sizeof(burst));
  if (configure_fd(udp->data_fd) < 0 || bind(udp->data_fd, &local->u.addr, local->len) < 0)
    return -1;
  return local_endpoint(udp->data_fd, &udp->bound);
}

static int disconnect_peer(wl_udp_t *udp) {
  endpoint_t unspec = {0};
#ifdef _WIN32
  unspec.u.addr.sa_family = udp->bound.u.addr.sa_family;
  unspec.len = udp->bound.len;
#else
  unspec.u.addr.sa_family = AF_UNSPEC;
  unspec.len = sizeof(unspec.u.addr);
#ifdef UDP_BSD
  unspec.u.addr.sa_len = sizeof(unspec.u.addr);
#endif
#endif
  if (connect(udp->data_fd, &unspec.u.addr, unspec.len) < 0) {
#ifdef UDP_BSD
    /* BSD may disconnect, then reject the unspecified address. */
    if (errno != EAFNOSUPPORT && errno != EINVAL)
#endif
      return -1;
  }
  udp->connected = false;
  /* Linux may also release an ephemeral port on AF_UNSPEC. */
  endpoint_t local;
  if (local_endpoint(udp->data_fd, &local) < 0) return -1;
  return endpoint_port(&local) ? 0 : bind(udp->data_fd, &udp->bound.u.addr, udp->bound.len);
}

static wl_err_t set_peer(wl_udp_t *udp, const endpoint_t *peer, bool learned) {
  /* Keep a learning session listener unconnected: competing OPENs need an
   * admission reply addressed to their source, not to the incumbent. */
  if (!(learned && udp->session_server) &&
      (!udp->connected || !same_endpoint(&udp->peer, peer))) {
#ifdef UDP_BSD
    if (udp->connected && disconnect_peer(udp) < 0) return WL_ERR_IO;
#endif
    bool connected = connect(udp->data_fd, &peer->u.addr, peer->len) == 0;
    if (!connected && !learned) {
#ifdef UDP_BSD
      if (udp->have_peer) {
        udp->connected = connect(udp->data_fd, &udp->peer.u.addr, udp->peer.len) == 0;
        udp->verify_source_until_empty = udp->connected;
      }
#endif
      return WL_ERR_IO;
    }
    /* A learned source is still usable via sendto after a failed connect.
     * On success, queued datagrams may predate the kernel's source filter. */
    udp->connected = udp->verify_source_until_empty = connected;
  }
  udp->peer = *peer;
  udp->have_peer = true;
  udp->peer_learned = learned;
  udp->tx_blocked = false;
  if (udp->port) wl_packet_activity(udp->port);
  return WL_OK;
}

static void reset_peer(wl_transport_t *transport) {
  wl_udp_t *udp = (wl_udp_t *)transport;
  if (!udp->started || !udp->peer_learned) return;
  if (udp->connected && disconnect_peer(udp) < 0) {
    ++udp->stats.errors;
    return;
  }
  udp->have_peer = udp->peer_learned = udp->verify_source_until_empty = udp->tx_blocked = false;
  /* Committed datagrams have lost their source. An OPEN queued behind CLOSE
   * must not establish a peer we just forgot. */
  wl_packet_borrow_t stale;
  while (wl_packet_rx_borrow(udp->port, &stale) == WL_OK)
    (void)wl_packet_rx_release(udp->port, &stale);
}

static wl_err_t attach(wl_transport_t *transport, const wl_transport_attach_t *info) {
  wl_udp_t *udp = (wl_udp_t *)transport;
  if (udp->started || udp->data_fd == INVALID_SOCKET) return WL_ERR_INVALID_STATE;
  size_t rx = udp->maximum_datagram_size ? udp->maximum_datagram_size : info->rx_wire_max;
  size_t tx = udp->maximum_tx_datagram_size ? udp->maximum_tx_datagram_size : info->tx_wire_max;
  if ((info->stream && !udp->decode) || !info->port || !rx || rx > info->rx_wire_max ||
      rx >= wl_packet_rx_unit_size(info->port) || rx > 65507 || tx > 65507)
    return WL_ERR_INVALID_ARG;
  udp->maximum_rx_frame = info->stream ? info->stream->config.maximum_rx_frame_size : info->rx_wire_max;
  udp->maximum_datagram_size = rx;
  udp->maximum_tx_datagram_size = tx;
  udp->port = info->port;
  udp->session_server = info->session_role == WL_SESSION_SERVER;
  udp->framing = info->framing;
  udp->started = true;
  return WL_OK;
}

static wl_packet_submit_t submit(wl_transport_t *transport, const uint8_t *data, size_t length,
                                 wl_packet_token_t token) {
  wl_udp_t *udp = (wl_udp_t *)transport;
  (void)token;
  if (!data || !length || !udp->started || length > udp->maximum_tx_datagram_size)
    return WL_PACKET_FAILED;
  if (!udp->have_peer) return WL_PACKET_BUSY;
  const char *bytes = (const char *)data;
  const int count = (int)length; /* One UDP datagram: at most 65507 bytes. */
  bool retried = false;
  for (;;) {
    int sent = udp->connected ? (int)send(udp->data_fd, bytes, count, 0)
                              : (int)sendto(udp->data_fd, bytes, count, 0,
                                            &udp->peer.u.addr, udp->peer.len);
    if (sent == count) {
      ++udp->stats.sent;
      udp->tx_blocked = false;
      return WL_PACKET_SENT;
    }
    if (sent < 0) {
      int err = socket_error();
      if (err == ERR_INTERRUPTED) continue;
      if (udp->connected && err == ERR_PEER_UNREACHABLE) {
        /* A prior datagram hit a closed port. Retry once, then drop. */
        if (!retried) {
          retried = true;
          continue;
        }
        udp->tx_blocked = false;
        return WL_PACKET_SENT;
      }
      if (would_block(err) || err == ERR_NO_BUFFERS) {
        udp->tx_blocked = true;
        return WL_PACKET_BUSY;
      }
    }
    ++udp->stats.errors;
    return WL_PACKET_FAILED;
  }
}

static void reject_rx(wl_udp_t *udp) {
  (void)wl_packet_rx_abort(udp->port, &udp->rx_claim);
  udp->rx_claimed = false;
  ++udp->stats.rejected;
}

static void reject_session(wl_udp_t *udp, const endpoint_t *source, uint32_t id, wl_err_t reason) {
  enum { size = WL_WIRE_SESSION_FRAME_SIZE };
  uint8_t native[size + 2], wire[size + 4];
  (void)wl_wire_session_seal(native, size, WL_WIRE_SESSION_REJECT, id, 0, reason);
  const uint8_t *data = native;
  size_t n = size;
  if (udp->framing == WL_NODE_COBS_CRC16) {
    const uint16_t crc = wl_crc16_ccitt_false(native, size);
    native[size] = (uint8_t)(crc >> 8);
    native[size + 1] = (uint8_t)crc;
    if (wl_cobs_encode(native, sizeof(native), wire, sizeof(wire) - 1, &n) != WL_OK) return;
    wire[n++] = 0;
    data = wire;
  } else if (udp->framing == WL_NODE_LENGTH16 || udp->framing == WL_NODE_LENGTH16_CRC16) {
    wire[0] = size;
    wire[1] = 0;
    memcpy(wire + 2, native, size);
    data = wire;
    n += 2;
    if (udp->framing == WL_NODE_LENGTH16_CRC16) {
      const uint16_t crc = wl_crc16_ccitt_false(wire, n);
      wire[n++] = (uint8_t)(crc >> 8);
      wire[n++] = (uint8_t)crc;
    }
  }
  if (n <= udp->maximum_tx_datagram_size &&
      sendto(udp->data_fd, (const char *)data, (int)n, 0, &source->u.addr, source->len) == (int)n)
    ++udp->stats.sent;
}

static wl_err_t publish_rx(wl_udp_t *udp, size_t received, const endpoint_t *source) {
  uint8_t *data = udp->rx_claim.span.data;
  if (udp->decode &&
      (udp->decode(data, received, &received) != WL_OK || received > udp->maximum_rx_frame)) {
    reject_rx(udp);
    return WL_OK;
  }
  if (udp->session_server && udp->learn_peer && source &&
      (!udp->have_peer || !same_endpoint(source, &udp->peer))) {
    wl_wire_frame_t frame;
    wl_session_frame_t control;
    wl_rpc_metadata_t rpc;
    uint32_t id = 0;
    bool open = false;
    if (wl_wire_frame_read(data, received, &frame) == WL_OK) {
      if (frame.kind == WL_WIRE_SESSION && wl_wire_session_read(&frame, &control) == WL_OK) {
        open = control.op == WL_WIRE_SESSION_OPEN;
        if (open || control.op == WL_WIRE_SESSION_PING) id = control.session;
      } else if (frame.kind == WL_WIRE_RPC_REQ &&
                 wl_wire_rpc_read(frame.kind, frame.payload, frame.length, &rpc) == WL_OK) {
        id = rpc.session;
      }
    }
    if (udp->have_peer || !open) {
      if (id) reject_session(udp, source, id, udp->have_peer ? WL_ERR_BUSY : WL_ERR_NOT_CONNECTED);
      reject_rx(udp);
      return WL_OK;
    }
  }
  if (!udp->have_peer) {
    wl_wire_frame_t frame;
    if (!udp->learn_peer || !source || wl_wire_native_none_read(data, received, &frame) != WL_OK) {
      reject_rx(udp);
      return WL_OK;
    }
    (void)set_peer(udp, source, true);
  }
  wl_err_t result = wl_packet_rx_commit(udp->port, &udp->rx_claim, received);
  udp->rx_claimed = false;
  if (result != WL_OK) {
    (void)wl_packet_rx_abort(udp->port, &udp->rx_claim);
    return result;
  }
  ++udp->stats.received;
  return WL_OK;
}

static wl_err_t service_rx(wl_udp_t *udp) {
  udp->more_rx = false;
  for (unsigned n = 0; n < udp->service_budget; ++n) {
    if (!udp->rx_claimed) {
      wl_err_t result = wl_packet_rx_claim(udp->port, udp->maximum_datagram_size + 1, &udp->rx_claim);
      if (result == WL_ERR_WOULD_BLOCK) {
        udp->more_rx = true; /* Retry once a unit is released. */
        return WL_OK;
      }
      if (result != WL_OK) return result;
      udp->rx_claimed = true;
    }
    bool check_source = !udp->connected || udp->verify_source_until_empty;
    endpoint_t source;
    char *bytes = (char *)udp->rx_claim.span.data;
    int capacity = (int)(udp->maximum_datagram_size + 1);
    int received, err;
    do {
      if (check_source) {
        source.len = sizeof(source.u.storage);
        received = (int)recvfrom(udp->data_fd, bytes, capacity, 0, &source.u.addr, &source.len);
      } else {
        received = (int)recv(udp->data_fd, bytes, capacity, 0);
      }
      err = received < 0 ? socket_error() : 0;
    } while (err == ERR_INTERRUPTED);
    if (would_block(err)) {
      udp->verify_source_until_empty = false;
      return WL_OK; /* Keep the idle RX reservation. */
    }
    if (udp->connected && err == ERR_PEER_UNREACHABLE) continue; /* Bounded by service_budget. */
    if (err && err != ERR_MESSAGE_SIZE) {
      (void)wl_packet_rx_abort(udp->port, &udp->rx_claim);
      udp->rx_claimed = false;
      ++udp->stats.errors;
      return WL_ERR_IO;
    }
    if (received <= 0 || (size_t)received > udp->maximum_datagram_size ||
        (check_source && udp->have_peer && !same_endpoint(&source, &udp->peer) &&
         !(udp->session_server && udp->peer_learned))) {
      reject_rx(udp);
      continue;
    }
    wl_err_t result = publish_rx(udp, (size_t)received, check_source ? &source : NULL);
    if (result != WL_OK) return result;
  }
  udp->more_rx = true;
  return WL_OK;
}

static wl_err_t service(wl_transport_t *transport, uint32_t now_ms) {
  wl_udp_t *udp = (wl_udp_t *)transport;
  (void)now_ms;
  if (!udp->started) return WL_ERR_INVALID_STATE;
  wl_udp_t *previous = owner_service;
  owner_service = udp;
  wl_err_t result = service_rx(udp);
  owner_service = previous;
  return result;
}

static bool ready(const wl_udp_t *udp) {
  return udp->started && udp->more_rx && (udp->rx_claimed || wl_packet_rx_available(udp->port));
}

static wl_io_readiness_t readiness(const wl_transport_t *transport, uint32_t now_ms) {
  (void)now_ms;
  return wl_io_readiness_at(ready((const wl_udp_t *)transport) ? 0U : UINT32_MAX);
}

static void notify(wl_transport_t *transport) {
  wl_udp_t *udp = (wl_udp_t *)transport;
  if (owner_service == udp) return;
  atomic_store_explicit(&udp->wake, true, memory_order_seq_cst);
  if (atomic_load_explicit(&udp->waiting, memory_order_seq_cst)) wake_signal(udp->wake_write);
}

static wl_err_t wait_for_activity(wl_transport_t *transport, uint32_t maximum) {
  wl_udp_t *udp = (wl_udp_t *)transport;
  if (!udp->started) return WL_ERR_INVALID_STATE;
  if (ready(udp)) return WL_OK;
  poll_fd_t fds[2] = {{0}};
  fds[0].fd = udp->wake_read;
  fds[0].events = POLLIN;
  fds[1].fd = udp->data_fd;
  if (udp->rx_claimed || wl_packet_rx_available(udp->port)) fds[1].events = POLLIN;
  if (udp->tx_blocked) fds[1].events |= POLLOUT;
  unsigned count = fds[1].events ? 2U : 1U;
  int timeout = maximum == UINT32_MAX ? -1 : maximum > INT_MAX ? INT_MAX : (int)maximum;
  /* Dekker pairing: either notify sees waiting, or we consume its latch
   * before blocking. A notification arriving during poll is consumed below. */
  atomic_store_explicit(&udp->waiting, true, memory_order_seq_cst);
  bool woken = atomic_exchange_explicit(&udp->wake, false, memory_order_seq_cst);
  int polled = woken ? 0 : poll_fds(fds, count, timeout);
  int err = polled < 0 ? socket_error() : 0;
  atomic_store_explicit(&udp->waiting, false, memory_order_release);
  if (err && err != ERR_INTERRUPTED) return WL_ERR_IO;
  if (polled > 0 && fds[0].revents) wake_drain(udp->wake_read);
  if (!woken) woken = atomic_exchange_explicit(&udp->wake, false, memory_order_acq_rel);
  bool io_ready = polled > 0 && count == 2 && fds[1].revents;
  if (!woken && !io_ready) return polled < 0 ? WL_OK : WL_ERR_NO_DATA;
  if (io_ready) udp->more_rx = true;
  if (udp->tx_blocked) {
    udp->tx_blocked = false;
    wl_packet_activity(udp->port);
  }
  return WL_OK;
}

static wl_err_t stop(wl_transport_t *transport) {
  wl_udp_t *udp = (wl_udp_t *)transport;
  if (!udp->started) return WL_OK;
  udp->started = false;
  if (udp->rx_claimed) {
    (void)wl_packet_rx_abort(udp->port, &udp->rx_claim);
    udp->rx_claimed = false;
  }
  udp->port = NULL;
  notify(transport);
  close_fd(udp->data_fd);
  udp->data_fd = INVALID_SOCKET;
  return WL_OK;
}

static const wl_transport_ops_t udp_ops = {
  .attach = attach, .submit = submit, .notify = notify, .service = service,
  .readiness = readiness, .wait = wait_for_activity, .stop = stop, .reset_peer = reset_peer
};

wl_err_t wl_udp_open(wl_udp_t **out, const wl_udp_config_t *config, int *os_error) {
  if (os_error) *os_error = 0;
  if (!out) return WL_ERR_INVALID_ARG;
  *out = NULL;
  if (!config || config->maximum_datagram_size > 65507 || config->maximum_tx_datagram_size > 65507 ||
      config->service_budget > 16 || (config->peer_address == NULL) != (config->peer_port == 0))
    return WL_ERR_INVALID_ARG;

  wl_udp_t *udp = calloc(1, sizeof(*udp));
  if (!udp) return WL_ERR_NO_MEM;
#ifdef _WIN32
  WSADATA wsa;
  int err = WSAStartup(MAKEWORD(2, 2), &wsa);
  if (err) {
    if (os_error) *os_error = err;
    free(udp);
    return WL_ERR_IO;
  }
#endif
  udp->transport.ops = &udp_ops;
  udp->data_fd = udp->wake_read = udp->wake_write = INVALID_SOCKET;
  atomic_init(&udp->wake, false);
  atomic_init(&udp->waiting, false);
  endpoint_t local, peer;
  if (!parse_endpoint(&local, config->bind_address ? config->bind_address : "0.0.0.0", config->bind_port) ||
      (config->peer_address && (!parse_endpoint(&peer, config->peer_address, config->peer_port) ||
                                peer.u.addr.sa_family != local.u.addr.sa_family))) {
    wl_udp_close(udp);
    return WL_ERR_INVALID_ARG;
  }
  if (open_data(udp, &local) < 0 || open_wake(udp) < 0 ||
      (config->peer_address && set_peer(udp, &peer, false) != WL_OK)) {
    if (os_error) *os_error = socket_error();
    wl_udp_close(udp);
    return WL_ERR_IO;
  }
  udp->maximum_datagram_size = config->maximum_datagram_size;
  udp->maximum_tx_datagram_size = config->maximum_tx_datagram_size;
  udp->service_budget = config->service_budget ? config->service_budget : 8;
  udp->learn_peer = config->learn_peer;
  udp->decode = config->decode;
  *out = udp;
  return WL_OK;
}

wl_transport_t *wl_udp_transport(wl_udp_t *udp) { return udp ? &udp->transport : NULL; }

void wl_udp_close(wl_udp_t *udp) {
  if (!udp) return;
  if (udp->data_fd != INVALID_SOCKET) close_fd(udp->data_fd);
  if (udp->wake_write != INVALID_SOCKET && udp->wake_write != udp->wake_read) close_fd(udp->wake_write);
  if (udp->wake_read != INVALID_SOCKET) close_fd(udp->wake_read);
#ifdef _WIN32
  WSACleanup();
#endif
  free(udp);
}

wl_err_t wl_udp_set_peer(wl_udp_t *udp, const char *address, uint16_t port) {
  if (!udp || !address || !port) return WL_ERR_INVALID_ARG;
  if (udp->data_fd == INVALID_SOCKET) return WL_ERR_INVALID_STATE;
  endpoint_t peer;
  if (!parse_endpoint(&peer, address, port) || peer.u.addr.sa_family != udp->bound.u.addr.sa_family)
    return WL_ERR_INVALID_ARG;
  return set_peer(udp, &peer, false);
}

uint16_t wl_udp_local_port(const wl_udp_t *udp) {
  endpoint_t local;
  return udp && udp->data_fd != INVALID_SOCKET && local_endpoint(udp->data_fd, &local) == 0
             ? endpoint_port(&local) : 0;
}

wl_udp_stats_t wl_udp_stats(const wl_udp_t *udp) { return udp ? udp->stats : (wl_udp_stats_t){0}; }
