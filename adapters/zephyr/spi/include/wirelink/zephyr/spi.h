/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WIRELINK_ZEPHYR_SPI_H_
#define WIRELINK_ZEPHYR_SPI_H_
#include <zephyr/drivers/spi.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/kernel.h>
#include "wirelink/transport.h"
#include "wirelink/zephyr/detail/callback_storage.h"
#include "wirelink/types.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { WL_ZEPHYR_SPI_ROLE_CONTROLLER, WL_ZEPHYR_SPI_ROLE_PERIPHERAL };

typedef struct {
  struct spi_dt_spec spi;
  struct gpio_dt_spec drdy;
  wl_span_t tx_buf, rx_buf; /* Disjoint, DMA-capable storage borrowed through close. */
  size_t block_size;        /* Exact wire length, independent of DMA alignment. */
  uint8_t role;
  uint32_t poll_ms;
  uint16_t inter_frame_delay_us;
  uint8_t service_budget;
} wl_zephyr_spi_config_t;

typedef struct wl_zephyr_spi {
  wl_transport_t transport;
  wl_zephyr_spi_config_t config;
  wl_packet_port_t *port;
  size_t block_size, rx_frame_max;
  struct k_sem wake;
  atomic_t flags, received, sent, rejected, rx_drops, errors;
  struct gpio_callback drdy_cb;
  struct wl_zephyr_cb_node binding;
  struct k_spinlock state_lock;
  wl_zephyr_inflight_t inflight;
  const uint8_t *pending_tx_data;
  size_t pending_tx_len;
  wl_packet_token_t pending_tx_token, armed_tx_token;
  struct spi_buf tx, rx;
  struct spi_buf_set tx_set, rx_set;
  size_t tx_cache_line, rx_cache_line;
  uint32_t last_poll, arm_sequence;
  bool polled, released, drdy_registered;
} wl_zephyr_spi_t;

wl_transport_t *wl_zephyr_spi_transport(wl_zephyr_spi_t *adapter,
                                        const wl_zephyr_spi_config_t *config);
#ifdef __cplusplus
}
#endif
#endif
