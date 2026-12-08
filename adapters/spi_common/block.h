/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WL_SPI_BLOCK_H_
#define WL_SPI_BLOCK_H_

#include "wirelink/transport.h"
#include <stdbool.h>
#include <string.h>

enum { WL_SPI_BLOCK_MIN = 8, WL_SPI_BLOCK_MAX = 2056 };

static inline size_t wl_spi_block_size(size_t requested, const wl_transport_attach_t *info) {
  if (!info || !info->port || info->framing != WL_NODE_LENGTH16_CRC16) return 0;
  size_t min = info->rx_wire_max > info->tx_wire_max ? info->rx_wire_max : info->tx_wire_max;
  size_t size = requested ? requested : min;
  return size >= min && size >= WL_SPI_BLOCK_MIN && size <= WL_SPI_BLOCK_MAX ? size : 0;
}

static inline void wl_spi_stage(uint8_t *block, size_t size, const uint8_t *data, size_t n) {
  if (n) memcpy(block, data, n);
  memset(block + n, 0, size - n);
}

static inline wl_err_t wl_spi_receive(wl_packet_port_t *port, uint8_t *block, size_t size,
                                      size_t rx_frame_max) {
  size_t n;
  wl_err_t err = wl_packet_length16_crc16_decode(block, size, &n);
  if (err != WL_OK) return err;
  if (n > rx_frame_max) return WL_ERR_FRAME_TOO_LONG;
  /* Count valid wire frames, including a final transfer during port stop.
   * A full ring has its own drop counter. */
  return wl_packet_rx_push(port, block, n) == WL_ERR_WOULD_BLOCK ? WL_ERR_WOULD_BLOCK : WL_OK;
}

/* Unsigned elapsed time also handles a first poll late in the uptime epoch. */
static inline uint32_t wl_spi_poll_delay(uint32_t now, uint32_t last, uint32_t interval,
                                         bool started) {
  uint32_t elapsed = now - last;
  if (!started || elapsed >= interval) return 0;
  /* UINT32_MAX in a readiness hint means "no deadline", not a long poll. */
  uint32_t remaining = interval - elapsed;
  return remaining == UINT32_MAX ? UINT32_MAX - 1U : remaining;
}
#endif
