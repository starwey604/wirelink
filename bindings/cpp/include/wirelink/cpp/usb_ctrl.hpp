/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WIRELINK_CPP_USB_CTRL_HPP
#define WIRELINK_CPP_USB_CTRL_HPP
#include "wirelink/cpp/session.hpp"
#include "wirelink/usb_ctrl.h"
namespace wirelink {
struct UsbCtrlOptions {
  uint16_t vid{};
  uint16_t pid{};
  std::string serial_number{};
  int interface_number{-1};
  uint32_t transfer_timeout_ms{};
  uint32_t idle_poll_ms{};
  const wl_usb_ctrl_io_t *io{};
  wl_environment_t environment{wl_platform_environment()};
  uint32_t connect_timeout_ms{};
};
Result<Session> connect_usb_ctrl(const UsbCtrlOptions &options, EndpointFactory factory);
}
#endif
