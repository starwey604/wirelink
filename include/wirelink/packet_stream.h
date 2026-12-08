/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WIRELINK_PACKET_STREAM_H_
#define WIRELINK_PACKET_STREAM_H_
#include "wirelink/packet_port.h"
#ifdef __cplusplus
extern "C" {
#endif
/* Stream transport outside the native packet endpoint. Link only the framing in use.
 * RX feed is single producer; TX submit is single owner. Stop producer before
 * abort_rx/reinit. Physical completion publishes the original port token;
 * tx_storage and this object remain live through physical drain/stop ack. */
typedef struct {
  wl_packet_port_t *port;
  wl_span_t tx_storage;
  wl_packet_sink_fn physical_submit;
  wl_packet_notify_fn notify;
  void *user;
  size_t maximum_frame_size; /* TX canonical DATA, including four-byte header. */
  size_t maximum_rx_frame_size; /* 0 derives RX limit from its own unit capacity. */
} wl_packet_stream_config_t;
typedef struct {
  wl_packet_stream_config_t config;
  wl_packet_claim_t claim;
  size_t rx_length;
  size_t expected;
  uint32_t discard; /* May include a full uint16 length plus CRC. */
  unsigned prefix_bytes;
  uint16_t max_rx_wire_size;
  uint8_t claimed;
  uint8_t dropping;
} wl_packet_stream_t;
size_t wl_packet_stream_cobs_crc16_bound(size_t canonical_size);
size_t wl_packet_stream_length16_none_bound(size_t canonical_size);
size_t wl_packet_stream_length16_crc16_bound(size_t canonical_size);
wl_err_t wl_packet_stream_cobs_crc16_init(wl_packet_stream_t *, const wl_packet_stream_config_t *);
wl_err_t wl_packet_stream_length16_none_init(wl_packet_stream_t *, const wl_packet_stream_config_t *);
wl_err_t wl_packet_stream_length16_crc16_init(wl_packet_stream_t *, const wl_packet_stream_config_t *);
wl_packet_submit_t wl_packet_stream_cobs_crc16_submit(void *, const uint8_t *, size_t, wl_packet_token_t);
wl_packet_submit_t wl_packet_stream_length16_none_submit(void *, const uint8_t *, size_t, wl_packet_token_t);
wl_packet_submit_t wl_packet_stream_length16_crc16_submit(void *, const uint8_t *, size_t, wl_packet_token_t);
/* On backpressure consumes only the prefix belonging to existing RX storage.
 * Caller retains the suffix and retries after owner releases an RX unit.
 * Malformed units are discarded, first error returned, following units resume.
 * Empty input is allowed. The consumed count is always initialized. */
wl_err_t wl_packet_stream_cobs_crc16_feed(wl_packet_stream_t *, const uint8_t *, size_t, size_t *);
wl_err_t wl_packet_stream_length16_none_feed(wl_packet_stream_t *, const uint8_t *, size_t, size_t *);
wl_err_t wl_packet_stream_length16_crc16_feed(wl_packet_stream_t *, const uint8_t *, size_t, size_t *);
/* Complete COBS/CRC16 datagram, including its final zero, decoded in place. */
wl_err_t wl_packet_cobs_crc16_decode(uint8_t *, size_t, size_t *);
/* Decode one length/CRC block in place; a zero length is idle, padding is ignored. */
wl_err_t wl_packet_length16_crc16_decode(uint8_t *, size_t, size_t *);
void wl_packet_stream_notify(void *);
wl_err_t wl_packet_stream_abort_rx(wl_packet_stream_t *);
#ifdef __cplusplus
}
#endif
#endif
