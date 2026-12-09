/* SPDX-License-Identifier: Apache-2.0 */
#include "wirelink/cpp/usb_bulk.hpp"
#include "wirelink/astrial/packet_usb.hpp"
namespace wirelink {
Result<Session> connect_usb_bulk(const UsbBulkOptions &options, EndpointFactory factory) {
  if (!options.vid || !options.pid || !(options.endpoint_in & 0x80) ||
      (options.endpoint_out & 0x80) || !options.endpoint_out)
    return Error::local(WL_ERR_INVALID_ARG);
  try {
    astrial::PacketUsbConfig config{};
    config.usb.device.vendor_id = options.vid;
    config.usb.device.product_id = options.pid;
    config.usb.device.serial_number = options.serial_number;
    config.usb.bulk_interface = {options.interface_number, options.endpoint_in, options.endpoint_out};
    config.external_wake = true;
    using Adapter = astrial::PacketUsbAdapter;
    auto *adapter = new Adapter(std::move(config));
    return Session::connect(TransportOptions{adapter->transport(), adapter,
        [](void *p) noexcept { delete static_cast<Adapter *>(p); },
        options.connect_timeout_ms, options.environment}, factory);
  } catch (const std::bad_alloc &) { return Error::local(WL_ERR_NO_MEM); }
}
}
