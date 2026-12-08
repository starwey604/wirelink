/* SPDX-License-Identifier: Apache-2.0 */
#include "wirelink/zephyr/spi.h"
#include "wirelink/zephyr/detail/timeout.h"
#include "../../../spi_common/block.h"
#include <errno.h>
#include <limits.h>
#ifdef CONFIG_DCACHE
#include <zephyr/cache.h>
#ifdef CONFIG_CACHE_ESP32
#include <esp_cache.h>
#endif
#endif

enum { ACTIVE, STOPPING, DRDY_PENDING, XFER_ACTIVE, TX_PENDING, TX_ARMED, HW_READY };

static struct k_spinlock registry_lock;
static wl_zephyr_spi_t *bindings;
static atomic_t last_id;

static void notify(wl_transport_t *t) { k_sem_give(&((wl_zephyr_spi_t *)t)->wake); }

static bool running(const wl_zephyr_spi_t *a) {
  return atomic_test_bit(&a->flags, ACTIVE) && !atomic_test_bit(&a->flags, STOPPING);
}

static wl_err_t driver_error(int err) {
  if (err == -ENOSYS || err == -ENOTSUP) return WL_ERR_NOT_SUPPORTED;
  if (err == -EBUSY) return WL_ERR_BUSY;
  if (err == -EINVAL) return WL_ERR_INVALID_ARG;
  return WL_ERR_IO;
}

#ifdef CONFIG_DCACHE
static size_t cache_line(wl_span_t s) {
  if (sys_cache_is_ptr_uncached(s.data)) return 0;
#ifdef CONFIG_CACHE_CAN_SAY_MEM_COHERENCE
  if (sys_cache_is_mem_coherent(s.data)) return 0;
#endif
#ifdef CONFIG_CACHE_ESP32
  size_t first = esp_cache_get_line_size_by_addr(s.data);
  size_t last = esp_cache_get_line_size_by_addr(s.data + s.length - 1U);
  return MAX(first, last);
#else
  return sys_cache_data_line_size_get();
#endif
}
#endif

static int invalidate(wl_zephyr_spi_t *a) {
#ifdef CONFIG_DCACHE
  if (a->rx_cache_line)
    return sys_cache_data_invd_range(a->rx.buf, ROUND_UP(a->block_size, a->rx_cache_line));
#else
  (void)a;
#endif
  return 0;
}

static int prepare(wl_zephyr_spi_t *a) {
#ifdef CONFIG_DCACHE
  if (a->tx_cache_line) {
    int err = sys_cache_data_flush_range(a->tx.buf, ROUND_UP(a->block_size, a->tx_cache_line));
    if (err) return err;
  }
#endif
  return invalidate(a);
}

static bool receive(wl_zephyr_spi_t *a) {
  wl_err_t err = wl_spi_receive(a->port, a->rx.buf, a->block_size, a->rx_frame_max);
  if (err == WL_ERR_NO_DATA) return false;
  if (err == WL_OK) atomic_inc(&a->received);
  else if (err == WL_ERR_WOULD_BLOCK) atomic_inc(&a->rx_drops);
  else atomic_inc(&a->rejected);
  return true;
}

static int level(const wl_zephyr_spi_t *a) {
#ifdef CONFIG_GPIO
  if (a->config.drdy.port) return gpio_pin_get_dt(&a->config.drdy);
#else
  (void)a;
#endif
  return 0;
}

#ifdef CONFIG_GPIO
static void drdy_edge(const struct device *dev, struct gpio_callback *cb, gpio_port_pins_t pins) {
  /* GPIO supplies a callback address, not a user context. If close/rebind
   * wins the lock while this ISR is entering, ignore the newer binding. */
  uintptr_t issued = (uintptr_t)atomic_get(&last_id);
  k_spinlock_key_t key = k_spin_lock(&registry_lock);
  for (wl_zephyr_spi_t *a = bindings; a; a = a->next_binding) {
    if (a->binding_id <= issued && &a->drdy_cb == cb && a->config.drdy.port == dev &&
        (pins & BIT(a->config.drdy.pin)) && running(a)) {
      atomic_set_bit(&a->flags, DRDY_PENDING);
      wl_packet_activity(a->port);
      break;
    }
  }
  k_spin_unlock(&registry_lock, key);
}
#endif

static wl_err_t controller_exchange(wl_zephyr_spi_t *a, const uint8_t *data, size_t n,
                                    bool *nonidle) {
  atomic_clear_bit(&a->flags, DRDY_PENDING);
  wl_spi_stage(a->tx.buf, a->block_size, data, n);
  int err = prepare(a);
  if (!err) err = spi_transceive_dt(&a->config.spi, &a->tx_set, &a->rx_set);
  if (!err) err = invalidate(a);
  if (err) {
    atomic_inc(&a->errors);
    return driver_error(err);
  }
  *nonidle = receive(a);
  int active = level(a);
  if (active > 0) atomic_set_bit(&a->flags, DRDY_PENDING);
  if (active < 0) atomic_inc(&a->errors);
  return WL_OK;
}

#if defined(CONFIG_SPI_PERIPHERAL) && defined(CONFIG_SPI_ASYNC)
#define WL_SPI_HAS_PERIPHERAL 1
static void signal_drdy(wl_zephyr_spi_t *a, int value) {
#ifdef CONFIG_GPIO
  if (a->config.drdy.port && gpio_pin_set_dt(&a->config.drdy, value)) atomic_inc(&a->errors);
#else
  (void)a;
  (void)value;
#endif
}

static void fail_token(wl_zephyr_spi_t *a, int flag, wl_packet_token_t token) {
  if (atomic_test_and_clear_bit(&a->flags, flag))
    (void)wl_packet_tx_publish(a->port, token, WL_PACKET_TX_ERROR);
}

static void peripheral_cb(const struct device *dev, int result, void *context);

/* The driver may complete before its submission returns. Never hold a lock
 * across the driver call, or raise DRDY on behalf of an older arm. */
static int arm(wl_zephyr_spi_t *a) {
  k_spinlock_key_t key = k_spin_lock(&a->state_lock);
  if (!running(a)) {
    atomic_clear_bit(&a->flags, XFER_ACTIVE);
    k_spin_unlock(&a->state_lock, key);
    return 0;
  }
  bool tx = atomic_test_and_clear_bit(&a->flags, TX_PENDING);
  if (tx) {
    a->armed_tx_token = a->pending_tx_token;
    atomic_set_bit(&a->flags, TX_ARMED);
  }
  wl_spi_stage(a->tx.buf, a->block_size, tx ? a->pending_tx_data : NULL,
               tx ? a->pending_tx_len : 0);
  uint32_t seq = ++a->arm_sequence;
  atomic_set_bit(&a->flags, XFER_ACTIVE);
  k_spin_unlock(&a->state_lock, key);

  int err = prepare(a);
  if (!err) err = spi_transceive_cb(a->config.spi.bus, &a->config.spi.config,
      &a->tx_set, &a->rx_set, peripheral_cb, (void *)a->binding_id);
  key = k_spin_lock(&a->state_lock);
  if (err) {
    atomic_inc(&a->errors);
    atomic_clear_bit(&a->flags, XFER_ACTIVE);
    fail_token(a, TX_ARMED, a->armed_tx_token);
    fail_token(a, TX_PENDING, a->pending_tx_token);
    notify(&a->transport);
  } else if (seq == a->arm_sequence && atomic_test_bit(&a->flags, XFER_ACTIVE)) {
    atomic_set_bit(&a->flags, HW_READY);
    if (running(a) && (tx || atomic_test_bit(&a->flags, TX_PENDING))) signal_drdy(a, 1);
  }
  k_spin_unlock(&a->state_lock, key);
  return err;
}

static void peripheral_cb(const struct device *dev, int result, void *context) {
  (void)dev;
  k_spinlock_key_t key = k_spin_lock(&registry_lock);
  wl_zephyr_spi_t *a = bindings;
  while (a && a->binding_id != (uintptr_t)context) a = a->next_binding;
  if (a) atomic_inc(&a->callbacks_active);
  k_spin_unlock(&registry_lock, key);
  if (!a) return;

  key = k_spin_lock(&a->state_lock);
  ++a->arm_sequence;
  atomic_clear_bit(&a->flags, HW_READY);
  signal_drdy(a, 0);
  bool tx = atomic_test_and_clear_bit(&a->flags, TX_ARMED);
  wl_packet_token_t token = a->armed_tx_token;
  k_spin_unlock(&a->state_lock, key);
  if (result >= 0 && invalidate(a) == 0) {
    (void)receive(a);
    if (tx) atomic_inc(&a->sent);
  } else {
    result = -EIO;
    atomic_inc(&a->errors);
  }
  if (tx) (void)wl_packet_tx_publish(a->port, token,
      result < 0 ? WL_PACKET_TX_ERROR : WL_PACKET_DRAINED);
  (void)arm(a); /* Checks STOPPING before touching DMA buffers or rearming. */

  key = k_spin_lock(&registry_lock);
  if (atomic_dec(&a->callbacks_active) == 1 && atomic_test_bit(&a->flags, STOPPING))
    notify(&a->transport);
  k_spin_unlock(&registry_lock, key);
}
#endif

static wl_packet_submit_t submit(wl_transport_t *t, const uint8_t *data, size_t length,
                                 wl_packet_token_t token) {
  wl_zephyr_spi_t *a = (wl_zephyr_spi_t *)t;
  if (!running(a) || !data || length < 4 || length > a->block_size) return WL_PACKET_FAILED;
#ifdef WL_SPI_HAS_PERIPHERAL
  if (a->config.role == WL_ZEPHYR_SPI_ROLE_PERIPHERAL) {
    k_spinlock_key_t key = k_spin_lock(&a->state_lock);
    wl_packet_submit_t status = WL_PACKET_FAILED;
    if (atomic_test_bit(&a->flags, XFER_ACTIVE)) {
      status = WL_PACKET_BUSY;
      if (!atomic_test_bit(&a->flags, TX_PENDING) && !atomic_test_bit(&a->flags, TX_ARMED)) {
        a->pending_tx_data = data;
        a->pending_tx_len = length;
        a->pending_tx_token = token;
        atomic_set_bit(&a->flags, TX_PENDING);
        if (atomic_test_bit(&a->flags, HW_READY)) signal_drdy(a, 1);
        status = WL_PACKET_STARTED;
      }
    }
    k_spin_unlock(&a->state_lock, key);
    return status;
  }
#else
  (void)token;
#endif
  bool nonidle;
  if (controller_exchange(a, data, length, &nonidle) != WL_OK) return WL_PACKET_FAILED;
  atomic_inc(&a->sent);
  return WL_PACKET_SENT;
}

static wl_io_readiness_t readiness(const wl_transport_t *t, uint32_t now) {
  const wl_zephyr_spi_t *a = (const wl_zephyr_spi_t *)t;
  wl_io_readiness_t r = wl_io_readiness_idle();
  if (!running(a)) return r;
  if (a->config.role == WL_ZEPHYR_SPI_ROLE_PERIPHERAL) {
    r.blocked = atomic_test_bit(&a->flags, TX_PENDING) || atomic_test_bit(&a->flags, TX_ARMED);
  } else if (wl_packet_rx_available(a->port)) {
    if (atomic_test_bit(&a->flags, DRDY_PENDING) || level(a) != 0) return wl_io_readiness_at(0);
    if (a->config.poll_ms)
      return wl_io_readiness_at(wl_spi_poll_delay(now, a->last_poll, a->config.poll_ms, a->polled));
  }
  return r;
}

static wl_err_t service(wl_transport_t *t, uint32_t now) {
  wl_zephyr_spi_t *a = (wl_zephyr_spi_t *)t;
  if (!running(a) || a->config.role != WL_ZEPHYR_SPI_ROLE_CONTROLLER) return WL_OK;
  bool due = a->config.poll_ms && !wl_spi_poll_delay(now, a->last_poll, a->config.poll_ms, a->polled);
  for (unsigned i = 0; i < a->config.service_budget && wl_packet_rx_available(a->port); ++i) {
    if (!due && !atomic_test_bit(&a->flags, DRDY_PENDING)) {
      int active = level(a);
      if (active < 0) { atomic_inc(&a->errors); return driver_error(active); }
      if (!active) break;
    }
    if (i && a->config.inter_frame_delay_us) k_busy_wait(a->config.inter_frame_delay_us);
    a->polled = true;
    a->last_poll = now;
    bool nonidle;
    wl_err_t err = controller_exchange(a, NULL, 0, &nonidle);
    if (err != WL_OK) return err;
    due = !a->config.drdy.port && nonidle;
  }
  return WL_OK;
}

static void unlink_locked(wl_zephyr_spi_t *a) {
  wl_zephyr_spi_t **p = &bindings;
  while (*p != a) p = &(*p)->next_binding;
  *p = a->next_binding;
  atomic_clear_bit(&a->flags, ACTIVE);
}

static wl_err_t attach(wl_transport_t *t, const wl_transport_attach_t *info) {
  wl_zephyr_spi_t *a = (wl_zephyr_spi_t *)t;
  const wl_zephyr_spi_config_t *c = &a->config;
  size_t n = wl_spi_block_size(c->block_size, info);
  uintptr_t tx = (uintptr_t)c->tx_buf.data, rx = (uintptr_t)c->rx_buf.data;
  if (!n || !c->spi.bus || !spi_is_ready_dt(&c->spi) || c->service_budget > 16 ||
      c->role > WL_ZEPHYR_SPI_ROLE_PERIPHERAL || !tx || !rx ||
      c->tx_buf.length < n || c->rx_buf.length < n ||
      (tx <= rx ? rx - tx < c->tx_buf.length : tx - rx < c->rx_buf.length))
    return WL_ERR_INVALID_ARG;
  bool peripheral = c->role == WL_ZEPHYR_SPI_ROLE_PERIPHERAL;
  if (peripheral) {
#ifdef WL_SPI_HAS_PERIPHERAL
    if (!DEVICE_API_GET(spi, c->spi.bus)->transceive_async) return WL_ERR_NOT_SUPPORTED;
#else
    return WL_ERR_NOT_SUPPORTED;
#endif
  }
  if (SPI_WORD_SIZE_GET(c->spi.config.operation) != 8 ||
      (c->spi.config.operation & (SPI_HALF_DUPLEX | SPI_HOLD_ON_CS | SPI_TRANSFER_LSB |
                                  SPI_FRAME_FORMAT_TI | SPI_LINES_MASK)))
    return WL_ERR_INVALID_ARG;
  if (peripheral != (SPI_OP_MODE_GET(c->spi.config.operation) == SPI_OP_MODE_PERIPHERAL))
    return WL_ERR_INVALID_ARG;
  if (c->drdy.port) {
#ifdef CONFIG_GPIO
    if (!gpio_is_ready_dt(&c->drdy)) return WL_ERR_INVALID_ARG;
#else
    return WL_ERR_NOT_SUPPORTED;
#endif
  }
#ifdef CONFIG_DCACHE
  size_t tl = cache_line(c->tx_buf), rl = cache_line(c->rx_buf);
  if ((tl && (tx % tl || c->tx_buf.length % tl)) || (rl && (rx % rl || c->rx_buf.length % rl)))
    return WL_ERR_INVALID_ARG;
#endif
  k_spinlock_key_t key = k_spin_lock(&registry_lock);
  for (wl_zephyr_spi_t *b = bindings; b; b = b->next_binding) {
    if (a == b) {
      k_spin_unlock(&registry_lock, key);
      return WL_ERR_BUSY;
    }
  }
  if (atomic_get(&last_id) == LONG_MAX) {
    k_spin_unlock(&registry_lock, key);
    return WL_ERR_ID_EXHAUSTED;
  }
  a->binding_id = (uintptr_t)atomic_inc(&last_id) + 1U;
  a->next_binding = bindings;
  bindings = a;
  k_spin_unlock(&registry_lock, key);
#ifdef CONFIG_DCACHE
  a->tx_cache_line = tl;
  a->rx_cache_line = rl;
#endif
  a->port = info->port;
  a->rx_frame_max = info->rx_wire_max >= 4 ? info->rx_wire_max - 4 : 0;
  a->block_size = n;
  a->tx = (struct spi_buf){c->tx_buf.data, n};
  a->rx = (struct spi_buf){c->rx_buf.data, n};
  a->tx_set = (struct spi_buf_set){&a->tx, 1};
  a->rx_set = (struct spi_buf_set){&a->rx, 1};
  if (!c->service_budget) a->config.service_budget = 4;
  /* Keep the same owner across callback-driven arms. spi_context drivers
   * must not take their bus semaphore from the completion ISR. */
  if (peripheral) a->config.spi.config.operation |= SPI_LOCK_ON;
  a->drdy_registered = a->released = a->polled = false;
  k_sem_init(&a->wake, 0, 1);
  atomic_set(&a->flags, BIT(ACTIVE));
  int err = 0;
#ifdef CONFIG_GPIO
  if (c->drdy.port) {
    err = gpio_pin_configure_dt(&c->drdy, peripheral ? GPIO_OUTPUT_INACTIVE : GPIO_INPUT);
    if (!err && !peripheral) {
      gpio_init_callback(&a->drdy_cb, drdy_edge, BIT(c->drdy.pin));
      err = gpio_add_callback(c->drdy.port, &a->drdy_cb);
      if (!err) {
        err = gpio_pin_interrupt_configure_dt(&c->drdy, GPIO_INT_EDGE_TO_ACTIVE);
        if (!err) {
          int active = level(a);
          if (active > 0) atomic_set_bit(&a->flags, DRDY_PENDING);
          if (active < 0) {
            (void)gpio_pin_interrupt_configure_dt(&c->drdy, GPIO_INT_DISABLE);
            err = active;
          }
        }
        if (err) (void)gpio_remove_callback(c->drdy.port, &a->drdy_cb);
        else a->drdy_registered = true;
      }
    }
  }
#endif
#ifdef WL_SPI_HAS_PERIPHERAL
  if (!err && peripheral) err = arm(a);
#endif
  if (!err) return WL_OK;
  key = k_spin_lock(&registry_lock);
  unlink_locked(a);
  k_spin_unlock(&registry_lock, key);
  return driver_error(err);
}

static wl_err_t stop(wl_transport_t *t) {
  wl_zephyr_spi_t *a = (wl_zephyr_spi_t *)t;
  if (!atomic_test_bit(&a->flags, ACTIVE)) return WL_OK;
  bool peripheral = a->config.role == WL_ZEPHYR_SPI_ROLE_PERIPHERAL;
  atomic_set_bit(&a->flags, STOPPING);
#ifdef WL_SPI_HAS_PERIPHERAL
  if (peripheral) {
    k_spinlock_key_t key = k_spin_lock(&a->state_lock);
    signal_drdy(a, 0);
    fail_token(a, TX_PENDING, a->pending_tx_token);
    k_spin_unlock(&a->state_lock, key);
    /* Keep SPI_LOCK_ON held until the armed peripheral transfer completes
     * and all callbacks return. */
    if (atomic_test_bit(&a->flags, XFER_ACTIVE) || atomic_get(&a->callbacks_active))
      return WL_ERR_WOULD_BLOCK;
  }
#endif
  if (!a->released) {
#ifdef CONFIG_GPIO
    if (a->drdy_registered) {
      int err = gpio_pin_interrupt_configure_dt(&a->config.drdy, GPIO_INT_DISABLE);
      if (!err) err = gpio_remove_callback(a->config.drdy.port, &a->drdy_cb);
      if (err) return driver_error(err);
      a->drdy_registered = false;
    }
#endif
    int err = spi_release_dt(&a->config.spi);
    if (!peripheral && err && err != -ENOTSUP && err != -ENOSYS) return driver_error(err);
    a->released = true;
  }
  k_spinlock_key_t key = k_spin_lock(&registry_lock);
  bool busy = atomic_test_bit(&a->flags, XFER_ACTIVE) || atomic_get(&a->callbacks_active);
  if (!busy) unlink_locked(a);
  k_spin_unlock(&registry_lock, key);
  return busy ? WL_ERR_WOULD_BLOCK : WL_OK;
}

#ifdef CONFIG_MULTITHREADING
static wl_err_t wait(wl_transport_t *t, uint32_t ms) {
  return k_sem_take(&((wl_zephyr_spi_t *)t)->wake, wl_zephyr_timeout_ms(ms)) ? WL_ERR_NO_DATA : WL_OK;
}
#endif

static const wl_transport_ops_t ops = {.attach = attach, .submit = submit, .notify = notify,
  .service = service, .readiness = readiness, .stop = stop,
#ifdef CONFIG_MULTITHREADING
  .wait = wait,
#endif
};

wl_transport_t *wl_zephyr_spi_transport(wl_zephyr_spi_t *a, const wl_zephyr_spi_config_t *config) {
  if (!a || !config) return NULL;
  /* Initialize even automatic, non-zeroed caller storage. Never overwrite a
   * live binding (in particular a peripheral waiting for its final clocks). */
  k_spinlock_key_t key = k_spin_lock(&registry_lock);
  for (wl_zephyr_spi_t *b = bindings; b; b = b->next_binding) {
    if (a == b) {
      k_spin_unlock(&registry_lock, key);
      return NULL;
    }
  }
  wl_zephyr_spi_config_t cfg = *config;
  memset(a, 0, sizeof(*a));
  a->config = cfg;
  a->transport.ops = &ops;
  k_spin_unlock(&registry_lock, key);
  return &a->transport;
}
