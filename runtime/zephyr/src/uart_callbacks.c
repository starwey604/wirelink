/* SPDX-License-Identifier: Apache-2.0 */
#include "wirelink/zephyr/detail/callback_guard.h"

/* IRQ, CDC and DMA can all install a callback on a UART. Check ownership
 * across families at attach time, never on the callback's hot path. */
static struct k_spinlock devices_lock;
static struct wl_zephyr_cb_slot *devices;

wl_err_t wl_zephyr_cb_claim_locked(wl_zephyr_cb_table_t *t, const struct device *dev,
                                   void *adapter, uint8_t *index, uintptr_t *token) {
  k_spinlock_key_t key = k_spin_lock(&devices_lock);
  for (struct wl_zephyr_cb_slot *s = devices; s; s = s->next_device) {
    if (s->dev == dev) {
      k_spin_unlock(&devices_lock, key);
      return WL_ERR_BUSY;
    }
  }
  unsigned i = 0U;
  while (i < WL_ZEPHYR_CB_SLOTS && t->slots[i].dev) ++i;
  if (i == WL_ZEPHYR_CB_SLOTS || t->generation > UINTPTR_MAX - WL_ZEPHYR_CB_SLOTS) {
    k_spin_unlock(&devices_lock, key);
    return WL_ERR_NO_SPACE;
  }
  struct wl_zephyr_cb_slot *s = &t->slots[i];
  s->dev = dev;
  s->next_device = devices;
  devices = s;
  k_spin_unlock(&devices_lock, key);

  t->generation += WL_ZEPHYR_CB_SLOTS;
  s->generation = t->generation + i;
  s->adapter = adapter;
  k_sem_init(&s->idle, 0, 1);
  *index = (uint8_t)i;
  *token = s->generation;
  return WL_OK;
}

void wl_zephyr_cb_unbind_locked(wl_zephyr_cb_table_t *t, uint8_t index) {
  struct wl_zephyr_cb_slot *s = &t->slots[index];
  k_spinlock_key_t key = k_spin_lock(&devices_lock);
  struct wl_zephyr_cb_slot **p = &devices;
  while (*p != s) p = &(*p)->next_device;
  *p = s->next_device;
  s->dev = NULL;
  k_spin_unlock(&devices_lock, key);
  s->adapter = NULL;
}
