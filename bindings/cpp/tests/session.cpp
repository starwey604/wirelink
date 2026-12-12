/* SPDX-License-Identifier: Apache-2.0 */
#include "wirelink/cpp/session.hpp"
#include "wirelink/udp.h"
#include "wirelink/host/executor.hpp"
#include "probe.h"
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <cstdio>
#include <new>
#include <thread>
#include <vector>
#ifdef WL_TEST_SERIAL
#include "wirelink/cpp/serial.hpp"
#include "serial_echo.h"
#include <poll.h>
#include <unistd.h>
#ifdef __APPLE__
#include <util.h>
#else
#include <pty.h>
#endif
#endif
#ifdef WL_TEST_USB
#include "wirelink/cpp/usb_bulk.hpp"
#endif
using namespace std::chrono_literals;
#define require(value) do { if (!(value)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #value); std::abort(); } } while (0)
static int32_t execute(void *, const request_t *request, response_t *response) {
  if (request->input == INT32_MIN) return WL_ERR_TIMEOUT;
  response->output = request->input;
  return 0;
}
static wl_err_t create(uint32_t instance, wl_transport_t *transport, wl_node_t **out) {
  auto owner = std::make_unique<probe_node_t>();
  probe_handlers_t handlers{};
  const auto status = probe_bind_instance(owner.get(), instance, transport, &handlers, nullptr);
  if (status == WL_OK) *out = &owner.release()->node;
  return status;
}
static void destroy(wl_node_t *node) noexcept {
  delete reinterpret_cast<probe_node_t *>(node);
}
struct Call : wirelink::detail::OperationState<int32_t> {
  request_t request{};
  response_t response{};
  unsigned callbacks{};
  wl_host_rpc_notify_fn completion{};
  void *callback_user{};
  explicit Call(int32_t input) { request.input = input; }
  wl_err_t submit(uint32_t now, uint32_t timeout, wl_host_rpc_notify_fn notify,
                  void *user, wl_call_handle_t *handle) noexcept override {
    completion = notify;
    callback_user = user;
    const auto done = [](void *context, wl_rpc_result_t result, const response_t *value) {
      auto &call = *static_cast<Call *>(context);
      ++call.callbacks;
      if (result.outcome == WL_RPC_SUCCESS) {
        require(value);
        call.response = *value;
      }
      call.completion(call.callback_user, result);
    };
    return probe_call_execute_ex(static_cast<probe_node_t *>(endpoint), &request,
                                 now, timeout, done, this, handle);
  }
  int32_t decode_response() override { return response.output; }
};
class Server {
public:
  wirelink::host::Executor owner;
  probe_node_t node{};
  wl_udp_t *udp{};
  explicit Server(bool echo) {
    wl_udp_config_t config{};
    config.bind_address = "127.0.0.1";
    require(wl_udp_open(&udp, &config, nullptr) == WL_OK);
    probe_handlers_t handlers{};
    handlers.on_execute = echo ? execute : nullptr;
    require(probe_bind(&node, wl_udp_transport(udp), &handlers, this) == WL_OK);
  }
  void start(uint16_t peer) {
    require(wl_udp_set_peer(udp, "127.0.0.1", peer) == WL_OK);
    require(owner.initialize(node.node) == WL_OK && owner.start() == WL_OK);
  }
  ~Server() {
    require(owner.stop() == WL_OK);
    require(wl_node_close(&node.node, 0) == WL_OK);
    wl_udp_close(udp);
  }
};
static std::atomic<unsigned> local_closes{};
static wirelink::Session connect(Server &server) {
  wirelink::UdpOptions options; options.peer_port = wl_udp_local_port(server.udp);
  auto result = wirelink::Session::connect(options, {create, destroy,
      [](wl_node_t *) noexcept { ++local_closes; }});
  require(bool(result)); return std::move(result).value();
}
// This probe can vary its lease and withhold an RPC response to simulate a crash.
struct LeaseProbe {
  probe_node_t probe{};
  wl_endpoint_session_t session{};
  std::atomic<wl_session_close_reason_t> reason{};
  std::atomic<unsigned> opens{}, requests{};
  std::atomic<bool> hold{};

  wl_err_t bind(uint8_t role, uint32_t instance, uint32_t lease, wl_transport_t *transport) {
    wl_node_layout_t layout{};
    layout.rx_meta = probe.rx_meta;
    layout.instance = instance;
    layout.session = &session;
    layout.session_config = {role, lease,
      [](void *p, uint32_t) { ++static_cast<LeaseProbe *>(p)->opens; },
      [](void *p, uint32_t, wl_session_close_reason_t r) { static_cast<LeaseProbe *>(p)->reason = r; },
      this, &wl_endpoint_session_ops};
    layout.rx_storage = probe.rx[0]; layout.rx_storage_size = sizeof(probe.rx);
    layout.rx_frame_max = layout.rx_wire_max = PROBE_RX_FRAME_MAX;
    layout.tx_frame_max = layout.tx_wire_max = PROBE_TX_FRAME_MAX;
    layout.storage = {probe.requests[0], probe.replies[0], probe.message,
        sizeof(probe.requests[0]), sizeof(probe.replies[0]), sizeof(probe.message), 1U, 3U,
        &probe.client, probe.tx_meta, WL_ENDPOINT_TX_COUNT};
    layout.route = [](wl_endpoint_t *ep, const wl_wire_frame_t *frame) -> wl_err_t {
      if (frame->kind != WL_WIRE_RPC_REQ) return wl_endpoint_response(ep, frame);
      auto *p = reinterpret_cast<LeaseProbe *>(ep);
      ++p->requests;
      if (p->hold.load()) return WL_OK;
      wl_rpc_metadata_t rpc{};
      require(wl_wire_rpc_read(frame->kind, frame->payload, frame->length, &rpc) == WL_OK);
      uint8_t slot, *body;
      size_t capacity;
      auto err = wl_endpoint_reply_claim(ep, RESPONSE_MESSAGE_ID, &rpc, &slot, &body, &capacity);
      if (err != WL_OK) return err;
      require(rpc.length <= capacity);
      // Probe's request and response each encode one int32 with field ID 1.
      std::memcpy(body, rpc.body, rpc.length);
      return wl_endpoint_reply_commit(ep, slot, rpc.length);
    };
    return wl_node_bind_transport(&probe.node, &layout, transport);
  }
};

static std::atomic<unsigned> destroyed{}, forwarded_opens{}, forwarded_closes{}, close_hooks{};
static const wirelink::EndpointFactory lease_factory{
  [](uint32_t id, wl_transport_t *t, wl_node_t **out) -> wl_err_t {
    auto p = std::make_unique<LeaseProbe>();
    auto err = p->bind(WL_SESSION_CLIENT, id, 2000, t);
    if (err == WL_OK) *out = &p.release()->probe.node;
    return err;
  },
  [](wl_node_t *node) noexcept {
    require(wl_node_quiescent(node));
    auto *p = reinterpret_cast<LeaseProbe *>(node);
    forwarded_opens += p->opens.load();
    forwarded_closes += p->reason.load() != 0;
    ++destroyed;
    delete p;
  },
  [](wl_node_t *) noexcept { ++close_hooks; }
};

struct LeaseServer {
  wl_udp_t *udp{};
  LeaseProbe p;
  wirelink::host::Executor owner;
  wirelink::UdpOptions options;
  explicit LeaseServer(uint32_t lease) {
    wl_udp_config_t config{};
    config.bind_address = "127.0.0.1";
    config.learn_peer = true;
    require(wl_udp_open(&udp, &config, nullptr) == WL_OK);
    options.peer_port = wl_udp_local_port(udp);
    require(p.bind(WL_SESSION_SERVER, 0, lease, wl_udp_transport(udp)) == WL_OK);
    require(owner.initialize(p.probe.node) == WL_OK && owner.start() == WL_OK);
  }
  ~LeaseServer() { require(owner.stop() == WL_OK); wl_udp_close(udp); }
};

template<class Predicate>
static void until(std::chrono::steady_clock::time_point limit, Predicate done) {
  while (!done()) {
    require(std::chrono::steady_clock::now() < limit);
    std::this_thread::yield();
  }
}

static void echo(wirelink::Session &client) {
  auto call = std::make_shared<Call>(75);
  require(client.is_open() && client.submit(call, 1000) == WL_OK);
  require(call->wait_for(1s) && call->result().value() == 75);
}

static void graceful_reconnect() {
  LeaseServer server(2000);
  auto first = wirelink::Session::connect(server.options, lease_factory);
  require(first);
  echo(first.value());
  // Custom transport ownership: reserve a distinct port and transfer the
  // socket to Session, with the node destruction observable in its deleter.
  wl_udp_config_t config{};
  config.bind_address = config.peer_address = "127.0.0.1";
  config.peer_port = server.options.peer_port;
  struct Context { wl_udp_t *udp{}; unsigned prior; bool released{}; } ctx{nullptr, destroyed.load()};
  require(wl_udp_open(&ctx.udp, &config, nullptr) == WL_OK);
  require(wl_udp_local_port(ctx.udp) != first.value().local_port());
  const auto limit = std::chrono::steady_clock::now() + 50ms;
  first.value().close();
  until(limit, [&] { return server.p.reason == WL_SESSION_CLOSE_PEER; });

  require(std::chrono::steady_clock::now() < limit);
  ctx.prior = destroyed.load();
  wirelink::TransportOptions opts;
  opts.transport = wl_udp_transport(ctx.udp);
  opts.transport_context = &ctx;
  opts.destroy_transport = [](void *p) noexcept {
    auto *c = static_cast<Context *>(p);
    require(!c->released && destroyed.load() == c->prior + 1);
    wl_udp_close(c->udp); c->released = true;
  };
  auto second = wirelink::Session::connect(opts, lease_factory);
  require(second && server.p.opens == 2);
  echo(second.value());
  second.value().close();
  require(ctx.released && forwarded_opens == 2 && forwarded_closes == 2);
}

static void crash_takeover() {
  LeaseServer server(120);
  auto first_opts = server.options;
  struct ClientClock {
    wl_clock_t real;
    std::atomic<bool> frozen{};
    uint32_t stopped_at{};
  } clock{first_opts.environment.clock};
  first_opts.environment.clock = {[](void *p) -> uint32_t {
    auto &c = *static_cast<ClientClock *>(p);
    return c.frozen.load() ? c.stopped_at : c.real.now_ms(c.real.user_data);
  }, &clock};
  auto first = wirelink::Session::connect(first_opts, lease_factory);
  require(first);
  echo(first.value());
  server.options.connect_timeout_ms = 40;
  auto busy = wirelink::Session::connect(server.options, lease_factory);
  require(!busy && busy.error().completion.status == WL_ERR_BUSY);
  // Silence the incumbent without a CLOSE; the server and new client keep ticking.
  clock.stopped_at = clock.real.now_ms(clock.real.user_data);
  clock.frozen.store(true);
  server.options.connect_timeout_ms = 500;
  auto next = wirelink::Session::connect(server.options, lease_factory);
  require(next && server.p.reason == WL_SESSION_CLOSE_TIMEOUT && server.p.opens == 2);
  echo(next.value());

  server.p.hold = true;
  const auto count = server.p.requests.load();
  auto pending = std::make_shared<Call>(7);
  require(next.value().submit(pending, 5000) == WL_OK);
  until(std::chrono::steady_clock::now() + 1s, [&] { return server.p.requests > count; });
  const auto hooks = close_hooks.load();
  require(server.owner.stop() == WL_OK); // Abrupt server stop: no wire CLOSE.
  require(pending->wait_for(1s));
  auto result = pending->result();
  require(!result && result.error().kind == wirelink::ErrorKind::timed_out &&
          result.error().completion.status == WL_ERR_NOT_CONNECTED);
  until(std::chrono::steady_clock::now() + 1s, [&] { return close_hooks > hooks; });
  require(!next.value().is_open());
}

// A silent handshake and a CLOSE held by the driver exercise the two different
// clocks: connect uses the injected environment, graceful drain uses wall time.
struct HeldTransport : wl_transport_t {
  wl_transport_ops_t operations{};
  wl_packet_port_t *port{};
  wl_packet_token_t held{};
  std::atomic<bool> opened{};
  bool ack{}, reclaimed{};
  HeldTransport() {
    ops = &operations;
    operations.attach = [](wl_transport_t *t, const wl_transport_attach_t *info) -> wl_err_t {
      static_cast<HeldTransport *>(t)->port = info->port;
      return WL_OK;
    };
    operations.submit = [](wl_transport_t *t, const uint8_t *data, size_t n,
                           wl_packet_token_t token) -> wl_packet_submit_t {
      auto &d = *static_cast<HeldTransport *>(t);
      require(n == WL_WIRE_SESSION_FRAME_SIZE);
      if (data[2] == WL_WIRE_SESSION_CLOSE) { d.held = token; return WL_PACKET_STARTED; }
      if (data[2] == WL_WIRE_SESSION_OPEN) {
        d.opened.store(true);
        if (d.ack) {
          uint8_t reply[WL_WIRE_SESSION_FRAME_SIZE];
          require(wl_wire_session_seal(reply, sizeof(reply), WL_WIRE_SESSION_ACK,
              wl_wire_get_u32(data + 4), 2000, 0) == WL_OK);
          require(wl_packet_rx_push(d.port, reply, sizeof(reply)) == WL_OK);
        }
      }
      return WL_PACKET_SENT;
    };
    operations.stop = [](wl_transport_t *t) -> wl_err_t {
      auto &d = *static_cast<HeldTransport *>(t);
      if (d.held.sequence) {
        require(wl_packet_tx_publish(d.port, d.held, WL_PACKET_DRAINED) == WL_OK);
        d.reclaimed = true;
      }
      return WL_OK;
    };
  }
};

static void session_deadlines() {
  HeldTransport silent;
  wirelink::TransportOptions opts;
  opts.transport = &silent;
  opts.connect_timeout_ms = 4000;
  std::atomic<uint32_t> now{UINT32_MAX - 100U};
  opts.environment.clock = {[](void *p) { return static_cast<std::atomic<uint32_t> *>(p)->load(); }, &now};
  std::thread advance([&] {
    until(std::chrono::steady_clock::now() + 1s, [&] { return silent.opened.load(); });
    now += opts.connect_timeout_ms;
  });
  auto timeout = wirelink::Session::connect(opts, lease_factory);
  advance.join();
  require(!timeout && timeout.error().completion.status == WL_ERR_TIMEOUT);

  HeldTransport wedged;
  wedged.ack = true;
  opts.transport = &wedged;
  auto active = wirelink::Session::connect(opts, lease_factory);
  require(active);
  const auto began = std::chrono::steady_clock::now();
  active.value().close();
  const auto elapsed = std::chrono::steady_clock::now() - began;
  require(wedged.reclaimed && elapsed >= 20ms && elapsed < 500ms);
}

#ifdef WL_TEST_SERIAL
static std::atomic<uint32_t> received{};
void serial_echo_on_pulse(serial_echo_node_t *, const pulse_t *msg) {
  received = msg->sequence;
}
static void serial_loopback() {
  int master, slave;
  char port[256]{};
  require(openpty(&master, &slave, port, nullptr, nullptr) == 0);
  termios attributes{};
  require(tcgetattr(slave, &attributes) == 0);
  cfmakeraw(&attributes);
  require(tcsetattr(slave, TCSANOW, &attributes) == 0);
  close(slave);
  wirelink::EndpointFactory factory{
    [](uint32_t id, wl_transport_t *transport, wl_node_t **out) {
      auto node = std::make_unique<serial_echo_node_t>();
      auto err = serial_echo_bind_instance(node.get(), id, transport);
      if (err == WL_OK) *out = &node.release()->node;
      return err;
    },
    [](wl_node_t *node) noexcept { delete reinterpret_cast<serial_echo_node_t *>(node); }
  };
  auto result = wirelink::connect_serial({port}, factory);
  require(result);
  require(result.value().run([](wl_node_t *node, uint32_t) {
    pulse_t pulse{42};
    return serial_echo_send_pulse(reinterpret_cast<serial_echo_node_t *>(node), &pulse);
  }) == WL_OK);
  uint8_t wire[64];
  size_t n = 0;
  do {
    pollfd fd{master, POLLIN, 0};
    require(poll(&fd, 1, 1000) == 1 && n < sizeof(wire));
    require(read(master, wire + n, 1) == 1);
  } while (wire[n++] != 0);
  require(write(master, wire, n) == ssize_t(n));
  until(std::chrono::steady_clock::now() + 1s, [] { return received == 42; });
  result.value().close();
  close(master);
  for (const wirelink::SerialOptions &invalid : {wirelink::SerialOptions{}, {port, 0}, {std::string("a\0b", 3)}})
    require(wirelink::connect_serial(invalid, factory).error().kind == wirelink::ErrorKind::invalid_argument);
}
#endif
#ifdef WL_TEST_USB
static void usb_errors() {
  const wirelink::EndpointFactory factory{create, destroy};
  auto invalid = [&](wirelink::UsbBulkOptions options) {
    auto result = wirelink::connect_usb_bulk(options, factory);
    require(!result && result.error().kind == wirelink::ErrorKind::invalid_argument);
  };
  invalid({.vid = 0});
  invalid({.pid = 0});
  invalid({.endpoint_in = 1});
  invalid({.endpoint_out = 0});
  invalid({.endpoint_out = 0x81});
  auto missing = wirelink::connect_usb_bulk({.vid = 0xffff, .pid = 0xffff,
      .serial_number = "wirelink-test-absent"}, factory);
  require(!missing && missing.error().kind == wirelink::ErrorKind::transport);
}
#endif
int main() {
#ifdef WL_TEST_SERIAL
  serial_loopback();
#endif
#ifdef WL_TEST_USB
  usb_errors();
#endif
  require(wirelink::Result<void>());
  wirelink::Result<void> failed(wirelink::Error::local(WL_ERR_INVALID_ARG));
  require(!failed && failed.error().kind == wirelink::ErrorKind::invalid_argument);
  graceful_reconnect();
  crash_takeover();
  session_deadlines();
  {
    Server server(true);
    auto client = connect(server);
    require(client.run([&](wl_node_t *outer, uint32_t) {
      require(client.on_owner_thread());
      return client.run([&](wl_node_t *inner, uint32_t) {
        require(inner == outer && inner != nullptr && client.on_owner_thread());
        return WL_ERR_BUSY;
      });
    }) == WL_ERR_BUSY);
    wl_err_t (*missing)(wl_node_t *, uint32_t) = nullptr;
    require(client.run(missing) == WL_ERR_INVALID_ARG && client.run(nullptr) == WL_ERR_INVALID_ARG);
    std::function<wl_err_t(wl_node_t *, uint32_t)> legacy;
    require(client.run(legacy) == WL_ERR_INVALID_ARG);
    legacy = [](wl_node_t *, uint32_t) -> wl_err_t { throw std::bad_alloc(); };
    require(client.run(legacy) == WL_ERR_NO_MEM);
    const auto move_only = [value = std::make_unique<int>(7)](wl_node_t *, uint32_t) -> wl_err_t {
      require(*value == 7);
      throw 7;
    };
    require(client.run(move_only) == WL_ERR_INVALID_STATE);
    std::vector<std::shared_ptr<Call>> calls;
    for (int32_t i = 1; i <= 4; ++i) {
      auto call = std::make_shared<Call>(i);
      require(client.submit(call, 5000) == WL_OK);
      call->request.input = 999; // Core snapshot must already exist at successful return.
      calls.push_back(std::move(call));
    }
    auto refused = std::make_shared<Call>(8);
    require(client.submit(refused, 5000) == WL_ERR_WOULD_BLOCK);
    require(!refused->done() && refused->callbacks == 0 && !refused->keepalive);
    wirelink::Operation<int32_t> cancelled(calls.back());
    require(cancelled.cancel() && cancelled.wait_for(1s));
    require(!cancelled.result() && cancelled.result().error().kind == wirelink::ErrorKind::cancelled);
    server.start(client.local_port());
    for (unsigned i = 0; i < 3; ++i) {
      require(calls[i]->wait_for(2s)); auto result = calls[i]->result();
      require(bool(result) && result.value() == int32_t(i + 1));
      require(calls[i]->callbacks == 1);
    }
    require(calls.back()->callbacks == 1 && refused->callbacks == 0);
    auto rejected = std::make_shared<Call>(INT32_MIN);
    require(client.submit(rejected, 1000) == WL_OK && rejected->wait_for(2s));
    auto result = rejected->result();
    require(!result && result.error().kind == wirelink::ErrorKind::rejected &&
        result.error().completion.status == WL_ERR_TIMEOUT);
    require(client.submit(rejected, 1000) == WL_ERR_INVALID_STATE);
    client.close();
    require(local_closes.load() != 0);
    require(client.run([](wl_node_t *, uint32_t) { return WL_OK; }) == WL_ERR_NOT_INITIALIZED);
    require(calls[0]->result().value() == 1 && !client.is_open());
  }
  {
    Server silent(false); auto client = connect(silent); silent.start(client.local_port());
    auto timeout = std::make_shared<Call>(1);
    require(client.submit(timeout, 30) == WL_OK && timeout->wait_for(1s));
    require(!timeout->result() && timeout->result().error().kind == wirelink::ErrorKind::timed_out);
    auto closing = std::make_shared<Call>(2);
    require(client.submit(closing, 10000) == WL_OK);
    auto discarded = std::make_shared<Call>(7);
    std::weak_ptr<Call> retained = discarded;
    require(client.submit(discarded, 10000) == WL_OK);
    discarded.reset(); require(!retained.expired());
    std::thread a([&] { client.close(); }), b([&] { client.close(); });
    a.join(); b.join();
    require(retained.expired());
    require(closing->wait_for(1s) && closing->result().error().kind == wirelink::ErrorKind::closed);
    require(closing->callbacks == 1 && timeout->callbacks == 1);
    require(client.submit(std::make_shared<Call>(3), 1000) == WL_ERR_NOT_INITIALIZED);
  }
  {
    struct Clock {
      std::atomic<uint32_t> value{UINT32_MAX - 15U};
      std::atomic<unsigned> reads{};
      uint32_t instance{984371};
    } clock;
    Server silent(false);
    wirelink::UdpOptions options; options.peer_port = wl_udp_local_port(silent.udp);
    options.environment.clock = {[](void *p) -> uint32_t {
      auto *c = static_cast<Clock *>(p); ++c->reads; return c->value.load();
    }, &clock};
    options.environment.session = {[](void *p, uint32_t *out) -> wl_err_t {
      *out = static_cast<Clock *>(p)->instance++; return WL_OK;
    }, &clock};
    auto connection = wirelink::Session::connect(options, {create, destroy});
    require(bool(connection)); auto client = std::move(connection).value();
    silent.start(client.local_port());
    auto call = std::make_shared<Call>(1);
    require(client.submit(call, 10000) == WL_OK);
    std::this_thread::sleep_for(20ms);
    unsigned idle = clock.reads;
    std::this_thread::sleep_for(20ms);
    require(clock.reads.load() - idle <= 4 && !call->done());
    clock.value = uint32_t((UINT32_MAX - 15U) + uint32_t(10000));
    client.notify(); // Would otherwise remain in a real ten-second wait.
    require(call->wait_for(500ms) && call->result().error().kind == wirelink::ErrorKind::timed_out);
    client.close();
    require(call->callbacks == 1);
  }

}
