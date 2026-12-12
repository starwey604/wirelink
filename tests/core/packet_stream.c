/* SPDX-License-Identifier: Apache-2.0 */
#include "wirelink/packet_stream.h"
#include "wirelink/wire.h"
#include "wirelink/cobs.h"
#include "wirelink/crc.h"
#include <stdlib.h>
#include <string.h>
#ifdef WL_PACKET_ZTEST
#include <zephyr/ztest.h>
#define CHECK(x) zassert_true(x, "%s", #x)
#else
#define CHECK(x) do { if (!(x)) abort(); } while (0)
#endif
enum { LENGTH, COBS, LENGTH_CRC };

static const struct {
  wl_err_t (*init)(wl_packet_stream_t *, const wl_packet_stream_config_t *);
  wl_packet_sink_fn submit;
  wl_err_t (*feed)(wl_packet_stream_t *, const uint8_t *, size_t, size_t *);
} connectors[] = {
  {wl_packet_stream_length16_none_init, wl_packet_stream_length16_none_submit, wl_packet_stream_length16_none_feed},
  {wl_packet_stream_cobs_crc16_init, wl_packet_stream_cobs_crc16_submit, wl_packet_stream_cobs_crc16_feed},
  {wl_packet_stream_length16_crc16_init, wl_packet_stream_length16_crc16_submit, wl_packet_stream_length16_crc16_feed}
};

static void encode_reference_stream_frame(int framing, uint16_t message_id, const uint8_t *payload,
                                          size_t payload_len, uint8_t *out, size_t out_cap,
                                          size_t *out_len) {
  uint8_t raw[2054];
  const size_t canonical_len = payload_len + 4U;
  CHECK(canonical_len + 2U <= sizeof(raw));
  CHECK(wl_wire_native_none_seal(raw, sizeof(raw), message_id, payload_len) == WL_OK);
  if (payload_len != 0U)
    memcpy(raw + 4U, payload, payload_len);
  if (framing == COBS) {
    const uint16_t crc = wl_crc16_ccitt_false(raw, canonical_len);
    raw[canonical_len] = (uint8_t)(crc >> 8U);
    raw[canonical_len + 1U] = (uint8_t)crc;
    size_t cobs_len = 0U;
    CHECK(wl_cobs_encode(raw, canonical_len + 2U, out, out_cap - 1U, &cobs_len) == WL_OK);
    out[cobs_len] = 0U;
    *out_len = cobs_len + 1U;
  } else {
    CHECK(out_cap >= canonical_len + 2U);
    out[0] = (uint8_t)canonical_len;
    out[1] = (uint8_t)(canonical_len >> 8U);
    memcpy(out + 2U, raw, canonical_len);
    *out_len = canonical_len + 2U;
    if (framing == LENGTH_CRC) {
      CHECK(out_cap >= *out_len + 2U);
      uint16_t crc = wl_crc16_ccitt_false(out, *out_len);
      out[(*out_len)++] = (uint8_t)(crc >> 8);
      out[(*out_len)++] = (uint8_t)crc;
    }
  }
}
typedef struct {
  wl_packet_port_t port;
  wl_packet_rx_meta_t rx_meta[WL_PACKET_RX_SLOTS];
  wl_packet_stream_t stream;
  uint8_t rx[2][2200], tx[2200], sent[2200];
  size_t sent_length;
} fixture_t;
static wl_packet_submit_t physical(void *user, const uint8_t *data, size_t length, wl_packet_token_t token) {
  fixture_t *f = user; (void)token;
  CHECK(length <= sizeof(f->sent)); memcpy(f->sent, data, length); f->sent_length = length;
  return WL_PACKET_SENT;
}
static void init(fixture_t *f, int framing, size_t tx_limit) {
  wl_packet_config_t p = {
      .rx_meta = f->rx_meta, .instance = 77, .rx_storage = &f->rx[0][0],
      .rx_unit_size = 2200, .rx_storage_size = sizeof(f->rx),
      .submit = connectors[framing].submit,
      .notify = wl_packet_stream_notify, .user = &f->stream};
  CHECK(wl_packet_init(&f->port, &p) == WL_OK);
  wl_packet_stream_config_t c = {.port = &f->port, .tx_storage = {f->tx, sizeof(f->tx)},
      .physical_submit = physical, .user = f, .maximum_frame_size = tx_limit};
  CHECK(connectors[framing].init(&f->stream, &c) == WL_OK);
}
void wl_test_packet_stream(int framing) {
  fixture_t f = {0}; init(&f, framing, 2052);
  wl_err_t (*feed)(wl_packet_stream_t *, const uint8_t *, size_t, size_t *) =
      connectors[framing].feed;
  uint8_t canonical[2052], expected[2200];
  for (size_t size = 0; size <= 2048; ++size) {
    for (size_t i = 0; i < size; ++i) canonical[4 + i] = (uint8_t)(i + size);
    CHECK(wl_wire_native_none_seal(canonical, sizeof(canonical), 123, size) == WL_OK);
    wl_packet_token_t token;
    CHECK(wl_packet_tx_submit(&f.port, canonical, size + 4, &token) == WL_OK);
    CHECK(wl_packet_tx_take(&f.port, &token) == (WL_PACKET_CONSUMED | WL_PACKET_DRAINED));
    size_t n = 0;
    encode_reference_stream_frame(framing, 123U, canonical + 4, size, expected, sizeof(expected), &n);
    CHECK(n == f.sent_length && !memcmp(expected, f.sent, n));
    for (size_t at = 0; at < n;) {
      size_t chunk = (size + at) % 17 + 1, consumed = 0;
      if (chunk > n - at) chunk = n - at;
      CHECK(feed(&f.stream, f.sent + at, chunk, &consumed) == WL_OK && consumed == chunk);
      at += consumed;
    }
    wl_packet_borrow_t borrow;
    CHECK(wl_packet_rx_borrow(&f.port, &borrow) == WL_OK && borrow.length == size + 4);
    CHECK(!memcmp(borrow.data, canonical, borrow.length));
    CHECK(wl_packet_rx_release(&f.port, &borrow) == WL_OK);
  }
  // Full slots retain the caller's unconsumed suffix; partial prefix remains bounded.
  for (unsigned i = 0; i < 2; ++i) {
    size_t consumed = 0; CHECK(feed(&f.stream, f.sent, f.sent_length, &consumed) == WL_OK);
    CHECK(consumed == f.sent_length);
  }
  size_t consumed = 0;
  CHECK(feed(&f.stream, f.sent, f.sent_length, &consumed) == WL_ERR_WOULD_BLOCK);
  CHECK(consumed == (framing == COBS ? 0U : 2U));
  wl_packet_borrow_t borrow; CHECK(wl_packet_rx_borrow(&f.port, &borrow) == WL_OK);
  CHECK(wl_packet_rx_release(&f.port, &borrow) == WL_OK);
  size_t suffix = 0; CHECK(feed(&f.stream, f.sent + consumed, f.sent_length - consumed, &suffix) == WL_OK);
  CHECK(consumed + suffix == f.sent_length);
  for (unsigned i = 0; i < 2; ++i) {
    CHECK(wl_packet_rx_borrow(&f.port, &borrow) == WL_OK);
    CHECK(wl_packet_rx_release(&f.port, &borrow) == WL_OK);
  }
  if (framing == LENGTH_CRC) {
    /* A short nonzero length discards body AND trailer. Zero consumes only the prefix. */
    uint8_t bad[] = {1, 0, 0xff, 0xff, 0xff, 0, 0};
    CHECK(feed(&f.stream, bad, 3U, &consumed) == WL_ERR_BAD_FRAME && consumed == 3U);
    CHECK(feed(&f.stream, bad + 3U, 4U, &consumed) == WL_ERR_BAD_FRAME && consumed == 4U);
    const uint8_t too_long[] = {0xff, 0xff};
    CHECK(feed(&f.stream, too_long, sizeof(too_long), &consumed) == WL_ERR_BAD_FRAME);
    for (uint32_t left = 65537U; left != 0U; left -= (uint32_t)consumed) {
      size_t part = left > f.sent_length ? f.sent_length : (size_t)left;
      CHECK(feed(&f.stream, f.sent, part, &consumed) == WL_OK && consumed == part);
    }
    memcpy(expected, f.sent, f.sent_length);
    expected[f.sent_length - 1U] ^= 1U;
    size_t next;
    encode_reference_stream_frame(framing, 124U, NULL, 0, expected + f.sent_length,
                                  sizeof(expected) - f.sent_length, &next);
    CHECK(feed(&f.stream, expected, f.sent_length + next, &consumed) == WL_ERR_CRC);
    CHECK(consumed == f.sent_length + next);
    CHECK(wl_packet_rx_borrow(&f.port, &borrow) == WL_OK && borrow.length == 4U && borrow.data[2] == 124U);
    CHECK(wl_packet_rx_release(&f.port, &borrow) == WL_OK && !wl_packet_rx_ready(&f.port));
  }
  if (framing == COBS) {
    CHECK(wl_crc16_ccitt_false((const uint8_t *)"123456789", 9U) == 0x29B1U);
    size_t max_body = f.stream.max_rx_wire_size - 1U;
    memset(expected, 1, max_body + 1U);
    CHECK(feed(&f.stream, expected, max_body, &consumed) == WL_OK && consumed == max_body);
    CHECK(feed(&f.stream, expected, 1U, &consumed) == WL_ERR_FRAME_TOO_LONG && consumed == 1U);
    CHECK(feed(&f.stream, expected, max_body, &consumed) == WL_OK && consumed == max_body);

    // Drop through the first delimiter, skip padding, then keep the first error
    // even when two valid frames fill both slots ahead of the unconsumed suffix.
    const uint8_t prefix[] = {1, 0, 0, 2, 0, 1, 0};
    memcpy(expected, prefix, sizeof(prefix));
    size_t n;
    encode_reference_stream_frame(1, 123U, NULL, 0U, expected + sizeof(prefix),
                                  sizeof(expected) - sizeof(prefix), &n);
    memcpy(expected + sizeof(prefix) + n, expected + sizeof(prefix), n);
    expected[sizeof(prefix) + 2U * n] = 1U;
    CHECK(feed(&f.stream, expected, sizeof(prefix) + 2U * n + 1U, &consumed) ==
          WL_ERR_COBS_DECODE);
    CHECK(consumed == sizeof(prefix) + 2U * n);
    for (unsigned i = 0; i < 2U; ++i) {
      CHECK(wl_packet_rx_borrow(&f.port, &borrow) == WL_OK && borrow.length == 4U);
      CHECK(wl_packet_rx_release(&f.port, &borrow) == WL_OK);
    }
    memcpy(expected, f.sent, f.sent_length); expected[2] ^= 1;
    CHECK(feed(&f.stream, expected, f.sent_length, &consumed) != WL_OK);
    CHECK(!wl_packet_rx_ready(&f.port));
  }
  CHECK(feed(&f.stream, f.sent, f.sent_length, &consumed) == WL_OK);
  CHECK(wl_packet_rx_borrow(&f.port, &borrow) == WL_OK);
  CHECK(wl_packet_rx_release(&f.port, &borrow) == WL_OK);
  CHECK(feed(&f.stream, f.sent, f.sent_length / 2, &consumed) == WL_OK);
  CHECK(wl_packet_stream_abort_rx(&f.stream) == WL_OK);
  wl_packet_stop(&f.port); CHECK(wl_packet_quiescent(&f.port));
}
void wl_test_stream_rx_limit(int framing) {
  fixture_t f = {0};init(&f, framing, 8U);
  uint8_t payload[128], encoded[256];memset(payload, 77, sizeof(payload));
  size_t length = 0U, consumed = 0U;
  encode_reference_stream_frame(framing, 123U, payload, sizeof(payload), encoded, sizeof(encoded),
      &length);
  CHECK(connectors[framing].feed(
      &f.stream, encoded, length, &consumed) == WL_OK && consumed == length);
  wl_packet_borrow_t borrow;CHECK(wl_packet_rx_borrow(&f.port, &borrow) == WL_OK);
  CHECK(borrow.length == sizeof(payload) + 4U && !memcmp(borrow.data + 4U, payload, sizeof(payload)));
  CHECK(wl_packet_rx_release(&f.port, &borrow) == WL_OK);
  wl_packet_stop(&f.port);CHECK(wl_packet_quiescent(&f.port));
}

void wl_test_length_crc_block(void) {
  uint8_t block[24] = {0};
  size_t canonical = 42U;
  CHECK(wl_packet_length16_crc16_decode(block, 2, NULL) == WL_ERR_INVALID_ARG);
  CHECK(wl_packet_length16_crc16_decode(NULL, 2, &canonical) == WL_ERR_BAD_FRAME && canonical == 0U);
  CHECK(wl_packet_length16_crc16_decode(block, 1, &canonical) == WL_ERR_BAD_FRAME);
  CHECK(wl_packet_length16_crc16_decode(block, sizeof(block), &canonical) == WL_ERR_NO_DATA);
  block[0] = 3;
  CHECK(wl_packet_length16_crc16_decode(block, sizeof(block), &canonical) == WL_ERR_BAD_FRAME);
  block[0] = 5; block[1] = 8;
  CHECK(wl_packet_length16_crc16_decode(block, 2, &canonical) == WL_ERR_FRAME_TOO_LONG);
  CHECK(wl_packet_stream_length16_crc16_bound(2052U) == 2056U);
  CHECK(wl_packet_stream_length16_crc16_bound(2053U) == 0U);
  const uint8_t payload[] = {0, 42};
  for (size_t padding = 0; padding <= 3; ++padding) {
    size_t length;
    encode_reference_stream_frame(LENGTH_CRC, 123, payload, sizeof(payload), block, sizeof(block), &length);
    CHECK(wl_packet_length16_crc16_decode(block, length - 1U, &canonical) == WL_ERR_BAD_FRAME);
    block[0] ^= 1U; /* Reinterpret the prefix as a longer frame with unchanged wire bytes. */
    CHECK(wl_packet_length16_crc16_decode(block, length + 1U, &canonical) == WL_ERR_CRC);
    block[0] ^= 1U;
    memset(block + length, padding == 3 ? 0xab : 0, padding);
    CHECK(wl_packet_length16_crc16_decode(block, length + padding, &canonical) == WL_OK);
    CHECK(canonical == 6 && block[0] == WL_WIRE_MAGIC && block[2] == 123);
    CHECK(!memcmp(block + 4U, payload, sizeof(payload)));
  }
}

#ifndef WL_PACKET_ZTEST
int main(void) {
  for (int framing = LENGTH; framing <= LENGTH_CRC; ++framing) {
    wl_test_packet_stream(framing);
    wl_test_stream_rx_limit(framing);
  }
  wl_test_length_crc_block();
}
#endif
