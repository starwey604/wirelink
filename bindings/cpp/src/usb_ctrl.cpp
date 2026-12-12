/* SPDX-License-Identifier: Apache-2.0 */
#include "wirelink/cpp/usb_ctrl.hpp"

namespace wirelink {
Result<Session> connect_usb_ctrl(const UsbCtrlOptions &o, EndpointFactory factory) {
  if (o.serial_number.find('\0') != std::string::npos || !factory.create || !factory.destroy ||
      !o.environment.clock.now_ms || !o.environment.session.next)
    return Error::local(WL_ERR_INVALID_ARG);
  wl_usb_ctrl_config_t config{o.vid, o.pid, o.serial_number.c_str(), o.interface_number,
                              o.transfer_timeout_ms, o.idle_poll_ms, o.io};
  wl_usb_ctrl_t *adapter = nullptr;
  auto err = wl_usb_ctrl_open(&adapter, &config);
  if (err != WL_OK) {
    auto error = Error::local(err);
    if (err != WL_ERR_INVALID_ARG && err != WL_ERR_NO_MEM && err != WL_ERR_TIMEOUT)
      error.kind = ErrorKind::transport;
    return error;
  }
  return Session::connect(TransportOptions{wl_usb_ctrl_transport(adapter), adapter,
      [](void *p) noexcept { wl_usb_ctrl_close(static_cast<wl_usb_ctrl_t *>(p)); },
      o.connect_timeout_ms, o.environment}, factory);
}
}
