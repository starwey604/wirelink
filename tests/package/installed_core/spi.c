/* SPDX-License-Identifier: Apache-2.0 */
#include <wirelink/spi.h>

int main(void) {
  wl_spi_t *adapter;
  return wl_spi_open(&adapter, &(wl_spi_config_t){0}, NULL) != WL_ERR_INVALID_ARG;
}
