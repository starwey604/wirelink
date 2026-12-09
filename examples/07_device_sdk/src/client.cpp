/* SPDX-License-Identifier: Apache-2.0 */
#include <device/client.hpp>
#include "values.hpp"
#include "endpoint.h"
#include <memory>
#include <new>
namespace device {
using namespace wlc_native;
namespace {
void destroy(wl_node_t* node) noexcept {
  delete reinterpret_cast<device_node_t*>(node);
}
wl_err_t create(uint32_t instance, wl_transport_t* transport, wl_node_t** out) {
  auto owner = std::make_unique<device_node_t>();
  const auto status = device_bind_instance(owner.get(), instance, transport);
  if (status == WL_OK) *out = &owner.release()->node;
  return status;
}
constexpr wirelink::EndpointFactory factory{create, destroy};
}
wirelink::Result<Client> Client::connect(const wirelink::UdpOptions& options) {
  return from_session(wirelink::Session::connect(options, factory));
}
wirelink::Result<Client> Client::connect(wirelink::TransportOptions options) {
  return from_session(wirelink::Session::connect(options, factory));
}
wirelink::Result<Client> Client::from_session(wirelink::Result<wirelink::Session> session) {
  if (!session) return session.error();
  Client client(std::move(session).value());
  return client;
}
wirelink::Result<ConfigureResponse> Client::configure(const ConfigureRequest& request,
    std::chrono::milliseconds timeout) {
  if (session_.on_owner_thread()) return wirelink::Error::local(WL_ERR_REENTRANT);
  auto operation = configure_async(request, timeout);
  if (!operation) return operation.error();
  return operation.value().result();
}
wirelink::Result<wirelink::Operation<ConfigureResponse>> Client::configure_async(const ConfigureRequest& request,
    std::chrono::milliseconds timeout) {
  if (timeout.count() <= 0 || timeout.count() > INT32_MAX)
    return wirelink::Error::local(WL_ERR_INVALID_ARG);
  struct wlc_call_state final : wirelink::detail::OperationState<ConfigureResponse> {
    configure_request_t request{};
    configure_response_t response{};
    device_sdk_call_t bridge{};
    wl_err_t submit(uint32_t now, uint32_t timeout, wl_host_rpc_notify_fn notify, void* context,
        wl_call_handle_t* call) noexcept override {
      bridge.endpoint = this->endpoint;
      bridge.request = &request;
      bridge.response = &response;
      return device_sdk_configure_submit(&bridge, now, timeout, notify, context, call);
    }
    ConfigureResponse decode_response() override { return wlc_detail::from_c(response); }
  };
  try {
    auto call = std::make_shared<wlc_call_state>();
    if (!wlc_detail::to_c(request, call->request)) return wirelink::Error::local(WL_ERR_INVALID_ARG);
    const auto error = session_.submit(call, static_cast<uint32_t>(timeout.count()));
    if (error != WL_OK) return wirelink::Error::local(error);
    return wirelink::Operation<ConfigureResponse>(std::move(call));
  } catch (const std::bad_alloc&) { return wirelink::Error::local(WL_ERR_NO_MEM); }
}

wirelink::Result<InfoResponse> Client::get_info(const InfoRequest& request,
    std::chrono::milliseconds timeout) {
  if (session_.on_owner_thread()) return wirelink::Error::local(WL_ERR_REENTRANT);
  auto operation = get_info_async(request, timeout);
  if (!operation) return operation.error();
  return operation.value().result();
}
wirelink::Result<wirelink::Operation<InfoResponse>> Client::get_info_async(const InfoRequest& request,
    std::chrono::milliseconds timeout) {
  if (timeout.count() <= 0 || timeout.count() > INT32_MAX)
    return wirelink::Error::local(WL_ERR_INVALID_ARG);
  struct wlc_call_state final : wirelink::detail::OperationState<InfoResponse> {
    info_request_t request{};
    info_response_t response{};
    device_sdk_call_t bridge{};
    wl_err_t submit(uint32_t now, uint32_t timeout, wl_host_rpc_notify_fn notify, void* context,
        wl_call_handle_t* call) noexcept override {
      bridge.endpoint = this->endpoint;
      bridge.request = &request;
      bridge.response = &response;
      return device_sdk_get_info_submit(&bridge, now, timeout, notify, context, call);
    }
    InfoResponse decode_response() override { return wlc_detail::from_c(response); }
  };
  try {
    auto call = std::make_shared<wlc_call_state>();
    if (!wlc_detail::to_c(request, call->request)) return wirelink::Error::local(WL_ERR_INVALID_ARG);
    const auto error = session_.submit(call, static_cast<uint32_t>(timeout.count()));
    if (error != WL_OK) return wirelink::Error::local(error);
    return wirelink::Operation<InfoResponse>(std::move(call));
  } catch (const std::bad_alloc&) { return wirelink::Error::local(WL_ERR_NO_MEM); }
}

} // namespace device
