/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WIRELINK_CPP_USB_BULK_HPP
#define WIRELINK_CPP_USB_BULK_HPP
#include "wirelink/cpp/session.hpp"
namespace wirelink {
struct UsbBulkOptions {
  uint16_t vid{0x2fe3};
  uint16_t pid{0x574c};
  std::string serial_number{};
  uint8_t interface_number{};
  uint8_t endpoint_in{0x81};
  uint8_t endpoint_out{0x01};
  wl_environment_t environment{wl_platform_environment()};
  uint32_t connect_timeout_ms{};
};
Result<Session> connect_usb_bulk(const UsbBulkOptions &options, EndpointFactory factory);
}
#endif
