/* SPDX-License-Identifier: Apache-2.0 */
#include "wirelink/cpp/serial.hpp"
#include "wirelink/astrial/packet_serial.hpp"
namespace wirelink {
Result<Session> connect_serial(const SerialOptions &options, EndpointFactory factory) {
  if (options.port.empty() || options.port.find('\0') != std::string::npos || !options.baud_rate)
    return Error::local(WL_ERR_INVALID_ARG);
  try {
    astrial::PacketSerialConfig config{};
    config.port = options.port;
    config.baud_rate = options.baud_rate;
    using Adapter = astrial::PacketSerialAdapter;
    auto *adapter = new Adapter(std::move(config));
    return Session::connect(TransportOptions{adapter->transport(), adapter,
        [](void *p) noexcept { delete static_cast<Adapter *>(p); },
        options.connect_timeout_ms, options.environment}, factory);
  } catch (const std::bad_alloc &) { return Error::local(WL_ERR_NO_MEM); }
}
}
