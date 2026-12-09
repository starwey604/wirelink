/* SPDX-License-Identifier: Apache-2.0 */
#include "wirelink/cpp/session.hpp"
#include "wirelink/udp.h"
#include "wirelink/host/executor.hpp"
#include <algorithm>
#include <condition_variable>
#include <mutex>
#include <new>
namespace wirelink {
struct Session::Impl {
  host::Executor executor;
  EndpointFactory factory{};
  wl_node_t *node{};
  void *transport_context{};
  void (*destroy_transport)(void *) noexcept {};
  wl_endpoint_session_config_t previous{};
  bool client{}, active{};
  wl_session_close_reason_t close_reason{};
  std::condition_variable changed;
  wl_environment_t environment{};
  uint16_t port{};
  bool started{};
  std::mutex close_gate;
  mutable std::mutex gate;
  std::condition_variable callers_finished;
  size_t callers{};
  bool closing{};
  ~Impl() {
    close();
    // A transport that still owns DMA/URBs cannot be destroyed safely.
    if (node) std::terminate();
  }
  bool enter() {
    std::lock_guard lock(gate);
    if (closing) return false;
    ++callers; return true;
  }
  void leave() {
    std::lock_guard lock(gate);
    if (--callers == 0) callers_finished.notify_all();
  }
  void install_callbacks() {
    const auto role = wl_node_session_role(node);
    client = role == WL_SESSION_CLIENT;
    if (role == WL_SESSION_NONE || (!client && !factory.on_close)) return;
    auto &config = node->core.session->config;
    previous = config;
    config.session_user = this;
    config.on_open = [](void *user, uint32_t peer) {
      auto &p = *static_cast<Impl *>(user);
      { std::lock_guard lock(p.gate); p.active = true; }
      p.changed.notify_all();
      if (p.previous.on_open) p.previous.on_open(p.previous.session_user, peer);
    };
    config.on_close = [](void *user, uint32_t peer, wl_session_close_reason_t reason) {
      auto &p = *static_cast<Impl *>(user);
      { std::lock_guard lock(p.gate); p.active = false; p.close_reason = reason; }
      p.changed.notify_all();
      if (p.factory.on_close) p.factory.on_close(p.node);
      if (p.previous.on_close) p.previous.on_close(p.previous.session_user, peer, reason);
    };
  }
  wl_err_t handshake(uint32_t began, uint32_t timeout) {
    using namespace std::chrono_literals;
    if (!timeout) timeout = static_cast<uint32_t>(std::clamp<uint64_t>(
        uint64_t(previous.lease_ms) * 3, 1000, INT32_MAX));
    std::unique_lock lock(gate);
    for (;;) {
      auto error = executor.last_error();
      if (error != WL_OK) return error;
      if (executor.state() != host::Executor::State::running) return WL_ERR_IO;
      if (active) return WL_OK;
      if (close_reason) return WL_ERR_NOT_CONNECTED;
      const uint32_t elapsed = environment.clock.now_ms(environment.clock.user_data) - began;
      if (elapsed >= timeout) break;
      changed.wait_for(lock, std::min(10ms, std::chrono::milliseconds(timeout - elapsed)));
    }
    lock.unlock();
    // Stop/join before reading owner-only protocol state. Node close preserves
    // the last remote rejection while cancelling further OPEN retries.
    (void)executor.stop();
    auto error = executor.last_error();
    if (error != WL_OK) return error;
    auto rejection = wl_node_session_reject_status(node);
    return rejection ? rejection : WL_ERR_TIMEOUT;
  }
  void close() noexcept {
    if (executor.on_owner_thread()) {
      { std::lock_guard lock(gate); closing = true; }
      executor.request_stop(); return;
    }
    std::lock_guard close_lock(close_gate);
    {
      std::unique_lock lock(gate);
      closing = true;
      callers_finished.wait(lock, [this] { return callers == 0; });
      if (client && active && executor.state() == host::Executor::State::running &&
          executor.post([this](uint32_t) { (void)wl_node_session_close(node); }) == WL_OK) {
        changed.wait_for(lock, std::chrono::milliseconds(20), [this] {
          return !active || executor.state() != host::Executor::State::running;
        });
      }
    }
    if (node) {
      if (started) {
        const auto status = executor.stop();
        started = false;
        if (status != WL_OK && !wl_node_quiescent(node)) return;
      }
      // Before executor start (or after a failed stop) the caller is the owner.
      // Retry asynchronous drains, but return hard driver failures to the caller.
      while (node->core.port && !wl_node_quiescent(node)) {
        auto status = wl_node_close(node, environment.clock.now_ms(environment.clock.user_data));
        if (status == WL_OK || wl_node_quiescent(node)) break;
        if (status != WL_ERR_BUSY && status != WL_ERR_WOULD_BLOCK) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      if (factory.on_close) factory.on_close(node);
      factory.destroy(node);
      node = nullptr;
    }
    if (auto destroy = std::exchange(destroy_transport, nullptr)) destroy(transport_context);
  }
  template<class Action> wl_err_t execute(Action action) {
    if (executor.on_owner_thread()) return action(node, environment.clock.now_ms(environment.clock.user_data));
    struct Admission {
      std::mutex mutex; std::condition_variable changed;
      bool done{}; wl_err_t result{WL_ERR_INVALID_STATE};
      void complete(wl_err_t value) {
        std::lock_guard lock(mutex); result = value; done = true; changed.notify_one();
      }
    } admission;
    const auto status = executor.post(
        [this, &action, &admission](uint32_t now) {
          admission.complete(action(node, now));
        }, [&admission](wl_err_t error) { admission.complete(error); });
    if (status != WL_OK) return status;
    std::unique_lock lock(admission.mutex);
    admission.changed.wait(lock, [&] { return admission.done; });
    return admission.result;
  }
  wl_err_t admit(const std::shared_ptr<detail::AsyncCall> &call, uint32_t began,
                  uint32_t timeout, uint32_t now) {
    uint32_t elapsed = now - began;
    if (elapsed >= timeout) return WL_ERR_TIMEOUT;
    call->endpoint = node;
    call->keepalive = call;
    wl_err_t status = call->submit(now, timeout - elapsed,
        [](void *context, wl_rpc_result_t result) {
          auto *task = static_cast<detail::AsyncCall *>(context);
          auto lifetime = std::move(task->keepalive);
          task->call = {};
          task->finish(result);
        }, call.get(), &call->call);
    if (status != WL_OK) call->keepalive.reset();
    return status;
  }
};
Session::Session(std::shared_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
Session::~Session() {
  if (on_owner_thread()) std::terminate();
  close();
}
Session::Session(Session &&) noexcept = default;
Session &Session::operator=(Session &&other) noexcept {
  if (this != &other) {
    if (on_owner_thread()) std::terminate();
    close(); impl_ = std::move(other.impl_);
  }
  return *this;
}
Result<Session> Session::connect(const UdpOptions &options, EndpointFactory factory) {
  if (!options.peer_port || options.peer_address.empty() || options.bind_address.empty() ||
      options.peer_address.find('\0') != std::string::npos ||
      options.bind_address.find('\0') != std::string::npos ||
      !options.environment.clock.now_ms || !options.environment.session.next ||
      !factory.create || !factory.destroy)
    return Error::local(WL_ERR_INVALID_ARG);
  try {
    wl_udp_config_t config{};
    config.bind_address = options.bind_address.c_str();
    config.bind_port = options.bind_port;
    config.peer_address = options.peer_address.c_str();
    config.peer_port = options.peer_port;
    int os_error = 0;
    wl_udp_t *udp = nullptr;
    auto status = wl_udp_open(&udp, &config, &os_error);
    if (status != WL_OK) {
      auto error = Error::local(status);
      if (os_error) error.system_error = {os_error, std::system_category()};
      return error;
    }
    return connect_owned({wl_udp_transport(udp), udp,
        [](void *ctx) noexcept { wl_udp_close(static_cast<wl_udp_t *>(ctx)); },
        options.connect_timeout_ms, options.environment}, factory, wl_udp_local_port(udp));
  } catch (const std::bad_alloc &) { return Error::local(WL_ERR_NO_MEM); }
}

Result<Session> Session::connect(TransportOptions options, EndpointFactory factory) {
  return connect_owned(options, factory, 0);
}

Result<Session> Session::connect_owned(TransportOptions options, EndpointFactory factory, uint16_t port) {
  struct Ownership {
    TransportOptions &options;
    ~Ownership() { if (options.destroy_transport) options.destroy_transport(options.transport_context); }
  } ownership{options};
  if (!options.transport || !factory.create || !factory.destroy ||
      !options.environment.clock.now_ms || !options.environment.session.next)
    return Error::local(WL_ERR_INVALID_ARG);
  try {
    auto p = std::make_shared<Impl>();
    p->transport_context = options.transport_context;
    p->destroy_transport = std::exchange(options.destroy_transport, nullptr);
    p->factory = factory;
    p->environment = options.environment;
    p->port = port;
    uint32_t instance = 0;
    auto status = wl_session_next(options.environment.session, 0, &instance);
    if (status != WL_OK) return Error::local(status);
    status = factory.create(instance, options.transport, &p->node);
    if (status != WL_OK) return Error::local(status);
    if (!p->node) return Error::local(WL_ERR_INVALID_ARG);
    p->install_callbacks();
    const auto began = p->client ? options.environment.clock.now_ms(options.environment.clock.user_data) : 0U;
    status = p->executor.initialize(*p->node, options.environment.clock);
    if (status == WL_OK) status = p->executor.start(factory.on_close);
    if (status != WL_OK) return Error::local(status);
    p->started = true;
    if (p->client) {
      status = p->handshake(began, options.connect_timeout_ms);
      if (status != WL_OK) return Error::local(status);
    }
    return Session(std::move(p));
  } catch (const std::bad_alloc &) { return Error::local(WL_ERR_NO_MEM); }
    catch (const std::system_error &failure) {
      auto error = Error::local(WL_ERR_IO); error.system_error = failure.code(); return error;
    }
}
void Session::close() noexcept { if (impl_) impl_->close(); }
void Session::notify() noexcept {
  auto p = impl_;
  if (!p || !p->enter()) return;
  p->executor.notify();
  p->changed.notify_all();
  p->leave();
}
bool Session::is_open() const noexcept {
  if (!impl_) return false;
  std::lock_guard lock(impl_->gate);
  return !impl_->closing && (!impl_->client || impl_->active) && impl_->executor.state() == host::Executor::State::running;
}
bool Session::on_owner_thread() const noexcept { return impl_ && impl_->executor.on_owner_thread(); }
uint16_t Session::local_port() const noexcept { return impl_ ? impl_->port : 0; }
wl_err_t Session::last_error() const noexcept {
  return impl_ ? impl_->executor.last_error() : WL_ERR_NOT_INITIALIZED;
}
wl_err_t Session::run(std::function<wl_err_t(wl_node_t *, uint32_t)> action) noexcept {
  auto p = impl_;
  if (!action) return WL_ERR_INVALID_ARG;
  if (!p || !p->enter()) return WL_ERR_NOT_INITIALIZED;
  struct Guard { Impl *p; ~Guard() { p->leave(); } } guard{p.get()};
  if (p->executor.state() != host::Executor::State::running) return WL_ERR_NOT_INITIALIZED;
  try {
    return p->execute([&](wl_node_t *node, uint32_t now) -> wl_err_t {
      try { return action(node, now); }
      catch (const std::bad_alloc &) { return WL_ERR_NO_MEM; }
      catch (...) { return WL_ERR_INVALID_STATE; }
    });
  } catch (const std::bad_alloc &) { return WL_ERR_NO_MEM; }
}
wl_err_t Session::submit(std::shared_ptr<detail::AsyncCall> call, uint32_t timeout) noexcept {
  auto p = impl_;
  if (!p) return WL_ERR_NOT_INITIALIZED;
  if (!call || timeout == 0 || timeout > INT32_MAX) return WL_ERR_INVALID_ARG;
  if (!p->enter()) return WL_ERR_NOT_INITIALIZED;
  struct Guard { Impl *p; ~Guard() { p->leave(); } } guard{p.get()};
  if (p->executor.state() != host::Executor::State::running) return WL_ERR_NOT_INITIALIZED;
  bool unused = false;
  if (!call->submitted.compare_exchange_strong(unused, true)) return WL_ERR_INVALID_STATE;
  const auto began = p->environment.clock.now_ms(p->environment.clock.user_data);
  try {
    std::weak_ptr<Impl> owner = p;
    std::weak_ptr<detail::AsyncCall> operation = call;
    call->request_cancel = [owner, operation] {
      auto impl = owner.lock(); auto task = operation.lock();
      if (!impl || !task || !impl->enter()) return false;
      struct Leave { Impl *p; ~Leave() { p->leave(); } } leave{impl.get()};
      try {
        return impl->executor.post([self = impl.get(), task](uint32_t) {
          if (task->call.instance) (void)wl_node_cancel(self->node, task->call);
        }) == WL_OK;
      } catch (const std::bad_alloc &) { return false; }
    };
    return p->execute([&](wl_node_t *, uint32_t now) { return p->admit(call, began, timeout, now); });
  } catch (const std::bad_alloc &) { return WL_ERR_NO_MEM; }
}
} // namespace wirelink
