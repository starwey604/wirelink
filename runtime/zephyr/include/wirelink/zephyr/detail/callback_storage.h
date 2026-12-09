/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WIRELINK_ZEPHYR_DETAIL_CALLBACK_STORAGE_H
#define WIRELINK_ZEPHYR_DETAIL_CALLBACK_STORAGE_H

#include <stdint.h>
#include <zephyr/kernel.h>

/* Embedded storage only; callback operations are private to the adapters. */
struct wl_zephyr_cb_node {
  struct wl_zephyr_cb_node *next;
  uintptr_t id;
};

typedef struct {
  struct k_spinlock lock;
  unsigned active;
} wl_zephyr_inflight_t;
#endif
