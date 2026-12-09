/* SPDX-License-Identifier: Apache-2.0 */
#include "wirelink/host/executor.hpp"
#include "wirelink/wait.h"
#include <algorithm>
#include <condition_variable>
#include <utility>
#include <new>
#include <system_error>

namespace wirelink::host {
Executor::~Executor() {
  if (stop() == WL_ERR_REENTRANT) std::terminate();
}
wl_err_t Executor::initialize(wl_node_t &node, wl_clock_t clock) {
  std::lock_guard lock(gate_);
  if (state_ != State::uninitialized || !clock.now_ms || !node.core.port)
    return WL_ERR_INVALID_ARG;
  if (node.transport && node.transport->ops->wait) {
    if (!node.transport->ops->notify) return WL_ERR_INVALID_ARG;
    waitable_ = node.transport;
  }
  node_ = &node;
  clock_ = clock;
  state_ = State::ready;
  return WL_OK;
}
wl_err_t Executor::start(StopHook on_stop) {
  std::lock_guard lock(gate_);
  if (state_ != State::ready) return WL_ERR_INVALID_STATE;
  try {
    state_ = State::running;
    thread_ = std::thread([this, on_stop] { run(on_stop); });
    return WL_OK;
  } catch (const std::bad_alloc &) {
    state_ = State::ready;
    return WL_ERR_NO_MEM;
  } catch (const std::system_error &) {
    state_ = State::ready;
    return WL_ERR_IO;
  }
}
void Executor::wake_locked() noexcept {
  event_.notify();
  if (waitable_) waitable_->ops->notify(waitable_);
}
struct Executor::CommandNode {
  CommandNode *next{};
  virtual void dispatch(Executor &owner, bool rejected) noexcept = 0;
};

struct Executor::AsyncCommand final : CommandNode {
  Work work;
  Reject reject;

  AsyncCommand(Work w, Reject r) : work(std::move(w)), reject(std::move(r)) {}
  void dispatch(Executor &owner, bool rejected) noexcept override {
    if (!rejected) work(owner.now());
    else if (reject) reject(WL_ERR_NOT_INITIALIZED);
    delete this;
  }
};

struct Executor::SyncCommand final : CommandNode {
  using Action = wl_err_t (*)(void *, wl_node_t *, uint32_t) noexcept;
  Action work;
  void *context;
  std::condition_variable completed;
  wl_err_t result{};
  bool done{};

  SyncCommand(Action w, void *ctx) : work(w), context(ctx) {}
  void dispatch(Executor &owner, bool rejected) noexcept override {
    const auto status = rejected ? WL_ERR_NOT_INITIALIZED : work(context, owner.node_, owner.now());
    // The caller cannot return and destroy this node until we release gate_.
    std::lock_guard lock(owner.gate_);
    result = status;
    done = true;
    completed.notify_one();
  }
};

wl_err_t Executor::admission_locked() const noexcept {
  if (state_ != State::running) return WL_ERR_NOT_INITIALIZED;
  return command_count_ == command_capacity ? WL_ERR_QUEUE_FULL : WL_OK;
}

void Executor::enqueue_locked(CommandNode *command) noexcept {
  if (tail_) tail_->next = command;
  else head_ = command;
  tail_ = command;
  ++command_count_;
  wake_locked();
}

wl_err_t Executor::post(Work work, Reject reject) {
  if (!work) return WL_ERR_INVALID_ARG;
  std::lock_guard lock(gate_);
  const auto status = admission_locked();
  if (status != WL_OK) return status;
  auto *command = new (std::nothrow) AsyncCommand(std::move(work), std::move(reject));
  if (!command) return WL_ERR_NO_MEM;
  enqueue_locked(command);
  return WL_OK;
}

wl_err_t Executor::execute(SyncCommand::Action work, void *context) noexcept {
  if (!work) return WL_ERR_INVALID_ARG;
  std::unique_lock lock(gate_);
  if (owner_ == std::this_thread::get_id()) {
    lock.unlock();
    return work(context, node_, now());
  }
  const auto status = admission_locked();
  if (status != WL_OK) return status;
  SyncCommand command(work, context);
  enqueue_locked(&command);
  command.completed.wait(lock, [&] { return command.done; });
  return command.result;
}
void Executor::notify() noexcept {
  std::lock_guard lock(gate_);
  if (state_ == State::running || state_ == State::stopping) {
    wake_locked();
  }
}
void Executor::request_stop() noexcept {
  std::lock_guard lock(gate_);
  if (state_ == State::running) {
    state_ = State::stopping;
    wake_locked();
  }
}
wl_err_t Executor::stop() noexcept {
  if (on_owner_thread()) return WL_ERR_REENTRANT;
  std::lock_guard join(join_);
  request_stop();
  if (thread_.joinable()) thread_.join();
  return close_result_;
}
bool Executor::on_owner_thread() const noexcept {
  std::lock_guard lock(gate_);
  return owner_ == std::this_thread::get_id();
}
Executor::State Executor::state() const noexcept {
  std::lock_guard lock(gate_);
  return state_;
}
bool Executor::stopping() const noexcept {
  std::lock_guard lock(gate_);
  return state_ != State::running;
}
bool Executor::commands(bool reject) {
  for (unsigned i = 0; i < command_budget; ++i) {
    CommandNode *command;
    {
      std::lock_guard lock(gate_);
      if (!head_) return false;
      command = head_;
      head_ = command->next;
      if (!head_) tail_ = nullptr;
      --command_count_;
      reject |= state_ != State::running;
    }
    command->dispatch(*this, reject); // May destroy the node, or release its caller.
  }
  std::lock_guard lock(gate_);
  return head_ != nullptr;
}
void Executor::run(StopHook on_stop) noexcept {
  { std::lock_guard lock(gate_); owner_ = std::this_thread::get_id(); }
  auto failure = []() noexcept -> wl_err_t {
    try { throw; }
    catch (const std::bad_alloc &) { return WL_ERR_NO_MEM; }
    catch (...) { return WL_ERR_IO; }
  };
  auto wait = [&](uint32_t maximum) -> wl_err_t {
    const auto sampled = now();
    const auto readiness = wl_node_readiness(node_, sampled);
    if (readiness.runnable) return WL_OK;
    const auto current = now();
    const auto limit = wl_wait_remaining(std::min(readiness.next_deadline_ms, maximum), sampled, current);
    if (waitable_ && !node_->transport_stopped)
      return wl_node_wait(node_, current, limit);
    if (limit == UINT32_MAX) event_.wait();
    else if (limit) (void)event_.wait_for(std::chrono::milliseconds(limit));
    return WL_OK;
  };
  while (!stopping()) {
    bool more = commands(false);
    wl_err_t error;
    try { error = wl_node_step(node_, now()); }
    catch (...) { error = failure(); }
    if (error != WL_OK) last_error_.store(error);
    if (error == WL_ERR_IO || error == WL_ERR_NO_MEM) { request_stop(); continue; }
    { std::lock_guard lock(gate_); more |= head_ != nullptr || state_ != State::running; }
    if (more) continue;
    try { error = wait(UINT32_MAX); }
    catch (...) { error = failure(); }
    if (error != WL_OK) { last_error_.store(error); request_stop(); }
  }
  while (commands(true)) {}
  if (on_stop) on_stop(node_);
  for (;;) {
    try { close_result_ = wl_node_close(node_, now()); }
    catch (...) { close_result_ = failure(); }
    if (close_result_ == WL_OK) break;
    if (close_result_ != WL_ERR_BUSY && close_result_ != WL_ERR_WOULD_BLOCK) {
      last_error_.store(close_result_);
      break;
    }
    // Stop may publish the last physical completion from a different context.
    try {
      if (wait(1) != WL_OK) (void)event_.wait_for(std::chrono::milliseconds(1));
    } catch (...) { last_error_.store(failure()); (void)event_.wait_for(std::chrono::milliseconds(1)); }
  }
  { std::lock_guard lock(gate_); owner_ = {}; state_ = State::stopped; }
}
} // namespace wirelink::host
