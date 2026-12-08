/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WIRELINK_SPI_H_
#define WIRELINK_SPI_H_

#include "wirelink/transport.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct wl_spi wl_spi_t;
typedef struct {
  const char *device;
  uint32_t speed_hz;       /* Zero preserves the kernel device speed. */
  uint8_t mode;            /* CPOL/CPHA, 0..3. */
  uint8_t bits_per_word;   /* Zero or 8. */
  size_t block_size;       /* Exact bytes per CS assertion; zero uses node bounds. */
  const char *drdy_chip;   /* Optional gpiochip device. */
  uint32_t drdy_line;
  bool drdy_active_low;
  uint32_t poll_ms;        /* Zero disables periodic polls. */
  uint16_t inter_frame_delay_us;
  unsigned service_budget; /* Zero defaults to four exchanges per service. */
} wl_spi_config_t;

typedef struct {
  uint64_t received, sent, rejected, rx_drops, errors;
} wl_spi_stats_t;

wl_err_t wl_spi_open(wl_spi_t **out, const wl_spi_config_t *config, int *os_error);
wl_transport_t *wl_spi_transport(wl_spi_t *spi);
/* Close after node quiescence and after all external notifiers have joined. */
void wl_spi_close(wl_spi_t *spi);
/* Owner-thread snapshot. */
wl_spi_stats_t wl_spi_stats(const wl_spi_t *spi);

#ifdef __cplusplus
}
#endif
#endif
