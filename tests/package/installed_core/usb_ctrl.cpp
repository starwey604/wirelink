/* SPDX-License-Identifier: Apache-2.0 */
#include <wirelink/cpp/usb_ctrl.hpp>
#include <cassert>
#include <cstring>

static int control(void *, uint8_t, uint8_t request, uint16_t, uint16_t, uint8_t *bytes,
                   uint16_t, uint32_t) {
  if (request != 0x50) return 0;
  const uint8_t info[] = {'W', 'L', 'C', 'T', 1, 1, 0, 1, 0, 1, 0, 0};
  std::memcpy(bytes, info, sizeof(info));
  return sizeof(info);
}

static wl_err_t create(uint32_t id, wl_transport_t *transport, wl_node_t **out) {
  static wl_node_t node;
  static wl_packet_rx_meta_t meta[2];
  static uint8_t rx[32];
  wl_node_layout_t layout{};
  layout.instance = id;
  layout.rx_meta = meta;
  layout.rx_wire_max = 15;
  layout.rx_storage = rx;
  layout.rx_storage_size = sizeof(rx);
  *out = &node;
  return wl_node_bind_transport(&node, &layout, transport);
}

int main() {
  int closed = 0;
  wl_usb_ctrl_io_t io{&closed, control, [](void *user) { ++*static_cast<int *>(user); }};
  auto result = wirelink::connect_usb_ctrl({.io = &io}, {create, [](wl_node_t *) noexcept {}});
  assert(result && result.value().is_open());
  result.value().close();
  assert(closed == 1);
}
