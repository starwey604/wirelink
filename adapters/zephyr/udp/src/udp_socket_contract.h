/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WIRELINK_ZEPHYR_UDP_SOCKET_CONTRACT_H_
#define WIRELINK_ZEPHYR_UDP_SOCKET_CONTRACT_H_

/* M0 private building block, not an installed/public adapter API.
 * One owner performs open/receive/send/wait/close. Producer THREADS may notify
 * or request_stop while open, but must join before close or storage reuse.
 * No function parses Wirelink frames or dispatches application callbacks. */
#include "wirelink/zephyr/udp_socket.h"
#include "wirelink/packet_port.h"
#include <zephyr/net/socket.h>

typedef wl_zephyr_udp_socket_state_t wl_zephyr_udp_socket_t;

#define WL_ZEPHYR_UDP_SOCKET_INITIALIZER {.socket_fd = -1, .wake_fd = -1}

/* Fixed IPv4 peer. Local port zero selects an ephemeral port. */
wl_err_t wl_zephyr_udp_socket_open(wl_zephyr_udp_socket_t *io, const struct net_sockaddr_in *local,
                                   const struct net_sockaddr_in *peer);
/* Idempotent; owner only, AFTER all notifying/stopping threads have joined. */
wl_err_t wl_zephyr_udp_socket_close(wl_zephyr_udp_socket_t *io);
wl_err_t wl_zephyr_udp_socket_notify(wl_zephyr_udp_socket_t *io);
wl_err_t wl_zephyr_udp_socket_request_stop(wl_zephyr_udp_socket_t *io);
/* receive_ready=false masks level-triggered RX while core slots are full.
 * UINT32_MAX means unbounded. Temporary TX pressure is NOT a POLLOUT loop:
 * the future adapter supplies a bounded retry deadline through maximum_ms. */
/* Owner-only level query; does not consume packets or wake notifications. */
bool wl_zephyr_udp_socket_readable(const wl_zephyr_udp_socket_t *io);
wl_err_t wl_zephyr_udp_socket_wait(wl_zephyr_udp_socket_t *io, bool receive_ready,
                                   uint32_t maximum_ms);
/* Receive directly into caller's claim, with ONE guard byte past maximum_frame.
 * Only WL_OK publishes a length. All other outcomes require claim abort.
 * Empty/foreign packets: BAD_FRAME; oversized/truncated: FRAME_TOO_LONG.
 * This function consumes at most one datagram, including rejected packets. */
wl_err_t wl_zephyr_udp_socket_receive(wl_zephyr_udp_socket_t *io, uint8_t *buffer, size_t capacity,
                                      size_t maximum_frame, size_t *received);
/* SENT means the socket accepted the entire datagram, NOT MAC completion or
 * peer receipt. Never retain buffer or create an adapter-side retry queue. */
wl_packet_submit_t wl_zephyr_udp_socket_send(wl_zephyr_udp_socket_t *io, const uint8_t *buffer,
                                             size_t length);
/* Owner-only, source-aware operations for adapter admission. */
wl_err_t wl_zephyr_udp_socket_open_unbound(wl_zephyr_udp_socket_t *io,
                                           const struct net_sockaddr_in *local);
wl_err_t wl_zephyr_udp_socket_receive_from(wl_zephyr_udp_socket_t *io, uint8_t *buffer,
    size_t capacity, size_t maximum_frame, size_t *received, struct net_sockaddr_in *source);
wl_packet_submit_t wl_zephyr_udp_socket_send_to(wl_zephyr_udp_socket_t *io,
    const uint8_t *buffer, size_t length, const struct net_sockaddr_in *destination);
/* Pure syscall-result classification, shared with deterministic error tests. */
wl_packet_submit_t wl_zephyr_udp_socket_classify_send(ssize_t result, size_t length,
                                                      int socket_error);

#endif
