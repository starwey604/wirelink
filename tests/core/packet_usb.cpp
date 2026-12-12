/* SPDX-License-Identifier: ISC */
/* Actual adapter and C port, controlled Astrial completion boundary. The
 * libusb/USB driver implementation is unchanged and is qualified separately. */
#include "wirelink/astrial/packet_usb.hpp"
#include <cassert>
#include "wirelink/node.h"
#include <cstring>
#include <thread>
#include <utility>

namespace {
::astrial::usb::BulkDevice::ReadBufferProvider provider;
::astrial::usb::BulkDevice::ReadCallback read_done;
::astrial::usb::BulkDevice::WriteCallback write_done;
std::function<void(const std::error_code &)> disconnected;
::astrial::usb::BorrowedBuffer active;
std::span<const uint8_t> leased;
bool inline_write;
bool expected_run_event_thread;
size_t poll_pending_length;
bool poll_pending_write;
bool poll_pending_disconnect;
unsigned resumes;
unsigned polls;
void arm() { if (provider && active.bytes.empty()) active = provider(); }
void receive(size_t length, std::error_code error = {}) {
  auto buffer = std::exchange(active, {});
  assert(!buffer.bytes.empty());
  read_done(error, buffer, length);
  arm();
}
void transmit(std::error_code error = {}) {
  auto cb = std::exchange(write_done, {});
  assert(cb);
  auto n = leased.size(); leased = {};
  cb(error, error ? 0 : n);
}
}

namespace astrial::usb {
class BulkDevice::Impl {};
BulkDevice::BulkDevice(std::unique_ptr<Impl> value) : m_impl(std::move(value)) {}
BulkDevice::~BulkDevice() = default;
BulkDevice::BulkDevice(BulkDevice &&) noexcept = default;
BulkDevice &BulkDevice::operator=(BulkDevice &&) noexcept = default;
std::error_code make_error_code(Error e) { return {int(e), std::generic_category()}; }
tl::expected<BulkDevice, std::error_code> BulkDevice::open(const BulkConfig &c) {
  assert(c.read_queue_depth == 1 && !c.auto_reconnect);
  assert(c.run_event_thread == expected_run_event_thread);
  return BulkDevice(std::make_unique<Impl>());
}
tl::expected<bool, std::error_code> BulkDevice::poll_events(std::chrono::microseconds) {
  ++polls;
  bool any = false;
  if (poll_pending_write && write_done) {
    poll_pending_write = false;
    transmit();
    any = true;
  }
  if (poll_pending_length) {
    receive(std::exchange(poll_pending_length, 0));
    any = true;
  }
  if (poll_pending_disconnect) {
    poll_pending_disconnect = false;
    disconnected(make_error_code(Error::DeviceDisconnected));
    any = true;
  }
  return any;
}
EndpointInfo BulkDevice::endpoint_info() const noexcept { return {64, 64}; }
tl::expected<void, std::error_code> BulkDevice::start_reads_borrowed(
    ReadBufferProvider p, ReadCallback c) {
  provider = std::move(p); read_done = std::move(c); arm(); return {};
}
void BulkDevice::resume_reads() { ++resumes; arm(); }
void BulkDevice::on_disconnect(std::function<void(const std::error_code &)> c) {
  disconnected = std::move(c);
}
void BulkDevice::close() {
  provider = {};
  if (!active.bytes.empty()) receive(0, make_error_code(Error::TransferCancelled));
  if (write_done) transmit(make_error_code(Error::TransferCancelled));
  read_done = {}; disconnected = {};
}
tl::expected<void, std::error_code> BulkDevice::async_write_borrowed(
    std::span<const uint8_t> data, WriteCallback done, WriteOptions options) {
  assert(options.append_zero_length_packet);
  assert(!write_done);
  if (inline_write) done({}, data.size());
  else { leased = data; write_done = std::move(done); }
  return {};
}
} // namespace astrial::usb

enum class SessionCase { graceful_close, link_loss, external_wake };

static void usb_session(SessionCase scenario) {
  using namespace wirelink::astrial;
  PacketUsbConfig config{};
  if (scenario == SessionCase::external_wake) config.external_wake = true;
  expected_run_event_thread = scenario == SessionCase::external_wake;
  PacketUsbAdapter adapter(config);
  wl_node_t node{};
  wl_packet_rx_meta_t rx_meta[WL_PACKET_RX_SLOTS];
  wl_endpoint_session_t session{};
  struct Events { unsigned messages{}; wl_session_close_reason_t reason{}; } events;
  wl_node_layout_t layout{};
  layout.rx_meta = rx_meta;
  layout.instance = 19;
  layout.rx_frame_max = layout.rx_wire_max = layout.tx_frame_max = layout.tx_wire_max = 64;
  layout.session = &session;
  layout.session_config = {WL_SESSION_CLIENT, 1000, nullptr,
      [](void *p, uint32_t peer, wl_session_close_reason_t reason) {
        assert(peer == 19);
        static_cast<Events *>(p)->reason = reason;
      }, &events, &wl_endpoint_session_ops};
  layout.user = &events;
  layout.route = [](wl_endpoint_t *ep, const wl_wire_frame_t *frame) -> wl_err_t {
    assert(frame->kind == WL_WIRE_MSG);
    ++static_cast<Events *>(reinterpret_cast<wl_node_t *>(ep)->user)->messages;
    return WL_OK;
  };
  assert(wl_node_bind_transport(&node, &layout, adapter.transport()) == WL_OK);
  if (scenario == SessionCase::external_wake) {
    auto *transport = adapter.transport();
    assert(adapter.service() == WL_OK); // Consume any notification from bind.
    assert(transport->ops->wait(transport, 0) == WL_ERR_NO_DATA);
    std::thread notifier([transport] { transport->ops->notify(transport); });
    assert(transport->ops->wait(transport, 1000) == WL_OK);
    notifier.join();
    assert(wl_node_close(&node, 0) == WL_OK && wl_node_quiescent(&node));
    return;
  }
  auto message = [] {
    assert(!active.bytes.empty());
    assert(wl_wire_frame_seal(active.bytes.data(), active.bytes.size(), WL_WIRE_MSG, 1, 0) == WL_OK);
    poll_pending_length = WL_WIRE_NATIVE_HEADER;
  };
  message(); // Residual Bulk IN from the previous host, before any ACK.
  assert(wl_node_step(&node, 0) == WL_OK && adapter.stats().rx_units == 1 && events.messages == 0);
  assert(leased.size() == WL_WIRE_SESSION_FRAME_SIZE && leased[2] == WL_WIRE_SESSION_OPEN);
  poll_pending_write = true;
  assert(wl_wire_session_seal(active.bytes.data(), active.bytes.size(), WL_WIRE_SESSION_ACK,
                              19, 1000, 0) == WL_OK);
  poll_pending_length = WL_WIRE_SESSION_FRAME_SIZE;
  assert(wl_node_step(&node, 1) == WL_OK && wl_node_session_state(&node) == WL_SESSION_ACTIVE);
  message();
  assert(wl_node_step(&node, 1) == WL_OK && events.messages == 1);
  if (scenario == SessionCase::link_loss) {
    poll_pending_disconnect = true;
    assert(wl_node_step(&node, 2) == WL_ERR_IO && events.reason == WL_SESSION_CLOSE_LINK_LOST);
  } else {
    assert(wl_node_session_close(&node) == WL_OK);
    assert(wl_node_step(&node, 2) == WL_OK && wl_node_session_state(&node) == WL_SESSION_CLOSING);
    assert(leased.size() == WL_WIRE_SESSION_FRAME_SIZE && leased[2] == WL_WIRE_SESSION_CLOSE);
    poll_pending_write = true;
    assert(wl_node_step(&node, 2) == WL_OK && events.reason == WL_SESSION_CLOSE_LOCAL);
  }
  assert(wl_node_session_state(&node) == WL_SESSION_IDLE);
  assert(wl_node_close(&node, 2) == WL_OK && wl_node_quiescent(&node));
}

int main() {
  usb_session(SessionCase::graceful_close);
  usb_session(SessionCase::link_loss);
  usb_session(SessionCase::external_wake);
  expected_run_event_thread = false;
  using namespace wirelink::astrial;
  wl_node_t node{};
  wl_packet_rx_meta_t rx_meta[WL_PACKET_RX_SLOTS];
  wl_packet_port_t *port = &node.port;
  uint8_t rx[2][2048]{};
  PacketUsbConfig config;
  config.rx = {rx[0], sizeof(rx), sizeof(rx[0])};
  wl_packet_token_t old_token{};
  for (uint32_t generation = 1; generation <= 3; ++generation) {
    PacketUsbAdapter adapter(config);
    wl_node_layout_t layout{};
    layout.rx_meta = rx_meta;
    layout.instance = generation;
    layout.rx_frame_max = layout.rx_wire_max = 2048;
    layout.tx_frame_max = layout.tx_wire_max = 1036;
    layout.rx_storage = rx[0];
    layout.rx_storage_size = sizeof(rx);
    layout.has_tx = 1;
    assert(wl_node_bind_transport(&node, &layout, adapter.transport()) == WL_ERR_INVALID_ARG);
    layout.rx_frame_max = layout.rx_wire_max = 1036;
    assert(wl_node_bind_transport(&node, &layout, adapter.transport()) == WL_OK);
    assert(active.bytes.size() == 2048);
    if (generation == 1) {
      // Empty completion, latched notify-before-query and query-before-wait.
      receive(0);
      while (adapter.wait_for_activity(std::chrono::nanoseconds(0))) {}
      assert(!adapter.ready());
      wl_packet_activity(port);
      assert(adapter.wait_for_activity(std::chrono::milliseconds(1)));
      assert(!adapter.wait_for_activity(std::chrono::nanoseconds(0)));
      // Two queued buffers, a retained borrow, and rearming only on release.
      for (unsigned round = 0; round < 20; ++round) {
        auto previous = active;
        std::memset(active.bytes.data(), 42, 20); receive(20);
        read_done({}, previous, 20); // Old RX cannot abort the next claim.
        std::memset(active.bytes.data(), 43, 21); receive(21);
        assert(active.bytes.empty() && !adapter.ready());
        wl_packet_borrow_t borrow{};
        assert(wl_packet_rx_borrow(port, &borrow) == WL_OK && borrow.data[0] == 42);
        assert(!adapter.ready());
        assert(wl_packet_rx_release(port, &borrow) == WL_OK && adapter.ready());
        assert(adapter.service() == WL_OK && active.bytes.size() == 2048);
        assert(!adapter.wait_for_activity(std::chrono::nanoseconds(0)));
        assert(wl_packet_rx_borrow(port, &borrow) == WL_OK && borrow.data[0] == 43);
        assert(wl_packet_rx_release(port, &borrow) == WL_OK);
      }
      uint8_t source[64] = {1, 2, 3}; wl_packet_token_t token{};
      assert(wl_packet_tx_submit(port, source, sizeof(source), &token) == WL_OK);
      old_token = token;
      assert(leased.data() == source && !adapter.stopped());
      auto previous = write_done;
      transmit();
      assert(wl_packet_tx_take(port, &token) == (WL_PACKET_CONSUMED | WL_PACKET_DRAINED));
      assert(wl_packet_tx_submit(port, source, sizeof(source), &token) == WL_OK);
      previous({}, sizeof(source)); // Cannot finish or release the new lease.
      assert(!wl_packet_tx_ready(port) && wl_packet_tx_active(port));
      transmit(); (void)wl_packet_tx_take(port, &token);
      inline_write = true;
      assert(wl_packet_tx_submit(port, source, sizeof(source), &token) == WL_OK);
      assert(wl_packet_tx_take(port, &token) == (WL_PACKET_CONSUMED | WL_PACKET_DRAINED));
      inline_write = false;
      // stop must synchronously acknowledge the still leased TX and RX.
      assert(wl_packet_tx_submit(port, source, sizeof(source), &token) == WL_OK);
      adapter.stop();
      assert(!write_done && !provider && !read_done && leased.empty());
      assert(wl_packet_tx_take(port, &token) & WL_PACKET_TX_ERROR);
      assert(adapter.stats().errors == 0 && adapter.stats().stale_completions == 21);
    } else {
      assert(wl_packet_tx_publish(port, old_token, WL_PACKET_DRAINED) == WL_ERR_NOT_FOUND);
      if (generation == 2) receive(2048);
      else disconnected(::astrial::usb::make_error_code(::astrial::usb::Error::DeviceDisconnected));
      assert(adapter.ready() && adapter.fault() != PacketUsbFault::none);
      assert(!node.transport->ops->take_link_loss(node.transport));
      unsigned before = resumes;
      for (unsigned i = 0; i < 20; ++i) {
        assert(adapter.service() == WL_ERR_IO && !adapter.ready());
      }
      assert(before == resumes && adapter.stats().errors == 1);
      adapter.stop();
    }
    assert(wl_node_close(&node, 0) == WL_OK);
    assert(adapter.stopped() && wl_node_quiescent(&node));
    wl_packet_claim_t claim{};
    assert(wl_packet_rx_claim(port, 1, &claim) == WL_ERR_INVALID_STATE);
  }
  // Verify owner-driven poll_events dispatch via ops->wait and wake-callback threaded mode.
  {
    expected_run_event_thread = false;
    PacketUsbConfig owner_config;
    PacketUsbAdapter adapter(owner_config);
    wl_node_layout_t layout{};
    layout.rx_meta = rx_meta;
    layout.instance = 4;
    layout.rx_frame_max = layout.rx_wire_max = 1036;
    layout.tx_frame_max = layout.tx_wire_max = 1036;
    layout.rx_storage = rx[0];
    layout.rx_storage_size = sizeof(rx);
    layout.has_tx = 1;
    assert(wl_node_bind_transport(&node, &layout, adapter.transport()) == WL_OK);
    assert(active.bytes.size() == 1536 && reinterpret_cast<uintptr_t>(active.bytes.data()) % 512 == 0);
    assert(active.bytes.data() != rx[0]);
    while (adapter.wait_for_activity(std::chrono::nanoseconds(0))) {}
    std::memset(active.bytes.data(), 77, 16);
    poll_pending_length = 16;
    assert(adapter.transport()->ops->wait(adapter.transport(), 5) == WL_OK);
    // Immediate service() right after wait() must consume without re-polling poll_events.
    const unsigned polls_after_wait = polls;
    assert(adapter.service() == WL_OK && polls == polls_after_wait);
    wl_packet_borrow_t borrow{};
    assert(wl_packet_rx_borrow(port, &borrow) == WL_OK && borrow.length == 16 &&
           borrow.data[0] == 77);
    assert(wl_packet_rx_release(port, &borrow) == WL_OK);
    // Direct service() without prior wait() polls once.
    assert(adapter.service() == WL_OK && polls == polls_after_wait + 1U);
    adapter.stop();
    assert(wl_node_close(&node, 0) == WL_OK && adapter.stopped());
  }
  {
    unsigned wakes = 0;
    expected_run_event_thread = true;
    PacketUsbConfig wake_config;
    wake_config.wake = [](void *u) { ++*static_cast<unsigned *>(u); };
    wake_config.wake_user = &wakes;
    PacketUsbAdapter adapter(wake_config);
    wl_node_layout_t layout{};
    layout.rx_meta = rx_meta;
    layout.instance = 5;
    layout.rx_frame_max = layout.rx_wire_max = 1036;
    layout.tx_frame_max = layout.tx_wire_max = 1036;
    layout.rx_storage = rx[0];
    layout.rx_storage_size = sizeof(rx);
    layout.rx_unit_size = sizeof(rx[0]);
    layout.has_tx = 1;
    assert(wl_node_bind_transport(&node, &layout, adapter.transport()) == WL_OK);
    assert(active.bytes.data() == rx[0] && active.bytes.size() == sizeof(rx[0]));
    wl_packet_activity(port);
    assert(wakes > 0U);
    adapter.stop();
    assert(wl_node_close(&node, 0) == WL_OK && adapter.stopped());
    expected_run_event_thread = false;
  }
}
