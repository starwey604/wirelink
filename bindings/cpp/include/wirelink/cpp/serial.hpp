/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WIRELINK_CPP_SERIAL_HPP
#define WIRELINK_CPP_SERIAL_HPP
#include "wirelink/cpp/session.hpp"
namespace wirelink {
struct SerialOptions {
  std::string port{};
  uint32_t baud_rate{115200};
  wl_environment_t environment{wl_platform_environment()};
  uint32_t connect_timeout_ms{};
};
Result<Session> connect_serial(const SerialOptions &options, EndpointFactory factory);
}
#endif
