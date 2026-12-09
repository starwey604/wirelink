/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WIRELINK_ZEPHYR_DETAIL_CALLBACK_GUARD_H
#define WIRELINK_ZEPHYR_DETAIL_CALLBACK_GUARD_H

#include "wirelink/types.h"
#include "wirelink/zephyr/detail/callback_storage.h"
#include <stdatomic.h>

enum { WL_ZEPHYR_CB_SLOTS = 8 };

struct wl_zephyr_cb_slot {
  struct wl_zephyr_cb_slot *next_device;
  const struct device *dev;
  void *adapter;
  uintptr_t generation;
  unsigned active;
  struct k_sem idle;
};

typedef struct {
  struct k_spinlock lock;
  struct wl_zephyr_cb_slot slots[WL_ZEPHYR_CB_SLOTS];
  uintptr_t generation;
} wl_zephyr_cb_table_t;

/* Caller holds its table lock. Only claim/unbind synchronize across driver
 * families; unrelated ISRs retain independent locks and eight slots each. */
wl_err_t wl_zephyr_cb_claim_locked(wl_zephyr_cb_table_t *t, const struct device *dev,
                                   void *adapter, uint8_t *index, uintptr_t *token);
void wl_zephyr_cb_unbind_locked(wl_zephyr_cb_table_t *t, uint8_t index);

/* Success leaves the lock held, including across the IRQ callback's final wake. */
static ALWAYS_INLINE void *wl_zephyr_cb_lock(wl_zephyr_cb_table_t *t, uintptr_t token,
                                              k_spinlock_key_t *key) {
  *key = k_spin_lock(&t->lock);
  struct wl_zephyr_cb_slot *s = &t->slots[token % WL_ZEPHYR_CB_SLOTS];
  if (s->adapter && s->generation == token) return s->adapter;
  k_spin_unlock(&t->lock, *key);
  return NULL;
}

static inline void *wl_zephyr_cb_enter(wl_zephyr_cb_table_t *t, uintptr_t token) {
  k_spinlock_key_t key;
  void *adapter = wl_zephyr_cb_lock(t, token, &key);
  if (adapter) {
    ++t->slots[token % WL_ZEPHYR_CB_SLOTS].active;
    k_spin_unlock(&t->lock, key);
  }
  return adapter;
}

static inline void wl_zephyr_cb_leave(wl_zephyr_cb_table_t *t, uintptr_t token) {
  struct wl_zephyr_cb_slot *s = &t->slots[token % WL_ZEPHYR_CB_SLOTS];
  k_spinlock_key_t key = k_spin_lock(&t->lock);
  if (--s->active == 0U) k_sem_give(&s->idle);
  k_spin_unlock(&t->lock, key);
}

static inline void wl_zephyr_cb_release_and_wait(wl_zephyr_cb_table_t *t, uint8_t index) {
  struct wl_zephyr_cb_slot *s = &t->slots[index];
  k_spinlock_key_t key = k_spin_lock(&t->lock);
  s->adapter = NULL;
  /* Keep dev reserved so another attach cannot recycle the slot or its semaphore. */
  while (s->active) {
    k_spin_unlock(&t->lock, key);
    (void)k_sem_take(&s->idle, K_FOREVER);
    key = k_spin_lock(&t->lock);
  }
  wl_zephyr_cb_unbind_locked(t, index);
  k_spin_unlock(&t->lock, key);
}

typedef struct {
  struct k_spinlock lock;
  struct wl_zephyr_cb_node *head;
  _Atomic uintptr_t last_id; /* GPIO callbacks snapshot this before taking the lock. */
} wl_zephyr_cb_registry_t;

static inline bool wl_zephyr_cb_contains_locked(const wl_zephyr_cb_registry_t *r,
                                                 const struct wl_zephyr_cb_node *node) {
  for (const struct wl_zephyr_cb_node *p = r->head; p; p = p->next)
    if (p == node) return true;
  return false;
}

static inline wl_err_t wl_zephyr_cb_register_locked(wl_zephyr_cb_registry_t *r,
                                                     struct wl_zephyr_cb_node *node) {
  if (wl_zephyr_cb_contains_locked(r, node)) return WL_ERR_BUSY;
  uintptr_t id = atomic_load(&r->last_id);
  if (id == UINTPTR_MAX) return WL_ERR_ID_EXHAUSTED;
  node->id = id + 1U;
  node->next = r->head;
  r->head = node;
  atomic_store(&r->last_id, node->id);
  return WL_OK;
}

static inline void wl_zephyr_cb_unlink_locked(wl_zephyr_cb_registry_t *r,
                                               struct wl_zephyr_cb_node *node) {
  struct wl_zephyr_cb_node **p = &r->head;
  while (*p != node) p = &(*p)->next;
  *p = node->next;
}

static inline struct wl_zephyr_cb_node *wl_zephyr_cb_find_locked(
    const wl_zephyr_cb_registry_t *r, uintptr_t id) {
  for (struct wl_zephyr_cb_node *p = r->head; p; p = p->next)
    if (p->id == id) return p;
  return NULL;
}

static inline void wl_zephyr_inflight_enter(wl_zephyr_inflight_t *g) {
  k_spinlock_key_t key = k_spin_lock(&g->lock);
  ++g->active;
  k_spin_unlock(&g->lock, key);
}

static inline void wl_zephyr_inflight_leave(wl_zephyr_inflight_t *g, struct k_sem *wake,
                                            const atomic_t *flags, int stopping) {
  k_spinlock_key_t key = k_spin_lock(&g->lock);
  if (--g->active == 0U && atomic_test_bit(flags, stopping)) k_sem_give(wake);
  k_spin_unlock(&g->lock, key);
}

static inline bool wl_zephyr_inflight_busy(wl_zephyr_inflight_t *g) {
  k_spinlock_key_t key = k_spin_lock(&g->lock);
  bool busy = g->active != 0U;
  k_spin_unlock(&g->lock, key);
  return busy;
}
#endif
