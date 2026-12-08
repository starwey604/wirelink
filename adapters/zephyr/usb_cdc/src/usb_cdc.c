/* SPDX-License-Identifier: Apache-2.0 */
#include "wirelink/zephyr/usb_cdc.h"
#include "wirelink/zephyr/detail/timeout.h"
#include "wirelink/endpoint.h"
#ifdef CONFIG_WIRELINK_ZEPHYR_USB_CDC_DEVICE
#include "usb_cdc_device.h"
#endif
#include <errno.h>
#include <limits.h>
#include <string.h>
#include <zephyr/drivers/uart.h>

enum { ACTIVE, RX_PAUSED, RX_RESET, TX_ACTIVE, TX_DONE, LINK_LOST, DTR_HIGH, IO_ERROR };
#define CDC_BINDINGS 8U
/* Driver callbacks carry a generation rather than an adapter address. The
 * binding is looked up and used under one lock, including the final wake. */
static struct k_spinlock callback_lock;
static struct {
  wl_zephyr_usb_cdc_t *adapter;
  uintptr_t generation;
} bindings[CDC_BINDINGS];
static uintptr_t next_generation = CDC_BINDINGS;
static const wl_transport_ops_t transport_ops;

/* Called under callback_lock. Only service publishes the retained packet token. */
static void finish_tx(wl_zephyr_usb_cdc_t *a, unsigned event) {
  a->api->irq_tx_disable(a->config.uart);
  a->tx_data = NULL;
  a->tx_remaining = 0;
  a->tx_completion = event;
  atomic_set_bit(&a->flags, TX_DONE);
}

static void link_loss(wl_zephyr_usb_cdc_t *a) {
  if (a->dtr_seen) atomic_inc(&a->dtr_drops);
  a->dtr_seen = false;
  atomic_clear_bit(&a->flags, DTR_HIGH);
  atomic_set_bit(&a->flags, LINK_LOST);
  if (a->tx_data) {
    finish_tx(a, WL_PACKET_TX_ERROR);
    atomic_inc(&a->tx_aborts);
  }
  /* Fence old staged bytes from the next host until the owner resets RX. */
  a->api->irq_rx_disable(a->config.uart);
  atomic_set_bit(&a->flags, RX_RESET);
  wl_byte_fifo_note_gap(&a->fifo);
  k_sem_give(&a->wake);
}

void wl_zephyr_usb_cdc_notify_link_loss(wl_zephyr_usb_cdc_t *a) {
  k_spinlock_key_t key = k_spin_lock(&callback_lock);
  if (a && atomic_test_bit(&a->flags, ACTIVE)) link_loss(a);
  k_spin_unlock(&callback_lock, key);
}

static void sample_dtr(wl_zephyr_usb_cdc_t *a) {
#ifdef CONFIG_UART_LINE_CTRL
  uint32_t dtr;
  int err = uart_line_ctrl_get(a->config.uart, UART_LINE_CTRL_DTR, &dtr);
  if (err == 0) {
    if (dtr) {
      a->dtr_seen = true;
      atomic_set_bit(&a->flags, DTR_HIGH);
    } else if (a->dtr_seen) {
      link_loss(a);
    }
  } else if (err != -ENOSYS && err != -ENOTSUP) {
    atomic_inc(&a->errors);
    atomic_set_bit(&a->flags, IO_ERROR);
  }
#else
  (void)a;
#endif
}

void wl_zephyr_usb_cdc_notify_line_state(wl_zephyr_usb_cdc_t *a) {
  k_spinlock_key_t key = k_spin_lock(&callback_lock);
  if (a && atomic_test_bit(&a->flags, ACTIVE)) {
    /* CDC-ACM line_ctrl_get reads the driver's cached line state. Sample at
     * the edge, so a close/reopen between two owner steps still loses the link. */
    sample_dtr(a);
    k_sem_give(&a->wake);
  }
  k_spin_unlock(&callback_lock, key);
}

static wl_packet_submit_t submit(wl_transport_t *transport, const uint8_t *data, size_t n,
                                 wl_packet_token_t token) {
  wl_zephyr_usb_cdc_t *a = (wl_zephyr_usb_cdc_t *)transport;
  k_spinlock_key_t key = k_spin_lock(&callback_lock);
  wl_packet_submit_t result = WL_PACKET_FAILED;
  if (data && n && atomic_test_bit(&a->flags, ACTIVE) &&
      (!a->config.require_dtr || atomic_test_bit(&a->flags, DTR_HIGH))) {
    if (atomic_test_and_set_bit(&a->flags, TX_ACTIVE)) {
      result = WL_PACKET_BUSY;
    } else {
      a->tx_data = data;
      a->tx_remaining = n;
      a->tx_token = token;
      a->api->irq_tx_enable(a->config.uart);
      result = WL_PACKET_STARTED;
    }
  }
  k_spin_unlock(&callback_lock, key);
  return result;
}

static bool receive(wl_zephyr_usb_cdc_t *a, bool *wake) {
  wl_span_t span;
  atomic_inc(&a->rx_irqs);
  if (wl_byte_fifo_reserve(&a->fifo, &span) != WL_OK) {
    a->api->irq_rx_disable(a->config.uart);
    atomic_set_bit(&a->flags, RX_PAUSED);
    atomic_inc(&a->rx_pauses);
    *wake = true;
    return false;
  }
  int n = a->api->fifo_read(a->config.uart, span.data, (int)MIN(span.length, INT_MAX));
  if (n <= 0) {
    (void)wl_byte_fifo_commit(&a->fifo, 0);
    if (n < 0) {
      atomic_inc(&a->errors);
      atomic_set_bit(&a->flags, IO_ERROR);
      wl_byte_fifo_note_gap(&a->fifo);
      *wake = true;
    }
    return false;
  }
  a->rx_unnotified += (size_t)n;
  if (a->config.disable_rx_batching || memchr(span.data, 0, (size_t)n) ||
      a->rx_unnotified >= MIN(a->fifo.storage.length / 2U, 256U)) {
    a->rx_unnotified = 0;
    *wake = true;
  }
  (void)wl_byte_fifo_commit(&a->fifo, (size_t)n);
  atomic_add(&a->rx_bytes, n);
  return true;
}

static bool transmit(wl_zephyr_usb_cdc_t *a, bool *wake) {
  atomic_inc(&a->tx_irqs);
  if (!a->tx_data) return false;
  int n = a->api->fifo_fill(a->config.uart, a->tx_data, (int)MIN(a->tx_remaining, INT_MAX));
  if (n == 0) return false;
  if (n < 0 || (size_t)n > a->tx_remaining) {
    atomic_inc(&a->errors);
    finish_tx(a, WL_PACKET_TX_ERROR);
  } else {
    atomic_add(&a->tx_bytes, n);
    a->tx_data += n;
    a->tx_remaining -= (size_t)n;
    if (a->tx_remaining) return true;
    finish_tx(a, WL_PACKET_CONSUMED | WL_PACKET_DRAINED);
  }
  *wake = true;
  return false;
}

static void uart_callback(const struct device *uart, void *context) {
  uintptr_t generation = (uintptr_t)context;
  size_t slot = generation % CDC_BINDINGS;
  k_spinlock_key_t key = k_spin_lock(&callback_lock);
  wl_zephyr_usb_cdc_t *a = bindings[slot].adapter;
  if (a && bindings[slot].generation == generation && atomic_test_bit(&a->flags, ACTIVE)) {
    bool wake = false;
    for (unsigned i = 0; i < 32U; ++i) {
      a->api->irq_update(uart);
      if (a->api->irq_is_pending(uart) <= 0) break;
      bool progress = false;
      if (!atomic_test_bit(&a->flags, RX_RESET) && !atomic_test_bit(&a->flags, RX_PAUSED) &&
          a->api->irq_rx_ready(uart) > 0) progress = receive(a, &wake);
      if (a->api->irq_tx_ready(uart) > 0) progress |= transmit(a, &wake);
      if (!progress) break;
    }
    if (wake) k_sem_give(&a->wake);
  }
  k_spin_unlock(&callback_lock, key);
}

static uint32_t poll_delay(const wl_zephyr_usb_cdc_t *a, uint32_t now) {
  uint32_t elapsed = now - a->last_poll;
  return !a->polled || elapsed >= a->config.dtr_poll_ms ? 0 : a->config.dtr_poll_ms - elapsed;
}

static wl_io_readiness_t readiness(const wl_transport_t *t, uint32_t now) {
  const wl_zephyr_usb_cdc_t *a = (const wl_zephyr_usb_cdc_t *)t;
  wl_io_readiness_t r = wl_io_readiness_idle();
  if (!atomic_test_bit(&a->flags, ACTIVE)) return r;
  r.runnable = wl_byte_fifo_cobs_ready(&a->fifo, a->stream) ||
      atomic_test_bit(&a->flags, TX_DONE) || atomic_test_bit(&a->flags, IO_ERROR) ||
      atomic_test_bit(&a->flags, RX_RESET) || (a->session && atomic_test_bit(&a->flags, LINK_LOST));
  r.blocked = atomic_test_bit(&a->flags, TX_ACTIVE) || atomic_test_bit(&a->flags, RX_PAUSED);
  if (a->config.dtr_poll_ms) wl_io_readiness_merge(&r, wl_io_readiness_at(poll_delay(a, now)));
  return r;
}

static wl_err_t service(wl_transport_t *t, uint32_t now) {
  wl_zephyr_usb_cdc_t *a = (wl_zephyr_usb_cdc_t *)t;
  if (!atomic_test_bit(&a->flags, ACTIVE)) return WL_OK;
  (void)k_sem_take(&a->wake, K_NO_WAIT);
  k_spinlock_key_t key = k_spin_lock(&callback_lock);
  if (a->config.dtr_poll_ms && !poll_delay(a, now)) {
    sample_dtr(a);
    a->last_poll = now;
    a->polled = true;
  }
  unsigned completion = 0;
  wl_packet_token_t token = a->tx_token;
  if (atomic_test_and_clear_bit(&a->flags, TX_DONE)) {
    completion = a->tx_completion;
    atomic_clear_bit(&a->flags, TX_ACTIVE);
  }
  if (atomic_test_and_clear_bit(&a->flags, RX_RESET)) {
    /* RX IRQs have been off since the loss. Everything staged is from the
     * previous connection. Resume at a fresh COBS boundary, not mid-frame. */
    wl_span_t stale;
    while ((stale = wl_byte_fifo_peek(&a->fifo)).length)
      (void)wl_byte_fifo_consume(&a->fifo, stale.length);
    (void)wl_byte_fifo_take_gap(&a->fifo);
    (void)wl_packet_stream_abort_rx(a->stream);
    a->rx_unnotified = 0;
    atomic_clear_bit(&a->flags, RX_PAUSED);
    a->api->irq_rx_enable(a->config.uart);
  }
  k_spin_unlock(&callback_lock, key);
  wl_err_t result = completion ? wl_packet_tx_publish(a->port, token, completion) : WL_OK;
  wl_err_t input = wl_byte_fifo_to_cobs(&a->fifo, a->stream, 16U);
  key = k_spin_lock(&callback_lock);
  if (atomic_test_bit(&a->flags, RX_PAUSED) && !atomic_test_bit(&a->flags, RX_RESET) &&
      wl_byte_fifo_has_space(&a->fifo)) {
    atomic_clear_bit(&a->flags, RX_PAUSED);
    a->api->irq_rx_enable(a->config.uart);
  }
  /* A disconnect during the pump is a session edge, not a fatal I/O error. */
  if (input == WL_ERR_IO && atomic_test_bit(&a->flags, RX_RESET)) input = WL_OK;
  k_spin_unlock(&callback_lock, key);
  if (atomic_test_and_clear_bit(&a->flags, IO_ERROR)) return WL_ERR_IO;
  return result == WL_OK && input != WL_ERR_WOULD_BLOCK ? input : result;
}

static int take_link_loss(wl_transport_t *t) {
  return atomic_test_and_clear_bit(&((wl_zephyr_usb_cdc_t *)t)->flags, LINK_LOST);
}

static void notify(wl_transport_t *t) {
  k_sem_give(&((wl_zephyr_usb_cdc_t *)t)->wake);
}

static wl_err_t wait(wl_transport_t *t, uint32_t ms) {
  wl_zephyr_usb_cdc_t *a = (wl_zephyr_usb_cdc_t *)t;
  return k_sem_take(&a->wake, wl_zephyr_timeout_ms(ms)) == 0 ? WL_OK : WL_ERR_NO_DATA;
}

static wl_err_t stop(wl_transport_t *t) {
  wl_zephyr_usb_cdc_t *a = (wl_zephyr_usb_cdc_t *)t;
  k_spinlock_key_t key = k_spin_lock(&callback_lock);
  if (bindings[a->binding].adapter != a) {
    k_spin_unlock(&callback_lock, key);
    return WL_OK;
  }
  bool stopping = atomic_test_and_clear_bit(&a->flags, ACTIVE);
  bool pending = false;
  if (stopping) {
    a->api->irq_rx_disable(a->config.uart);
    a->api->irq_tx_disable(a->config.uart);
    a->api->irq_callback_set(a->config.uart, NULL, NULL);
    a->tx_data = NULL;
    pending = atomic_test_and_clear_bit(&a->flags, TX_ACTIVE);
  }
  k_spin_unlock(&callback_lock, key);
  if (stopping) {
    wl_packet_stop(a->port);
    (void)wl_packet_stream_abort_rx(a->stream);
    if (pending) (void)wl_packet_tx_publish(a->port, a->tx_token, WL_PACKET_TX_ERROR);
  }
#ifdef CONFIG_WIRELINK_ZEPHYR_USB_CDC_DEVICE
  if (a->device_enabled) {
    wl_err_t result = wl_zephyr_usb_cdc_device_disable();
    if (result != WL_OK) return result;
    a->device_enabled = false;
  }
#endif
  /* Keep the UART reserved across a failed USBD disable and close retry. */
  key = k_spin_lock(&callback_lock);
  bindings[a->binding].adapter = NULL;
  k_spin_unlock(&callback_lock, key);
  return WL_OK;
}

static wl_err_t attach(wl_transport_t *t, const wl_transport_attach_t *info) {
  wl_zephyr_usb_cdc_t *a = (wl_zephyr_usb_cdc_t *)t;
  const wl_zephyr_usb_cdc_config_t config = a->config;
  if (info->framing != WL_NODE_COBS_CRC16 || !info->stream || !config.uart ||
      !device_is_ready(config.uart)) return WL_ERR_INVALID_ARG;
#ifndef CONFIG_WIRELINK_ZEPHYR_USB_CDC_DEVICE
  if (config.auto_enable) return WL_ERR_NOT_SUPPORTED;
#endif
  const struct uart_driver_api *api = DEVICE_API_GET(uart, config.uart);
  if (!api || !api->irq_callback_set || !api->irq_update || !api->irq_is_pending ||
      !api->irq_rx_ready || !api->irq_tx_ready || !api->irq_rx_enable || !api->irq_rx_disable ||
      !api->irq_tx_enable || !api->irq_tx_disable || !api->fifo_read || !api->fifo_fill)
    return WL_ERR_NOT_SUPPORTED;

  k_spinlock_key_t key = k_spin_lock(&callback_lock);
  size_t slot = CDC_BINDINGS;
  for (size_t i = 0; i < CDC_BINDINGS; ++i) {
    if (bindings[i].adapter && bindings[i].adapter->config.uart == config.uart) {
      k_spin_unlock(&callback_lock, key);
      return WL_ERR_BUSY;
    }
    if (!bindings[i].adapter) slot = i;
  }
  if (slot == CDC_BINDINGS || next_generation > UINTPTR_MAX - CDC_BINDINGS) {
    k_spin_unlock(&callback_lock, key);
    return WL_ERR_NO_SPACE;
  }
  memset(a, 0, sizeof(*a));
  a->config = config;
  a->transport.ops = &transport_ops;
  wl_err_t err = wl_byte_fifo_init(&a->fifo, config.fifo_storage, NULL, NULL);
  if (err != WL_OK) {
    k_spin_unlock(&callback_lock, key);
    return err;
  }
  a->api = api;
  a->port = info->port;
  a->stream = info->stream;
  a->session = info->session_role != WL_SESSION_NONE;
  a->binding = slot;
  bindings[slot].adapter = a;
  bindings[slot].generation = next_generation + slot;
  next_generation += CDC_BINDINGS;
  k_sem_init(&a->wake, 0, 1);
  api->irq_callback_set(config.uart, uart_callback, (void *)bindings[slot].generation);
  atomic_set_bit(&a->flags, ACTIVE);
  sample_dtr(a);
  api->irq_rx_enable(config.uart);
  k_spin_unlock(&callback_lock, key);
#ifdef CONFIG_WIRELINK_ZEPHYR_USB_CDC_DEVICE
  if (config.auto_enable) {
    err = wl_zephyr_usb_cdc_device_enable(a);
    a->device_enabled = err == WL_OK;
    if (err != WL_OK) (void)stop(t);
  }
#endif
  return err;
}

static const wl_transport_ops_t transport_ops = {
  .attach = attach, .submit = submit, .notify = notify, .wait = wait, .service = service,
  .readiness = readiness, .stop = stop, .take_link_loss = take_link_loss,
};

wl_transport_t *wl_zephyr_usb_cdc_transport(wl_zephyr_usb_cdc_t *a,
    const wl_zephyr_usb_cdc_config_t *config) {
  if (!a || !config) return NULL;
  a->transport.ops = &transport_ops;
  a->config = *config;
  return &a->transport;
}

void wl_zephyr_usb_cdc_get_stats(const wl_zephyr_usb_cdc_t *a, wl_zephyr_usb_cdc_stats_t *out) {
  if (!a || !out) return;
#define READ(field) out->field = (uint32_t)atomic_get(&a->field)
  READ(rx_irqs);
  READ(rx_bytes);
  READ(rx_pauses);
  READ(tx_irqs);
  READ(tx_bytes);
  READ(dtr_drops);
  READ(tx_aborts);
  READ(errors);
#undef READ
  out->started = atomic_test_bit(&a->flags, ACTIVE);
  out->dtr_high = atomic_test_bit(&a->flags, DTR_HIGH);
  out->tx_active = atomic_test_bit(&a->flags, TX_ACTIVE);
}
