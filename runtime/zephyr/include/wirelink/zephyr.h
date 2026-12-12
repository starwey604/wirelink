/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WIRELINK_ZEPHYR_H_
#define WIRELINK_ZEPHYR_H_

#include <zephyr/devicetree.h>
#include <zephyr/sys/util.h>
#include <wirelink/zephyr/node.h>

/* Define at file scope. Each definition owns its adapter and storage; its
 * config can be adjusted before binding. The node borrows it through close. */
#define wl_zephyr_transport_dt(name) ((name).open(&(name).adapter, &(name).config))

#define WL_ZEPHYR_DT_MEMBERS(type) \
  type##_t adapter; \
  type##_config_t config; \
  wl_transport_t *(*open)(type##_t *, const type##_config_t *)

#define WL_ZEPHYR_UART_DT_CHECK_NODE(id, rx_wire_max) \
  BUILD_ASSERT(DT_PROP(id, rx_fifo_size) >= (rx_wire_max), "RX FIFO must fit one wire frame")

#define WL_ZEPHYR_UART_DT_CONFIG(name, id) \
  .uart = DEVICE_DT_GET(DT_PHANDLE(id, uart)), \
  .fifo_storage = {(name).fifo, sizeof((name).fifo)}, \
  .baud_rate = DT_PROP(id, current_speed), \
  .wait_for_tx_idle = DT_PROP(id, wait_for_tx_idle)

#ifdef CONFIG_WIRELINK_ZEPHYR_UART_IRQ
#include <wirelink/zephyr/uart_irq.h>
#define WL_ZEPHYR_DT_IRQ(name, id) \
  static struct { \
    WL_ZEPHYR_DT_MEMBERS(wl_zephyr_uart_irq); \
    uint8_t fifo[DT_PROP(id, rx_fifo_size)]; \
  } name = {.open = wl_zephyr_uart_irq_transport, .config = { \
    WL_ZEPHYR_UART_DT_CONFIG(name, id), .disable_rx_batching = DT_PROP(id, disable_rx_batching)}}
#else
#define WL_ZEPHYR_DT_IRQ(name, id) BUILD_ASSERT(0, "UART node requires WIRELINK_ZEPHYR_UART_IRQ")
#endif

#ifdef CONFIG_WIRELINK_ZEPHYR_UART_DMA
#include <wirelink/zephyr/uart_dma.h>
#define WL_ZEPHYR_DT_DMA(name, id) \
  static struct { \
    WL_ZEPHYR_DT_MEMBERS(wl_zephyr_uart_dma); \
    uint8_t fifo[DT_PROP(id, rx_fifo_size)]; \
    _Alignas(WL_NODE_BUFFER_ALIGN) uint8_t rx[2][ROUND_UP(DT_PROP(id, dma_chunk_size), WL_NODE_BUFFER_ALIGN)]; \
  } name = {.open = wl_zephyr_uart_dma_transport, .config = { \
    WL_ZEPHYR_UART_DT_CONFIG(name, id), \
    .rx_buffers = {{(name).rx[0], sizeof((name).rx[0])}, {(name).rx[1], sizeof((name).rx[1])}}, \
    .timeout_us = DT_PROP_OR(id, dma_timeout_us, WL_ZEPHYR_UART_DMA_DEFAULT_TIMEOUT_US)}}
#else
#define WL_ZEPHYR_DT_DMA(name, id) BUILD_ASSERT(0, "UART node requires WIRELINK_ZEPHYR_UART_DMA")
#endif

#define WL_ZEPHYR_UART_DT_DEFINE(name, id) \
  COND_CODE_1(DT_ENUM_HAS_VALUE(id, mode, irq), (WL_ZEPHYR_DT_IRQ), \
    (COND_CODE_1(DT_ENUM_HAS_VALUE(id, mode, dma), (WL_ZEPHYR_DT_DMA), \
      (COND_CODE_1(UTIL_AND(IS_ENABLED(CONFIG_WIRELINK_ZEPHYR_UART_DMA), \
                            DT_NODE_HAS_PROP(DT_PHANDLE(id, uart), dmas)), \
                   (WL_ZEPHYR_DT_DMA), (WL_ZEPHYR_DT_IRQ))))))(name, id)

#ifdef CONFIG_WIRELINK_ZEPHYR_UART_POLL_EXPERIMENTAL
#include <wirelink/zephyr/uart_poll.h>
#endif

#ifdef CONFIG_WIRELINK_ZEPHYR_USB_CDC
#include <wirelink/zephyr/usb_cdc.h>
#define WL_ZEPHYR_USB_CDC_DT_DEFINE(name, id) \
  static struct { \
    WL_ZEPHYR_DT_MEMBERS(wl_zephyr_usb_cdc); \
    uint8_t fifo[DT_PROP(id, rx_fifo_size)]; \
  } name = {.open = wl_zephyr_usb_cdc_transport, .config = { \
    .uart = DEVICE_DT_GET(DT_PHANDLE(id, uart)), .fifo_storage = {(name).fifo, sizeof((name).fifo)}, \
    .dtr_poll_ms = DT_PROP(id, dtr_poll_ms), .require_dtr = DT_PROP(id, require_dtr), \
    .disable_rx_batching = DT_PROP(id, disable_rx_batching), \
    .auto_enable = !DT_PROP(id, no_auto_enable) && !DT_PROP(id, composite_device)}}
#endif

#ifdef CONFIG_WIRELINK_ZEPHYR_USB_CTRL
#include <wirelink/zephyr/usb_ctrl.h>
#define WL_ZEPHYR_USB_CTRL_DT_DEFINE(name, id) \
  static struct { WL_ZEPHYR_DT_MEMBERS(wl_zephyr_usb_ctrl); } name = { \
    .open = wl_zephyr_usb_ctrl_transport, .config = { \
      .auto_enable = !DT_PROP(id, no_auto_enable) && !DT_PROP(id, composite_device), \
      .max_frame_size = DT_PROP(id, max_frame_size)}}
#endif

#ifdef CONFIG_WIRELINK_ZEPHYR_USB_BULK
#include <wirelink/zephyr/usb_bulk.h>
#define WL_ZEPHYR_USB_BULK_DT_DEFINE(name, id) \
  static struct { WL_ZEPHYR_DT_MEMBERS(wl_zephyr_usb_bulk); } name = { \
    .open = wl_zephyr_usb_bulk_transport, .config = { \
      .auto_enable = !DT_PROP(id, no_auto_enable) && !DT_PROP(id, composite_device), \
      .auto_recover = !DT_PROP(id, no_auto_recover)}}
#endif

#ifdef CONFIG_WIRELINK_ZEPHYR_SPI
#include <wirelink/zephyr/spi.h>
#define WL_ZEPHYR_SPI_DT_DEFINE(name, id) \
  static struct { \
    WL_ZEPHYR_DT_MEMBERS(wl_zephyr_spi); \
    _Alignas(WL_NODE_BUFFER_ALIGN) uint8_t tx[ROUND_UP(DT_PROP(id, block_size), WL_NODE_BUFFER_ALIGN)]; \
    _Alignas(WL_NODE_BUFFER_ALIGN) uint8_t rx[ROUND_UP(DT_PROP(id, block_size), WL_NODE_BUFFER_ALIGN)]; \
  } name = {.open = wl_zephyr_spi_transport, .config = { \
    .spi = SPI_DT_SPEC_GET(id, SPI_WORD_SET(8) | SPI_TRANSFER_MSB | \
      (DT_ENUM_HAS_VALUE(id, role, peripheral) ? SPI_OP_MODE_PERIPHERAL : SPI_OP_MODE_CONTROLLER)), \
    .drdy = GPIO_DT_SPEC_GET_OR(id, drdy_gpios, {0}), \
    .tx_buf = {(name).tx, sizeof((name).tx)}, .rx_buf = {(name).rx, sizeof((name).rx)}, \
    .block_size = DT_PROP(id, block_size), .role = DT_ENUM_HAS_VALUE(id, role, peripheral) ? \
      WL_ZEPHYR_SPI_ROLE_PERIPHERAL : WL_ZEPHYR_SPI_ROLE_CONTROLLER, \
    .poll_ms = DT_PROP_OR(id, poll_ms, COND_CODE_1(DT_NODE_HAS_PROP(id, drdy_gpios), (0), (1))), \
    .service_budget = DT_PROP(id, service_budget), .inter_frame_delay_us = DT_PROP(id, inter_frame_delay_us)}}
#endif

#ifdef CONFIG_WIRELINK_ZEPHYR_CAN
#include <wirelink/zephyr/can.h>
#define WL_ZEPHYR_CAN_DT_DEFINE(name, id) \
  static struct { WL_ZEPHYR_DT_MEMBERS(wl_zephyr_can); } name = { \
    .open = wl_zephyr_can_transport, .config = { \
      .can = DEVICE_DT_GET(DT_PHANDLE(id, can)), \
      .id_mode = DT_ENUM_HAS_VALUE(id, id_mode, ext) ? WL_ZEPHYR_CAN_ID_EXT : WL_ZEPHYR_CAN_ID_STD, \
      .local_id = DT_PROP(id, local_id), .peer_id = DT_PROP(id, peer_id), \
      .fd = DT_PROP(id, fd), .brs = DT_PROP(id, brs), .shared_bus = DT_PROP(id, shared_bus), \
      .bitrate = DT_PROP(id, bitrate), .bitrate_data = DT_PROP(id, bitrate_data), \
      .force_fallback_filter = DT_PROP(id, force_fallback_filter)}}
#endif

#ifdef CONFIG_WIRELINK_ZEPHYR_UDP
#include <wirelink/zephyr/udp.h>

typedef struct {
  uint16_t local_port, peer_port;
  const char *peer_addr;
  unsigned service_budget;
  uint32_t retry_ms;
  wl_clock_t clock;
  bool learn_peer;
} wl_zephyr_udp_dt_config_t;

/* Convert numeric fixed peers to network byte order only at open. */
static inline wl_transport_t *wl_zephyr_udp_dt_open(wl_zephyr_udp_t *adapter,
    const wl_zephyr_udp_dt_config_t *dt) {
  wl_zephyr_udp_config_t config = {
    .local = {.sin_family = NET_AF_INET, .sin_port = net_htons(dt->local_port)},
    .learn_peer = dt->learn_peer,
    .service_budget = dt->service_budget, .retry_ms = dt->retry_ms, .clock = dt->clock
  };
  if (dt->peer_addr) {
    if (!dt->peer_port || net_addr_pton(NET_AF_INET, dt->peer_addr, &config.peer.sin_addr) < 0)
      return NULL;
    config.peer.sin_family = NET_AF_INET;
    config.peer.sin_port = net_htons(dt->peer_port);
  } else if (dt->peer_port || !dt->learn_peer) {
    return NULL;
  }
  return wl_zephyr_udp_transport(adapter, &config);
}

#define WL_ZEPHYR_UDP_DT_DEFINE(name, id) \
  static struct { \
    wl_zephyr_udp_t adapter; \
    wl_zephyr_udp_dt_config_t config; \
    wl_transport_t *(*open)(wl_zephyr_udp_t *, const wl_zephyr_udp_dt_config_t *); \
  } name = {.open = wl_zephyr_udp_dt_open, .config = { \
    .local_port = DT_PROP(id, local_port), .peer_port = DT_PROP(id, peer_port), \
    .peer_addr = DT_PROP_OR(id, peer_addr, NULL), .service_budget = DT_PROP(id, service_budget), \
    .learn_peer = DT_PROP(id, learn_peer), .retry_ms = DT_PROP(id, retry_ms), .clock = {wl_zephyr_now_ms, NULL}}}
#endif

#define WL_ZEPHYR_DT_UNSUPPORTED(name, id) BUILD_ASSERT(0, "Unsupported Wirelink transport compatible")
#define WL_ZEPHYR_TRANSPORT_DT_DEFINE(name, id) \
  COND_CODE_1(DT_NODE_HAS_COMPAT(id, wirelink_uart), (WL_ZEPHYR_UART_DT_DEFINE), \
    (COND_CODE_1(DT_NODE_HAS_COMPAT(id, wirelink_usb_bulk), (WL_ZEPHYR_USB_BULK_DT_DEFINE), \
      (COND_CODE_1(DT_NODE_HAS_COMPAT(id, wirelink_udp), (WL_ZEPHYR_UDP_DT_DEFINE), \
        (COND_CODE_1(DT_NODE_HAS_COMPAT(id, wirelink_can), (WL_ZEPHYR_CAN_DT_DEFINE), \
          (COND_CODE_1(DT_NODE_HAS_COMPAT(id, wirelink_spi), (WL_ZEPHYR_SPI_DT_DEFINE), \
            (COND_CODE_1(DT_NODE_HAS_COMPAT(id, wirelink_usb_cdc), (WL_ZEPHYR_USB_CDC_DT_DEFINE), \
              (COND_CODE_1(DT_NODE_HAS_COMPAT(id, wirelink_usb_ctrl), (WL_ZEPHYR_USB_CTRL_DT_DEFINE), \
                (WL_ZEPHYR_DT_UNSUPPORTED))))))))))))))(name, id)

#endif /* WIRELINK_ZEPHYR_H_ */
