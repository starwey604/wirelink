/* SPDX-License-Identifier: ISC */
#include "wirelink/udp.h"
#include "wirelink/node.h"
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <source_location>
#include <thread>

struct Peer {
  wl_node_t node{};
  wl_packet_rx_meta_t rx_meta[WL_PACKET_RX_SLOTS];
  wl_packet_stream_t stream{};
  uint8_t rx[2][256]{}, tx_wire[256]{};
  wl_udp_t *udp{};
  wl_transport_t *transport{};
  wl_endpoint_session_t session{};
  wl_session_close_reason_t reason{};
  explicit Peer(const wl_udp_config_t &config, uint8_t role = WL_SESSION_NONE) {
    assert(wl_udp_open(&udp, &config, nullptr) == WL_OK && wl_udp_local_port(udp));
    transport = wl_udp_transport(udp);
    wl_node_layout_t layout{};
    layout.rx_meta = rx_meta;
    layout.rx_storage = &rx[0][0];
    layout.rx_storage_size = sizeof(rx);
    layout.rx_frame_max = 200;
    layout.rx_wire_max = 200;
    layout.tx_frame_max = 250;
    layout.tx_wire_max = 250;
    layout.has_tx = 1;
    if (role != WL_SESSION_NONE) {
      layout.session = &session;
      layout.session_config = {role, 100, nullptr,
          [](void *p, uint32_t, wl_session_close_reason_t r) { static_cast<Peer *>(p)->reason = r; },
          this, &wl_endpoint_session_ops};
    }
    static const wl_node_stream_ops_t cobs_ops{
      wl_packet_stream_cobs_crc16_init, wl_packet_stream_cobs_crc16_submit,
      wl_packet_stream_cobs_crc16_feed, wl_packet_stream_abort_rx, wl_packet_stream_notify,
      WL_NODE_COBS_CRC16
    };
    static const wl_node_stream_ops_t length_crc_ops{
      wl_packet_stream_length16_crc16_init, wl_packet_stream_length16_crc16_submit,
      wl_packet_stream_length16_crc16_feed, wl_packet_stream_abort_rx, wl_packet_stream_notify,
      WL_NODE_LENGTH16_CRC16
    };
    if (config.decode) {
      const bool cobs = config.decode == wl_packet_cobs_crc16_decode;
      const auto bound = cobs ? wl_packet_stream_cobs_crc16_bound : wl_packet_stream_length16_crc16_bound;
      layout.stream = &stream;
      layout.stream_ops = cobs ? &cobs_ops : &length_crc_ops;
      layout.stream_tx_wire = {tx_wire, sizeof(tx_wire)};
      const auto rx_bound = bound(layout.rx_frame_max);
      const auto tx_bound = bound(layout.tx_frame_max);
      assert(rx_bound <= sizeof(rx[0]) && tx_bound <= sizeof(tx_wire));
      layout.rx_wire_max = static_cast<uint16_t>(rx_bound);
      layout.tx_wire_max = static_cast<uint16_t>(tx_bound);
    }
    assert(wl_node_bind_transport(&node, &layout, transport) == WL_OK);
  }
  ~Peer() {
    assert(wl_node_close(&node, 0) == WL_OK && wl_node_quiescent(&node));
    wl_udp_close(udp);
  }
  wl_err_t service() { return transport->ops->service(transport, 0); }
  void notify() { transport->ops->notify(transport); }
  wl_err_t wait_for_activity(std::chrono::milliseconds limit) {
    return transport->ops->wait(transport, static_cast<uint32_t>(limit.count()));
  }
  bool ready() { return transport->ops->readiness(transport, 0).runnable != 0; }
  wl_udp_stats_t stats() const { return wl_udp_stats(udp); }
  void connect(Peer &other) {
    assert(wl_udp_set_peer(udp, "127.0.0.1", wl_udp_local_port(other.udp)) == WL_OK);
  }
};
// Activity includes configuration/resource notifications, not just datagrams.
// Keep servicing until the observable receive condition, with one real deadline.
template <typename Predicate>
static void service_until(Peer &adapter, Predicate done) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  for (;;) {
    assert(adapter.service() == WL_OK);
    if (done()) return;
    const auto now = std::chrono::steady_clock::now();
    assert(now < deadline);
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
    const auto status = adapter.wait_for_activity(remaining);
    assert(status == WL_OK || status == WL_ERR_NO_DATA);
  }
}
// Give each datagram a tag so a stale or foreign payload cannot satisfy a receive.
static void send_tag(Peer &from, uint8_t tag) {
  const uint8_t frame[] = {0x57, 0, 8, 0, tag};
  wl_packet_token_t token{};
  assert(wl_packet_tx_submit(&from.node.port, frame, sizeof(frame), &token) == WL_OK);
  assert(wl_packet_tx_take(&from.node.port, &token) & WL_PACKET_DRAINED);
}

static void receive_tag(Peer &to, uint8_t tag,
                        std::source_location caller = std::source_location::current()) {
  auto *port = &to.node.port;
  service_until(to, [&] { return wl_packet_rx_ready(port); });
  wl_packet_borrow_t borrow{};
  assert(wl_packet_rx_borrow(port, &borrow) == WL_OK);
  if (borrow.length != 5 || borrow.data[4] != tag) {
    std::fprintf(stderr, "%s:%u: received length=%zu tag=%d (-1 if absent), expected tag=%u\n",
                 caller.file_name(), static_cast<unsigned>(caller.line()), borrow.length,
                 borrow.length >= 5 ? borrow.data[4] : -1, static_cast<unsigned>(tag));
  }
  assert(borrow.length == 5 && borrow.data[4] == tag);
  assert(wl_packet_rx_release(port, &borrow) == WL_OK);
}

static void ipv6_peers() {
  wl_udp_config_t config{};
  config.peer_address = "::1";
  config.peer_port = 7;
  wl_udp_t *bad = nullptr;
  int os_error = -1;
  // The default bind is IPv4, even if the configured peer is IPv6.
  assert(wl_udp_open(&bad, &config, &os_error) == WL_ERR_INVALID_ARG && !bad && os_error == 0);
  config.bind_address = "::1";
  config.peer_address = nullptr;
  config.peer_port = 0;
  config.learn_peer = true;
  Peer listener(config);
  config.learn_peer = false;
  config.peer_address = "::1";
  config.peer_port = wl_udp_local_port(listener.udp);
  Peer client(config);
  assert(wl_udp_set_peer(client.udp, "127.0.0.1", config.peer_port) == WL_ERR_INVALID_ARG);
  send_tag(client, 1);
  receive_tag(listener, 1);
  send_tag(listener, 2);
  receive_tag(client, 2);
}

static void late_start_and_restart(wl_udp_config_t config) {
  using namespace std::chrono_literals;
  wl_udp_t *reservation = nullptr;
  assert(wl_udp_open(&reservation, &config, nullptr) == WL_OK);
  config.peer_address = config.bind_address;
  config.peer_port = wl_udp_local_port(reservation);
  Peer client(config);
  wl_udp_close(reservation);
  config.bind_port = config.peer_port;
  config.peer_port = wl_udp_local_port(client.udp);

  for (unsigned start = 0; start < 2; ++start) {
    send_tag(client, 1);
    const auto wake = client.wait_for_activity(2ms); // ICMP or timeout.
    assert(wake == WL_OK || wake == WL_ERR_NO_DATA);
    assert(client.service() == WL_OK);
    assert(client.wait_for_activity(2ms) == WL_ERR_NO_DATA);
    send_tag(client, 2); // Leave any ICMP pending for the next send.
    const auto pending = client.wait_for_activity(20ms);
    assert(pending == WL_OK || pending == WL_ERR_NO_DATA);
    Peer server(config);
    send_tag(client, 3);
    receive_tag(server, 3);
    send_tag(server, 4);
    receive_tag(client, 4);
    assert(client.stats().errors == 0 && server.stats().errors == 0);
  }
}

static void peer_selection(wl_udp_config_t config) {
  using namespace std::chrono_literals;
  Peer a(config), b(config), c(config);
  a.connect(b);
  c.connect(b);
  send_tag(c, 1);
  service_until(b, [&] { return b.stats().rejected == 1; }); // No peer, learning off.
  send_tag(a, 2);
  assert(b.wait_for_activity(100ms) == WL_OK);
  b.connect(a);
  receive_tag(b, 2); // From the new peer, but queued before connect.

  (void)b.wait_for_activity(0ms); // Consume the peer-change notification before waiting for tag 3.
  send_tag(a, 3);
  assert(b.wait_for_activity(100ms) == WL_OK);
  b.connect(c);
  assert(b.service() == WL_OK && !wl_packet_rx_ready(&b.node.port));
#if defined(__linux__)
  assert(b.stats().rejected == 2); // Linux retains the old peer's queued datagram.
#endif
  send_tag(c, 4);
  receive_tag(b, 4);
#if defined(__linux__)
  // SO_BROADCAST is off: a failed connect must leave the current peer usable.
  assert(wl_udp_set_peer(b.udp, "255.255.255.255", wl_udp_local_port(a.udp)) == WL_ERR_IO);
  send_tag(b, 8);
  receive_tag(c, 8);
#endif

  config.learn_peer = true;
  Peer learner(config);
  a.connect(learner);
  c.connect(learner);
  send_tag(a, 5);
  assert(learner.wait_for_activity(100ms) == WL_OK);
  send_tag(c, 6);
  receive_tag(learner, 5);
  assert(learner.service() == WL_OK && !wl_packet_rx_ready(&learner.node.port));
  send_tag(learner, 7);
  receive_tag(a, 7);
}

static void session_peers(wl_udp_config_t config, bool graceful, bool pin) {
  config.learn_peer = true;
  Peer server(config, WL_SESSION_SERVER);
  config.learn_peer = false;
  config.peer_address = config.bind_address;
  config.peer_port = wl_udp_local_port(server.udp);
  Peer a(config, WL_SESSION_CLIENT), b(config, WL_SESSION_CLIENT);
  assert(wl_udp_local_port(a.udp) != wl_udp_local_port(b.udp));
  auto handshake = [&](Peer &client, uint32_t now) {
    assert(wl_node_step(&client.node, now) == WL_OK);
    service_until(server, [&] { return wl_packet_rx_ready(&server.node.port); });
    assert(wl_node_step(&server.node, now) == WL_OK);
    service_until(client, [&] { return wl_packet_rx_ready(&client.node.port); });
    assert(wl_node_step(&client.node, now) == WL_OK);
    assert(wl_node_session_state(&client.node) == WL_SESSION_ACTIVE);
    send_tag(server, 7);
    receive_tag(client, 7);
  };
  handshake(a, 1);
  if (!pin) {
    assert(wl_node_step(&b.node, 1) == WL_OK);
    service_until(server, [&] { return server.stats().rejected != 0; });
    service_until(b, [&] { return wl_packet_rx_ready(&b.node.port); });
    assert(wl_node_step(&b.node, 1) == WL_OK && wl_node_session_reject_status(&b.node) == WL_ERR_BUSY);
  }
  if (pin) server.connect(a); // Promote even the same learned address to explicit.
  if (graceful) {
    assert(wl_node_session_close(&a.node) == WL_OK && wl_node_step(&a.node, 1) == WL_OK);
    service_until(server, [&] { return wl_packet_rx_ready(&server.node.port); });
    if (!pin) {
      // Reordered OPEN from the departing socket is already in the RX ring.
      uint8_t open[WL_WIRE_SESSION_FRAME_SIZE];
      assert(wl_wire_session_seal(open, sizeof(open), WL_WIRE_SESSION_OPEN, a.node.port.config.instance,
                                  100, 0) == WL_OK);
      wl_packet_token_t token{};
      assert(wl_packet_tx_submit(&a.node.port, open, sizeof(open), &token) == WL_OK);
      assert(wl_packet_tx_take(&a.node.port, &token) & WL_PACKET_DRAINED);
      service_until(server, [&] { return server.stats().received == 3; });
    }
  }
  assert(wl_node_step(&server.node, graceful ? 1 : 101) == WL_OK);
  assert(server.reason == (graceful ? WL_SESSION_CLOSE_PEER : WL_SESSION_CLOSE_TIMEOUT));
  if (pin) {
    send_tag(server, 8);
    receive_tag(a, 8);
  } else handshake(b, 102);
}

int main() {
  using namespace std::chrono_literals;
  wl_udp_config_t config{};
  config.bind_address = "127.0.0.1";
  wl_udp_t *bad = nullptr;
  int os_error = -1;
  config.peer_port = 7;
  assert(wl_udp_open(&bad, &config, &os_error) == WL_ERR_INVALID_ARG && !bad && os_error == 0);
  config.peer_address = "invalid";
  assert(wl_udp_open(&bad, &config, nullptr) == WL_ERR_INVALID_ARG && !bad);
  config.peer_address = nullptr;
  config.peer_port = 0;
  ipv6_peers();
  late_start_and_restart(config);
  peer_selection(config);
  session_peers(config, false, false);
  session_peers(config, true, false);
  session_peers(config, true, true);
  Peer aa(config), bb(config), cc(config);
  config.bind_port = wl_udp_local_port(aa.udp);
  assert(wl_udp_open(&bad, &config, &os_error) == WL_ERR_IO && !bad && os_error);
  config.bind_port = 0;
  aa.connect(bb); bb.connect(aa); cc.connect(bb);
  auto *a = &aa.node.port, *b = &bb.node.port, *c = &cc.node.port;
  uint8_t message[] = {0x57, 0, 8, 0, 1, 2, 3};
  wl_packet_token_t token{};
  // A latched wake must not be mistaken for receipt (even on synchronous
  // loopback implementations). No sender has submitted a datagram yet.
  bb.notify();
  assert(bb.wait_for_activity(100ms) == WL_OK);
  assert(bb.service() == WL_OK && !wl_packet_rx_ready(b) && bb.stats().received == 0);
  // The kernel filters datagrams from a foreign source.
  assert(wl_packet_tx_submit(c, message, sizeof(message), &token) == WL_OK);
  (void)wl_packet_tx_take(c, &token);
  assert(bb.service() == WL_OK && !wl_packet_rx_ready(b));
  assert(bb.stats().received == 0 && bb.stats().rejected == 0);
  // Two RX units and a retained borrow block a third datagram until release.
  for (unsigned i = 0; i < 3; ++i) {
    assert(wl_packet_tx_submit(a, message, sizeof(message), &token) == WL_OK);
    (void)wl_packet_tx_take(a, &token);
  }
  service_until(bb, [&] { return bb.stats().received == 2; });
  wl_packet_borrow_t borrow{};
  assert(wl_packet_rx_borrow(b, &borrow) == WL_OK && borrow.length == sizeof(message));
  assert(!std::memcmp(borrow.data, message, sizeof(message)) && !bb.ready());
  assert(bb.service() == WL_OK && borrow.data[4] == 1);
  assert(wl_packet_rx_release(b, &borrow) == WL_OK);
  service_until(bb, [&] { return bb.stats().received == 3; });
  for (unsigned i = 0; i < 2; ++i) {
    assert(wl_packet_rx_borrow(b, &borrow) == WL_OK);
    assert(wl_packet_rx_release(b, &borrow) == WL_OK);
  }
  assert(bb.stats().received == 3);
  // Drain old latches; an idle receive reservation must not wake itself forever.
  assert(bb.service() == WL_OK);
  for (unsigned i = 0; i < 3; ++i)
    (void)bb.wait_for_activity(0ms);
  assert(bb.service() == WL_OK && bb.wait_for_activity(2ms) == WL_ERR_NO_DATA);
  bb.notify();
  assert(bb.wait_for_activity(100ms) == WL_OK);
  assert(bb.service() == WL_OK);
  assert(bb.wait_for_activity(2ms) == WL_ERR_NO_DATA);
  std::thread producer([&] {
    std::this_thread::sleep_for(5ms);
    bb.notify();
  });
  assert(bb.wait_for_activity(100ms) == WL_OK);
  producer.join();
  // Independent RX and TX limits let this sender submit a frame above its RX maximum.
  uint8_t large[235]{};
  assert(wl_packet_tx_submit(a, large, sizeof(large), &token) == WL_OK);
  assert(wl_packet_tx_take(a, &token) & WL_PACKET_DRAINED);
  service_until(bb, [&] { return bb.stats().rejected == 1; });

  config.decode = wl_packet_length16_crc16_decode;
  session_peers(config, true, false);
  config.decode = wl_packet_cobs_crc16_decode;
  session_peers(config, true, false);
  Peer ab(config), ba(config);
  ab.connect(ba); ba.connect(ab);
  a = &ab.node.port; b = &ba.node.port;
  assert(wl_packet_tx_submit(a, message, sizeof(message), &token) == WL_OK);
  (void)wl_packet_tx_take(a, &token);
  service_until(ba, [&] { return ba.stats().received == 1; });
  assert(wl_packet_rx_borrow(b, &borrow) == WL_OK && borrow.length == sizeof(message));
  assert(!std::memcmp(borrow.data, message, sizeof(message)));
  assert(wl_packet_rx_release(b, &borrow) == WL_OK);
}
