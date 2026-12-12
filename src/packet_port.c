/* SPDX-License-Identifier: Apache-2.0 */
#include "wirelink/packet_port.h"

#include <stdbool.h>
#include <string.h>

_Static_assert(sizeof(atomic_uint_least32_t) == sizeof(uint_least32_t) &&
               _Alignof(atomic_uint_least32_t) == _Alignof(uint_least32_t),
               "packet port requires matching C/C++ atomic u32 storage");
_Static_assert(sizeof(atomic_bool) == sizeof(unsigned char) &&
               _Alignof(atomic_bool) == _Alignof(unsigned char),
               "packet port requires matching C/C++ atomic bool storage");

#define TX_ACTIVE 1U
#define TX_FLAGS 14U
#define TX_SHIFT 4U

static atomic_uint_least32_t instance_counter = 0;

wl_err_t wl_packet_instance_next(uint32_t *out) {
  if (out == NULL) return WL_ERR_INVALID_ARG;
  *out = 0U;
  if (!atomic_is_lock_free(&instance_counter)) return WL_ERR_NOT_SUPPORTED;
  uint_least32_t previous = atomic_load_explicit(&instance_counter, memory_order_relaxed);
  do {
    if (previous == UINT32_MAX) return WL_ERR_ID_EXHAUSTED;
  } while (!atomic_compare_exchange_weak_explicit(&instance_counter, &previous,
      previous + 1U, memory_order_relaxed, memory_order_relaxed));
  *out = (uint32_t)(previous + 1U);
  return WL_OK;
}

WL_HOT_ATTR wl_err_t wl_packet_rx_push(wl_packet_port_t *port,
                                       const uint8_t *data, size_t length) {
  if (port == NULL || data == NULL || length == 0U) return WL_ERR_INVALID_ARG;
  wl_packet_claim_t claim;
  wl_err_t error = wl_packet_rx_claim(port, length, &claim);
  if (error != WL_OK) return error;
  memcpy(claim.span.data, data, length);
  error = wl_packet_rx_commit(port, &claim, length);
  if (error != WL_OK) (void)wl_packet_rx_abort(port, &claim);
  return error;
}

wl_err_t wl_packet_init(wl_packet_port_t *port,
                        const wl_packet_config_t *config) {
  if (port == NULL || config == NULL || config->instance == 0U ||
      config->rx_meta == NULL || config->rx_storage == NULL || config->rx_unit_size == 0U ||
      config->submit == NULL) return WL_ERR_INVALID_ARG;
  const uint8_t slots = config->rx_slots ? config->rx_slots : WL_PACKET_RX_SLOTS;
  if (slots < 2U || slots > WL_PACKET_RX_SLOTS_MAX || (slots & (slots - 1U)) != 0U ||
      config->rx_unit_size > config->rx_storage_size / slots) return WL_ERR_INVALID_ARG;
  wl_packet_config_t value = *config;
  value.rx_slots = slots;
  memset(port, 0, sizeof(*port));
  port->config = value;
  port->rx_mask = (uint8_t)(slots - 1U);
  atomic_init(&port->write_cursor, 0U);
  atomic_init(&port->read_cursor, 0U);
  atomic_init(&port->tx_state, 0U);
  atomic_init(&port->running, false);
  atomic_init(&port->claim_active, false);
  atomic_init(&port->activity, false);
  if (!atomic_is_lock_free(&port->write_cursor) ||
      !atomic_is_lock_free(&port->read_cursor) ||
      !atomic_is_lock_free(&port->tx_state) ||
      !atomic_is_lock_free(&port->running) ||
      !atomic_is_lock_free(&port->claim_active) ||
      !atomic_is_lock_free(&port->activity)) return WL_ERR_NOT_SUPPORTED;
  atomic_store_explicit(&port->running, true, memory_order_release);
  return WL_OK;
}

WL_HOT_ATTR void wl_packet_activity(wl_packet_port_t *port) {
  atomic_store_explicit(&port->activity, true, memory_order_release);
  if (port->config.notify != NULL) port->config.notify(port->config.user);
}

WL_HOT_ATTR int wl_packet_take_activity(wl_packet_port_t *port) {
  if (!atomic_load_explicit(&port->activity, memory_order_relaxed)) return 0;
  return atomic_exchange_explicit(&port->activity, false, memory_order_acquire);
}

int wl_packet_activity_pending(const wl_packet_port_t *port) {
  return atomic_load_explicit(&port->activity, memory_order_acquire);
}

static wl_err_t reject_claim(wl_packet_claim_t *out, wl_err_t reason) {
  *out = (wl_packet_claim_t){0};
  return reason;
}

WL_HOT_ATTR wl_err_t wl_packet_rx_claim(wl_packet_port_t *port, size_t maximum,
                                        wl_packet_claim_t *out) {
  if (out == NULL) return WL_ERR_INVALID_ARG;
  if (port == NULL || maximum == 0U) return reject_claim(out, WL_ERR_INVALID_ARG);
  if (!atomic_load_explicit(&port->running, memory_order_acquire))
    return reject_claim(out, WL_ERR_INVALID_STATE);
  if (atomic_load_explicit(&port->claim_active, memory_order_relaxed))
    return reject_claim(out, WL_ERR_BUSY);
  if (maximum > port->config.rx_unit_size) return reject_claim(out, WL_ERR_BUF_TOO_SMALL);
  uint32_t write = atomic_load_explicit(&port->write_cursor, memory_order_relaxed);
  uint32_t read = atomic_load_explicit(&port->read_cursor, memory_order_acquire);
  if ((uint32_t)(write - read) >= port->config.rx_slots)
    return reject_claim(out, WL_ERR_WOULD_BLOCK);
  if (port->claim_sequence == UINT32_MAX) return reject_claim(out, WL_ERR_ID_EXHAUSTED);
  ++port->claim_sequence;
  port->claim_cursor = write;
  port->claim_capacity = maximum;
  out->span.data = port->config.rx_storage +
                   (write & port->rx_mask) * port->config.rx_unit_size;
  out->span.length = maximum;
  out->token.instance = port->config.instance;
  out->token.sequence = port->claim_sequence;
  atomic_store_explicit(&port->claim_active, true, memory_order_release);
  return WL_OK;
}

static int claim_matches(const wl_packet_port_t *port,
                          const wl_packet_claim_t *claim) {
  return atomic_load_explicit(&port->claim_active, memory_order_relaxed) &&
      claim->token.instance == port->config.instance &&
      claim->token.sequence == port->claim_sequence &&
      claim->span.data == port->config.rx_storage +
          (port->claim_cursor & port->rx_mask) * port->config.rx_unit_size;
}

WL_HOT_ATTR wl_err_t wl_packet_rx_commit(wl_packet_port_t *port,
                                         const wl_packet_claim_t *claim,
                                         size_t length) {
  if (port == NULL || claim == NULL) return WL_ERR_INVALID_ARG;
  if (!claim_matches(port, claim)) return WL_ERR_NOT_FOUND;
  if (length == 0U || length > port->claim_capacity) return WL_ERR_INVALID_ARG;
  /* A completed read after stop is discarded; adapter still owes its stop ack. */
  if (!atomic_load_explicit(&port->running, memory_order_acquire)) {
    atomic_store_explicit(&port->claim_active, false, memory_order_release);
    wl_packet_activity(port);
    return WL_ERR_INVALID_STATE;
  }
  uint32_t write = port->claim_cursor;
  port->config.rx_meta[write & port->rx_mask] =
      (wl_packet_rx_meta_t){length, port->claim_sequence};
  atomic_store_explicit(&port->write_cursor, write + 1U, memory_order_release);
  atomic_store_explicit(&port->claim_active, false, memory_order_release);
  wl_packet_activity(port);
  return WL_OK;
}

wl_err_t wl_packet_rx_abort(wl_packet_port_t *port,
                            const wl_packet_claim_t *claim) {
  if (port == NULL || claim == NULL) return WL_ERR_INVALID_ARG;
  if (!claim_matches(port, claim)) return WL_ERR_NOT_FOUND;
  atomic_store_explicit(&port->claim_active, false, memory_order_release);
  wl_packet_activity(port);
  return WL_OK;
}

wl_err_t wl_packet_rx_purge(wl_packet_port_t *port) {
  if (!port) return WL_ERR_INVALID_ARG;
  if (port->borrowed) return WL_ERR_BUSY;
  uint32_t read = atomic_load_explicit(&port->read_cursor, memory_order_relaxed);
  uint32_t write = atomic_load_explicit(&port->write_cursor, memory_order_acquire);
  atomic_store_explicit(&port->read_cursor, write, memory_order_release);
  if ((uint32_t)(write - read) >= port->config.rx_slots) wl_packet_activity(port);
  return WL_OK;
}

WL_HOT_ATTR int wl_packet_rx_ready(const wl_packet_port_t *port) {
  uint32_t read = atomic_load_explicit(&port->read_cursor, memory_order_relaxed);
  return read != atomic_load_explicit(&port->write_cursor, memory_order_acquire);
}

WL_HOT_ATTR int wl_packet_rx_available(const wl_packet_port_t *port) {
  if (!atomic_load_explicit(&port->running, memory_order_acquire) ||
      atomic_load_explicit(&port->claim_active, memory_order_acquire)) return 0;
  uint32_t write = atomic_load_explicit(&port->write_cursor, memory_order_acquire);
  uint32_t read = atomic_load_explicit(&port->read_cursor, memory_order_acquire);
  return (uint32_t)(write - read) < port->config.rx_slots;
}

WL_HOT_ATTR wl_err_t wl_packet_rx_borrow(wl_packet_port_t *port,
                                         wl_packet_borrow_t *out) {
  if (port == NULL || out == NULL) return WL_ERR_INVALID_ARG;
  if (port->borrowed) return WL_ERR_BUSY;
  uint32_t read = atomic_load_explicit(&port->read_cursor, memory_order_relaxed);
  if (read == atomic_load_explicit(&port->write_cursor, memory_order_acquire))
    return WL_ERR_NO_DATA;
  const uint8_t idx = (uint8_t)(read & port->rx_mask);
  *out = (wl_packet_borrow_t){
      .data = port->config.rx_storage + idx * port->config.rx_unit_size,
      .length = port->config.rx_meta[idx].length,
      .token = {port->config.instance, port->config.rx_meta[idx].sequence}
  };
  port->borrowed = 1U;
  return WL_OK;
}

WL_HOT_ATTR wl_err_t wl_packet_rx_release(wl_packet_port_t *port,
                                          const wl_packet_borrow_t *borrow) {
  if (port == NULL || borrow == NULL) return WL_ERR_INVALID_ARG;
  uint32_t read = atomic_load_explicit(&port->read_cursor, memory_order_relaxed);
  if (!port->borrowed || borrow->token.instance != port->config.instance ||
      borrow->token.sequence != port->config.rx_meta[read & port->rx_mask].sequence ||
      borrow->data != port->config.rx_storage +
          (read & port->rx_mask) * port->config.rx_unit_size)
    return WL_ERR_NOT_FOUND;
  uint32_t write = atomic_load_explicit(&port->write_cursor, memory_order_acquire);
  int was_full = (uint32_t)(write - read) >= port->config.rx_slots;
  port->borrowed = 0U;
  atomic_store_explicit(&port->read_cursor, read + 1U, memory_order_release);
  if (was_full) wl_packet_activity(port);
  return WL_OK;
}

WL_HOT_ATTR int wl_packet_tx_active(const wl_packet_port_t *port) {
  return (atomic_load_explicit(&port->tx_state, memory_order_acquire) & TX_ACTIVE) != 0U;
}

WL_HOT_ATTR int wl_packet_tx_ready(const wl_packet_port_t *port) {
  uint_least32_t state = atomic_load_explicit(&port->tx_state, memory_order_acquire);
  return (state & TX_ACTIVE) != 0U &&
      ((state & TX_FLAGS) & ~port->tx_delivered) != 0U;
}

WL_HOT_ATTR wl_err_t wl_packet_tx_submit(wl_packet_port_t *port,
                                         const uint8_t *data, size_t length,
                                         wl_packet_token_t *out) {
  if (port == NULL || data == NULL || length == 0U || out == NULL)
    return WL_ERR_INVALID_ARG;
  if (!atomic_load_explicit(&port->running, memory_order_acquire))
    return WL_ERR_INVALID_STATE;
  if ((atomic_load_explicit(&port->tx_state, memory_order_relaxed) & TX_ACTIVE) != 0U)
    return WL_ERR_WOULD_BLOCK;
  if (port->tx_sequence == WL_PACKET_SEQUENCE_MAX) return WL_ERR_ID_EXHAUSTED;
  ++port->tx_sequence;
  wl_packet_token_t token = {port->config.instance, port->tx_sequence};
  port->tx_delivered = 0U;
  /* Publish before submit: the sink is permitted to complete synchronously. */
  atomic_store_explicit(&port->tx_state,
                        (token.sequence << TX_SHIFT) | TX_ACTIVE,
                        memory_order_release);
  wl_packet_submit_t result = port->config.submit(port->config.user, data, length, token);
  if (result == WL_PACKET_BUSY || result == WL_PACKET_FAILED) {
    atomic_store_explicit(&port->tx_state, token.sequence << TX_SHIFT,
                          memory_order_release);
    return result == WL_PACKET_BUSY ? WL_ERR_WOULD_BLOCK : WL_ERR_IO;
  }
  *out = token;
  if (result == WL_PACKET_SENT) {
    atomic_store_explicit(&port->tx_state,
                          (token.sequence << TX_SHIFT) | TX_ACTIVE |
                              WL_PACKET_CONSUMED | WL_PACKET_DRAINED,
                          memory_order_release);
  }
  return WL_OK;
}

WL_HOT_ATTR wl_err_t wl_packet_tx_publish(wl_packet_port_t *port,
                                          wl_packet_token_t token,
                                          unsigned flags) {
  if (port == NULL || flags == 0U || (flags & ~TX_FLAGS) != 0U)
    return WL_ERR_INVALID_ARG;
  if (token.instance != port->config.instance) return WL_ERR_NOT_FOUND;
  if ((flags & WL_PACKET_TX_ERROR) != 0U) flags |= WL_PACKET_DRAINED;
  if ((flags & WL_PACKET_DRAINED) != 0U) flags |= WL_PACKET_CONSUMED;
  uint_least32_t state = atomic_load_explicit(&port->tx_state, memory_order_acquire);
  for (;;) {
    if ((state >> TX_SHIFT) != token.sequence || (state & TX_ACTIVE) == 0U ||
        (state & WL_PACKET_DRAINED) != 0U ||
        (state & flags) == flags) return WL_ERR_NOT_FOUND;
    if (atomic_compare_exchange_weak_explicit(&port->tx_state, &state, state | flags,
                                              memory_order_acq_rel, memory_order_acquire))
      break;
  }
  wl_packet_activity(port);
  return WL_OK;
}

WL_HOT_ATTR unsigned wl_packet_tx_take(wl_packet_port_t *port,
                                      wl_packet_token_t *out) {
  uint_least32_t state = atomic_load_explicit(&port->tx_state, memory_order_acquire);
  if ((state & TX_ACTIVE) == 0U) return 0U;
  unsigned flags = (unsigned)(state & TX_FLAGS) & ~port->tx_delivered;
  if (flags == 0U) return 0U;
  *out = (wl_packet_token_t){port->config.instance, (uint32_t)(state >> TX_SHIFT)};
  port->tx_delivered |= flags;
  if ((flags & WL_PACKET_DRAINED) != 0U)
    atomic_store_explicit(&port->tx_state, state & ~((uint_least32_t)TX_ACTIVE),
                          memory_order_release);
  return flags;
}

void wl_packet_stop(wl_packet_port_t *port) {
  atomic_store_explicit(&port->running, false, memory_order_release);
  wl_packet_activity(port);
}

int wl_packet_quiescent(const wl_packet_port_t *port) {
  return !atomic_load_explicit(&port->running, memory_order_acquire) &&
      !atomic_load_explicit(&port->claim_active, memory_order_acquire) &&
      !port->borrowed && !wl_packet_rx_ready(port) && !wl_packet_tx_active(port);
}

size_t wl_packet_rx_unit_size(const wl_packet_port_t *port) {
  return port != NULL ? port->config.rx_unit_size : 0U;
}
