/* SPDX-License-Identifier: Apache-2.0 */
#include "wirelink/host/executor.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <future>
#include <new>
#include <semaphore>
#include <vector>
using namespace std::chrono_literals;
using wirelink::host::Executor;
#define require(value) do { if (!(value)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #value); std::abort(); } } while (0)
struct Context : wl_transport_t {
  wl_node_t node{};
  wl_packet_rx_meta_t rx_meta[WL_PACKET_RX_SLOTS];
  wl_endpoint_metadata_t metadata;
  uint8_t rx[2][64]{}, tx[WL_ENDPOINT_TX_COUNT][64]{};
  wl_transport_ops_t operations{};
  Executor owner;
  std::atomic<unsigned> completed{}, services{}, commands{}, rejected{};
  std::atomic<bool> flood{true};
};
static void bind(Context &context, uint32_t instance) {
  context.ops = &context.operations;
  context.operations.attach = [](wl_transport_t *, const wl_transport_attach_t *) -> wl_err_t { return WL_OK; };
  context.operations.submit = [](wl_transport_t *, const uint8_t *, size_t, wl_packet_token_t) -> wl_packet_submit_t {
    return WL_PACKET_BUSY;
  };
  wl_node_layout_t layout{};
  layout.rx_meta = context.rx_meta;
  layout.instance = instance;
  layout.storage = wl_endpoint_storage_uniform(&context.tx[0][0], sizeof(context.tx[0]), &context.metadata);
  layout.rx_storage = &context.rx[0][0];
  layout.rx_storage_size = sizeof(context.rx);
  layout.rx_wire_max = 63;
  layout.tx_wire_max = 64;
  layout.has_tx = 1;
  require(wl_node_bind_transport(&context.node, &layout, &context) == WL_OK);
}
static void callback_marker() {}
static wl_err_t start_call(Context &context, uint32_t now, wl_endpoint_complete_fn complete) {
  auto *core = &context.node.core;
  uint8_t slot, *payload;
  size_t capacity;
  auto error = wl_endpoint_call_claim(core, &slot, &payload, &capacity);
  if (error != WL_OK) return error;
  require(capacity >= 1);
  payload[0] = 77;
  return wl_endpoint_call_commit(core, slot, 40, 41, 1, now, 20, 1, complete,
                                 callback_marker, &context, nullptr);
}
static void complete(wl_endpoint_t *, const wl_endpoint_call_t *call, wl_rpc_result_t result,
                       const uint8_t *, size_t) {
  auto &context = *static_cast<Context *>(call->user);
  require(context.owner.on_owner_thread() && result.outcome == WL_RPC_TIMED_OUT);
  ++context.completed;
}
// While the owner is parked, each transport notification witnesses exactly one
// admission. This lets the test order stack and heap nodes without sleeps.
struct QueueFixture : Context {
  wirelink::detail::CoalescingEvent activity;
  std::atomic<unsigned> notifications{};
  unsigned sequence{};
};

static void mixed_queue(bool shutdown) {
  QueueFixture q;
  q.operations.notify = [](wl_transport_t *t) {
    auto &q = *static_cast<QueueFixture *>(t);
    q.activity.notify();
    ++q.notifications;
    q.notifications.notify_one();
  };
  q.operations.wait = [](wl_transport_t *t, uint32_t ms) -> wl_err_t {
    auto &q = *static_cast<QueueFixture *>(t);
    if (ms == UINT32_MAX) q.activity.wait();
    else (void)q.activity.wait_for(std::chrono::milliseconds(ms));
    return WL_OK;
  };
  bind(q, 903);
  require(q.owner.initialize(q.node) == WL_OK && q.owner.start() == WL_OK);
  std::binary_semaphore parked(0), resume(0);
  require(q.owner.post([&](uint32_t) { parked.release(); resume.acquire(); }) == WL_OK);
  parked.acquire();
  auto post = [&](unsigned expected) {
    require(q.owner.post([&, expected](uint32_t) { require(++q.sequence == expected); },
        [&](wl_err_t err) {
          require(q.owner.on_owner_thread() && err == WL_ERR_NOT_INITIALIZED);
          ++q.rejected;
        }) == WL_OK);
  };
  post(1);
  auto sync = [](void *ctx, wl_node_t *node, uint32_t) noexcept -> wl_err_t {
    auto &q = *static_cast<QueueFixture *>(ctx);
    require(q.owner.on_owner_thread() && node == &q.node && ++q.sequence == 2);
    return q.owner.execute([](void *p, wl_node_t *n, uint32_t) noexcept -> wl_err_t {
      require(n == p);
      return WL_ERR_BUSY;
    }, node);
  };
  const auto before = q.notifications.load();
  std::thread caller([&] {
    require(q.owner.execute(sync, &q) == (shutdown ? WL_ERR_NOT_INITIALIZED : WL_ERR_BUSY));
  });
  q.notifications.wait(before);
  for (unsigned i = 3; i <= Executor::command_capacity; ++i) post(i);
  require(q.owner.execute(sync, &q) == WL_ERR_QUEUE_FULL);
  require(q.owner.post([](uint32_t) {}) == WL_ERR_QUEUE_FULL);
  if (shutdown) q.owner.request_stop();
  resume.release();
  caller.join();
  if (!shutdown) {
    auto fence = [](void *, wl_node_t *, uint32_t) noexcept -> wl_err_t { return WL_OK; };
    require(q.owner.execute(fence, nullptr) == WL_OK);
  }
  std::thread closer([&] { require(q.owner.stop() == WL_OK); });
  require(q.owner.stop() == WL_OK);
  closer.join();
  require(q.sequence == (shutdown ? 0 : Executor::command_capacity));
  require(q.rejected == (shutdown ? Executor::command_capacity - 1 : 0));
  require(q.owner.execute(sync, &q) == WL_ERR_NOT_INITIALIZED && wl_node_quiescent(&q.node));
}

int main() {
  Context context;
  auto &io = context.operations;
  io.notify = [](wl_transport_t *self) { static_cast<Context *>(self)->owner.notify(); };
  io.service = [](wl_transport_t *user, uint32_t) {
    ++static_cast<Context *>(user)->services;
    return wl_err_t(WL_ERR_BAD_FRAME); // Nonfatal ingress errors cannot starve deadlines.
  };
  io.readiness = [](const wl_transport_t *user, uint32_t) {
    return wl_io_readiness_at(static_cast<const Context *>(user)->flood ? 0U : UINT32_MAX);
  };
  bind(context, 901);
  require(context.owner.initialize(context.node) == WL_OK);
  require(context.owner.start() == WL_OK);
  std::promise<void> admitted;
  require(context.owner.post([&](uint32_t now) {
    for (unsigned i = 0; i < 4; ++i)
      require(start_call(context, now, complete) == WL_OK);
    require(context.owner.stop() == WL_ERR_REENTRANT);
    admitted.set_value();
  }) == WL_OK);
  require(admitted.get_future().wait_for(1s) == std::future_status::ready);
  auto until = std::chrono::steady_clock::now() + 1s;
  while (context.completed != 4 && std::chrono::steady_clock::now() < until)
    std::this_thread::yield();
  require(context.completed == 4);
  context.flood = false;
  context.owner.notify();
  std::this_thread::sleep_for(20ms);
  auto idle = context.services.load();
  std::this_thread::sleep_for(20ms);
  require(context.services.load() - idle <= 2); // No periodic polling/self-generated wake loop.

  std::vector<std::thread> producers;
  for (unsigned i = 0; i < 4; ++i) producers.emplace_back([&] {
    for (unsigned n = 0; n < 100; ++n) {
      wl_err_t result;
      do {
        if (n % 2 == 0) {
          result = context.owner.execute([](void *p, wl_node_t *node, uint32_t) noexcept -> wl_err_t {
            auto &c = *static_cast<Context *>(p);
            require(c.owner.on_owner_thread() && node == &c.node);
            ++c.commands;
            return WL_OK;
          }, &context);
        } else {
          result = context.owner.post([&](uint32_t) {
            require(context.owner.on_owner_thread()); ++context.commands;
          });
        }
        if (result == WL_ERR_QUEUE_FULL) std::this_thread::yield();
      } while (result == WL_ERR_QUEUE_FULL);
      require(result == WL_OK);
    }
  });
  for (auto &producer : producers) producer.join();
  until = std::chrono::steady_clock::now() + 1s;
  while (context.commands != 400 && std::chrono::steady_clock::now() < until)
    std::this_thread::yield();
  require(context.commands == 400);

  require(context.owner.stop() == WL_OK && wl_node_quiescent(&context.node));
  require(context.owner.post([](uint32_t) {}) == WL_ERR_NOT_INITIALIZED);
  mixed_queue(false);
  mixed_queue(true);
  Context exceptional;
  exceptional.operations.wait = [](wl_transport_t *, uint32_t) -> wl_err_t { throw std::bad_alloc(); };
  exceptional.operations.notify = [](wl_transport_t *) {};
  bind(exceptional, 902);
  require(exceptional.owner.initialize(exceptional.node) == WL_OK);
  require(exceptional.owner.start() == WL_OK);
  until = std::chrono::steady_clock::now() + 1s;
  while (exceptional.owner.state() != Executor::State::stopped &&
         std::chrono::steady_clock::now() < until) std::this_thread::yield();
  require(exceptional.owner.state() == Executor::State::stopped);
  require(exceptional.owner.last_error() == WL_ERR_NO_MEM);
  require(exceptional.owner.stop() == WL_OK && wl_node_quiescent(&exceptional.node));

}
