/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WL_USB_CTRL_PROTOCOL_H
#define WL_USB_CTRL_PROTOCOL_H
#include <stdint.h>

enum {
  WL_CTRL_IN = 0xc1, WL_CTRL_OUT = 0x41,
  WL_CTRL_INFO = 0x50, WL_CTRL_WRITE, WL_CTRL_READ, WL_CTRL_RESET,
  WL_CTRL_READY = 1, WL_CTRL_FULL = 2, WL_CTRL_INFO_SIZE = 12,
  WL_CTRL_MIN = 16, WL_CTRL_MAX = 512
};

static inline uint16_t wl_ctrl_get16(const uint8_t *p) {
  return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static inline void wl_ctrl_put16(uint8_t *p, uint16_t value) {
  p[0] = (uint8_t)value;
  p[1] = (uint8_t)(value >> 8);
}
#endif
