/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WL_LINUX_SPI_INTERNAL_H_
#define WL_LINUX_SPI_INTERNAL_H_
#include "wirelink/spi.h"

/* Only device ioctls are substituted; fd ownership, poll and wake stay real. */
typedef struct {
  int (*control)(void *user, int fd, unsigned long request, void *arg);
  void *user;
} wl_spi_backend_t;

wl_err_t wl_spi_open_with_backend(wl_spi_t **out, const wl_spi_config_t *config, int *os_error,
                                  const wl_spi_backend_t *backend);
#endif
