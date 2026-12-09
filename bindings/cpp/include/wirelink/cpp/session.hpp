/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WIRELINK_CPP_SESSION_HPP
#define WIRELINK_CPP_SESSION_HPP
#include "wirelink/cpp/result.hpp"
#include "wirelink/cpp/operation.hpp"
#include "wirelink/host/endpoint.h"
#include "wirelink/platform.h"
#include <functional>
#include <memory>
#include <new>
#include <type_traits>
#include <string>
namespace wirelink {
struct UdpOptions {
  std::string peer_address{"127.0.0.1"};
  uint16_t peer_port{};
  std::string bind_address{"127.0.0.1"};
  uint16_t bind_port{};
  // Read by submitters and owner; a custom/manual provider must be thread-safe.
  wl_environment_t environment{wl_platform_environment()};
  uint32_t connect_timeout_ms{}; // 0: max(1 second, three requested leases).
};
// When provided, destroy_transport consumes the context even if connect fails.
// Without it the caller keeps the transport alive through Session::close().
struct TransportOptions {
  wl_transport_t *transport{};
  void *transport_context{};
  void (*destroy_transport)(void *) noexcept {};
  uint32_t connect_timeout_ms{};
  wl_environment_t environment{wl_platform_environment()};
};
struct EndpointFactory {
  // Success transfers a bound node to the session. On failure the factory
  // releases its allocations and leaves out null.
  wl_err_t (*create)(uint32_t instance, wl_transport_t *transport, wl_node_t **out);
  void (*destroy)(wl_node_t *) noexcept;
  // Must be idempotent: session loss, owner stop and final teardown notify.
  void (*on_close)(wl_node_t *) noexcept {};
};
class Session {
public:
  static Result<Session> connect(const UdpOptions &, EndpointFactory);
  static Result<Session> connect(TransportOptions, EndpointFactory);
  ~Session();
  Session(Session &&) noexcept;
  Session &operator=(Session &&) noexcept;
  Session(const Session &) = delete;
  Session &operator=(const Session &) = delete;
  // External close joins the owner and physical I/O. On the owner this only
  // requests stop; an external owner must subsequently close/join. Destroying
  // or replacing the Session inside its owner callback is prohibited. After a
  // hard driver stop failure, correct the fault and retry close before destruction;
  // a transport must acknowledge physical stop before its storage can be freed.
  void close() noexcept;
  // Publish external/manual-clock progress after updating the same clock.
  void notify() noexcept;
  bool is_open() const noexcept;
  bool on_owner_thread() const noexcept;
  uint16_t local_port() const noexcept;
  wl_err_t last_error() const noexcept;
  // Run a bounded action on the node owner, waiting only for local execution.
  wl_err_t run(std::function<wl_err_t(wl_node_t *, uint32_t)> action) noexcept;
  wl_err_t run(wl_err_t (*action)(void *, wl_node_t *, uint32_t) noexcept, void *context) noexcept;
  template<class Action>
    requires (std::is_invocable_r_v<wl_err_t, Action &, wl_node_t *, uint32_t> &&
              std::is_object_v<std::remove_reference_t<Action>> &&
              !std::is_same_v<std::remove_cvref_t<Action>,
                              std::function<wl_err_t(wl_node_t *, uint32_t)>>)
  wl_err_t run(Action &&action) noexcept {
    using Fn = std::remove_reference_t<Action>;
    if constexpr (std::is_pointer_v<Fn>) {
      if (!action) return WL_ERR_INVALID_ARG;
    }
    return run([](void *context, wl_node_t *node, uint32_t now) noexcept -> wl_err_t {
      try { return std::invoke(*static_cast<Fn *>(context), node, now); }
      catch (const std::bad_alloc &) { return WL_ERR_NO_MEM; }
      catch (...) { return WL_ERR_INVALID_STATE; }
    }, const_cast<void *>(static_cast<const volatile void *>(std::addressof(action))));
  }
  // Waits only for bounded owner-side admission, never for a remote result.
  // Success means the core has already snapshotted the request. Failure creates
  // no core call/callback. Each task object has one submission attempt.
  wl_err_t submit(std::shared_ptr<detail::AsyncCall>, uint32_t timeout_ms) noexcept;
private:
  struct Impl;
  static Result<Session> connect_owned(TransportOptions, EndpointFactory, uint16_t local_port);
  explicit Session(std::shared_ptr<Impl>) noexcept;
  std::shared_ptr<Impl> impl_;
};
}
#endif
