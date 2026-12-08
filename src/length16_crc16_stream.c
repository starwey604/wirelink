/* SPDX-License-Identifier: Apache-2.0 */
#include "packet_stream_internal.h"
#include "crc_internal.h"
#include "wirelink/crc.h"

size_t wl_packet_stream_length16_crc16_bound(size_t size) {
  return size <= 2052U ? size + 4U : 0U;
}

wl_err_t wl_packet_stream_length16_crc16_init(wl_packet_stream_t *s,
                                              const wl_packet_stream_config_t *c) {
  if (c == NULL || c->port == NULL)
    return WL_ERR_INVALID_ARG;
  wl_packet_stream_config_t selected = *c;
  if (selected.maximum_rx_frame_size == 0U) {
    size_t unit = wl_packet_rx_unit_size(c->port);
    selected.maximum_rx_frame_size = unit >= 4U ? unit - 4U : 0U;
    if (selected.maximum_rx_frame_size > 2052U)
      selected.maximum_rx_frame_size = 2052U;
  }
  return stream_init(s, &selected, wl_packet_stream_length16_crc16_bound(c->maximum_frame_size),
                     wl_packet_stream_length16_crc16_bound(selected.maximum_rx_frame_size));
}

wl_packet_submit_t wl_packet_stream_length16_crc16_submit(void *user, const uint8_t *data,
                                                          size_t length, wl_packet_token_t token) {
  wl_packet_stream_t *s = user;
  if (!valid_tx(s, data, length))
    return WL_PACKET_FAILED;
  uint8_t *out = s->config.tx_storage.data;
  out[0] = (uint8_t)length;
  out[1] = (uint8_t)(length >> 8U);
  memcpy(out + 2U, data, length);
  uint16_t crc = wl_crc16_ccitt_false(out, length + 2U);
  out[length + 2U] = (uint8_t)(crc >> 8U);
  out[length + 3U] = (uint8_t)crc;
  return s->config.physical_submit(s->config.user, out, length + 4U, token);
}

static uint16_t read_crc(const uint8_t *bytes) {
  return (uint16_t)((uint16_t)bytes[0] << 8U) | bytes[1];
}

wl_err_t wl_packet_stream_length16_crc16_feed(wl_packet_stream_t *s, const uint8_t *bytes,
                                              size_t length, size_t *consumed) {
  if (consumed == NULL)
    return WL_ERR_INVALID_ARG;
  *consumed = 0U;
  if (s == NULL || (bytes == NULL && length != 0U))
    return WL_ERR_INVALID_ARG;
  wl_err_t result = WL_OK;
  while (*consumed < length) {
    if (s->discard) {
      --s->discard;
      ++*consumed;
      continue;
    }
    if (s->prefix_bytes < 2U) {
      s->expected |= (size_t)bytes[(*consumed)++] << (s->prefix_bytes * 8U);
      if (++s->prefix_bytes < 2U)
        continue;
      if (s->expected < 4U || s->expected > s->config.maximum_rx_frame_size) {
        s->discard = s->expected ? (uint32_t)s->expected + 2U : 0U;
        s->expected = 0U;
        s->prefix_bytes = 0U;
        if (result == WL_OK)
          result = WL_ERR_BAD_FRAME;
      }
      continue;
    }
    wl_err_t e = claim(s);
    if (e != WL_OK)
      return result == WL_OK ? e : result;
    size_t n = s->expected + 2U - s->rx_length;
    if (n > length - *consumed)
      n = length - *consumed;
    memcpy(s->claim.span.data + s->rx_length, bytes + *consumed, n);
    s->rx_length += n;
    *consumed += n;
    if (s->rx_length == s->expected + 2U) {
      const uint8_t prefix[] = {(uint8_t)s->expected, (uint8_t)(s->expected >> 8U)};
      const uint8_t *frame = s->claim.span.data;
      uint16_t crc = wl_crc16_ccitt_false_update(wl_crc16_ccitt_false(prefix, 2U),
                                                 frame, s->expected);
      if (crc != read_crc(frame + s->expected)) {
        (void)wl_packet_rx_abort(s->config.port, &s->claim);
        s->claimed = 0U;
        s->rx_length = 0U;
        e = WL_ERR_CRC;
      } else {
        e = finish(s, s->expected);
      }
      s->expected = 0U;
      s->prefix_bytes = 0U;
      if (result == WL_OK)
        result = e;
    }
  }
  return result;
}

wl_err_t wl_packet_length16_crc16_decode(uint8_t *data, size_t length, size_t *canonical) {
  if (canonical == NULL) return WL_ERR_INVALID_ARG;
  *canonical = 0U;
  if (data == NULL || length < 2U) return WL_ERR_BAD_FRAME;
  size_t n = (size_t)data[0] | ((size_t)data[1] << 8U);
  if (n == 0U) return WL_ERR_NO_DATA;
  if (n < 4U) return WL_ERR_BAD_FRAME;
  if (n > 2052U) return WL_ERR_FRAME_TOO_LONG;
  if (length < n + 4U) return WL_ERR_BAD_FRAME;
  if (wl_crc16_ccitt_false(data, n + 2U) != read_crc(data + n + 2U)) return WL_ERR_CRC;
  memmove(data, data + 2U, n);
  *canonical = n;
  return WL_OK;
}
