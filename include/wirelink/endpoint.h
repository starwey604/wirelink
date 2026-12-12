/* SPDX-License-Identifier: Apache-2.0 */
#ifndef WIRELINK_ENDPOINT_H_
#define WIRELINK_ENDPOINT_H_

#include "wirelink/wire.h"
#include "wirelink/packet_port.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WL_ENDPOINT_CALLS 4U
#define WL_ENDPOINT_REPLIES 3U
#define WL_ENDPOINT_TX_COUNT 8U
#define WL_ENDPOINT_MSG_SLOTS_MAX 4U
#define WL_ENDPOINT_TX_SLOTS_MAX (WL_ENDPOINT_CALLS + WL_ENDPOINT_REPLIES + WL_ENDPOINT_MSG_SLOTS_MAX)
#define WL_ENDPOINT_TX_QUEUE_CAP 16U
#define WL_ENDPOINT_TX_QUEUE_MASK (WL_ENDPOINT_TX_QUEUE_CAP - 1U)
#define WL_ENDPOINT_CALLS_MASK (WL_ENDPOINT_CALLS - 1U)
#define WL_ENDPOINT_BUDGET 16U

enum { WL_TX_PRIORITY_FIFO = 0U, WL_TX_PRIORITY_RPC_FIRST = 1U };
enum { WL_MSG_POLICY_BLOCK = 0U, WL_MSG_POLICY_OVERWRITE = 1U };

enum { WL_SESSION_NONE, WL_SESSION_CLIENT, WL_SESSION_SERVER };
enum { WL_SESSION_IDLE, WL_SESSION_CONNECTING, WL_SESSION_ACTIVE, WL_SESSION_CLOSING };
typedef int32_t wl_session_close_reason_t;
enum {
  WL_SESSION_CLOSE_PEER = 1,
  WL_SESSION_CLOSE_TIMEOUT,
  WL_SESSION_CLOSE_LINK_LOST,
  WL_SESSION_CLOSE_LOCAL,
  WL_SESSION_CLOSE_REJECTED
};

/* Only session-enabled layouts reference the lease state machine. */
typedef struct wl_endpoint_session_ops wl_endpoint_session_ops_t;
extern const wl_endpoint_session_ops_t wl_endpoint_session_ops;

typedef void (*wl_session_open_fn)(void *user, uint32_t peer_session);
typedef void (*wl_session_close_fn)(void *user, uint32_t peer_session,
                                    wl_session_close_reason_t reason);
typedef struct {
  uint8_t role;
  uint32_t lease_ms;
  wl_session_open_fn on_open;
  wl_session_close_fn on_close;
  void *session_user;
  const wl_endpoint_session_ops_t *ops; /* &wl_endpoint_session_ops for a lease. */
} wl_endpoint_session_config_t;

/* Owner-only storage. pending describes the next control independently of the
 * bytes in ctrl_tx, which the transport may still own. */
typedef struct {
  wl_endpoint_session_config_t config;
  wl_session_frame_t pending;
  uint8_t ctrl_tx[WL_WIRE_SESSION_FRAME_SIZE];
  uint8_t state;
  uint8_t timers_armed;
  uint8_t link_lost_pending;
  uint8_t peer_reset_pending;
  uint32_t open_pending;
  uint32_t close_peer;
  wl_session_close_reason_t close_pending;
  uint32_t peer_session;
  uint32_t granted_lease_ms;
  uint32_t lease_deadline;
  uint32_t next_tx_due;
  int32_t last_reject_status;
} wl_endpoint_session_t;

typedef int32_t wl_rpc_outcome_t;
/* Stable C ABI even when a consumer uses -fshort-enums. */
enum {
  WL_RPC_SUCCESS,
  WL_RPC_REJECTED,
  WL_RPC_LOCAL_ERROR,
  WL_RPC_TIMED_OUT,
  WL_RPC_CANCELLED,
  WL_RPC_CLOSED
};

typedef struct {
  wl_rpc_outcome_t outcome;
  int32_t status; /* Remote business rejection or local wl_err_t, respectively. */
} wl_rpc_result_t;

typedef struct {
  uint32_t instance;
  uint32_t generation;
  uint32_t operation;
  uint8_t slot;
} wl_call_handle_t;

typedef struct wl_endpoint wl_endpoint_t;
typedef struct wl_endpoint_call wl_endpoint_call_t;
/* Generated completion decodes once and invokes the saved typed callback.
 * callback is converted back to its original function-pointer type before use,
 * as permitted by C11 6.3.2.3. It is never called through this erased type. */
typedef void (*wl_endpoint_complete_fn)(wl_endpoint_t *, const wl_endpoint_call_t *,
                                      wl_rpc_result_t, const uint8_t *, size_t);
typedef wl_err_t (*wl_endpoint_route_fn)(wl_endpoint_t *, const wl_wire_frame_t *);
typedef void (*wl_endpoint_error_fn)(void *, uint16_t, wl_err_t);

struct wl_endpoint_call {
  wl_endpoint_complete_fn complete;
  void (*callback)(void);
  void *user;
  uint32_t operation;
  uint32_t generation;
  union {
    uint32_t deadline; /* Waiting, or relative timeout until armed. */
    int32_t status;    /* Terminal only. */
  };
  uint16_t response_id;
  uint8_t flags;
  uint8_t outcome;
};

/* Only outgoing RPCs need operation IDs or a terminal scan. A queued request
 * is removed before call reuse; only the physical lease can outlive its call. */
typedef struct {
  wl_endpoint_call_t calls[WL_ENDPOINT_CALLS];
  uint32_t operation;
  uint32_t flight_generation;
  int (*terminal)(wl_endpoint_t *, uint32_t now, uint32_t last_operation);
} wl_endpoint_client_t;

typedef struct {
  uint16_t length;
  uint16_t message_id;
  uint8_t state;
  uint8_t call_slot;
} wl_endpoint_tx_t;

/* Contiguous per-category TX pools. Generated layout sizes each category by
 * its own codec bounds, avoiding a single global max across all categories. */
typedef struct {
  uint8_t *requests;
  uint8_t *replies;
  uint8_t *message;
  uint16_t request_stride;
  uint16_t reply_stride;
  uint16_t message_capacity;
  uint8_t message_slots; /* 0 selects one slot if message storage is present. */
  uint8_t reply_slots;   /* 0 selects three slots if reply storage is present. */
  wl_endpoint_client_t *client; /* Required iff requests exist. */
  wl_endpoint_tx_t *tx; /* Dense request, reply, then message records. */
  uint8_t tx_capacity; /* Number of records in tx, not bytes. */
} wl_endpoint_storage_t;

/* For hand-built uniform pools. Generated nodes supply only the arrays used. */
typedef struct {
  wl_endpoint_client_t client;
  wl_endpoint_tx_t tx[WL_ENDPOINT_TX_COUNT];
} wl_endpoint_metadata_t;

static inline wl_endpoint_storage_t wl_endpoint_storage_uniform(
    uint8_t *base, uint16_t stride, wl_endpoint_metadata_t *metadata) {
  wl_endpoint_storage_t storage = {
      base,
      base != NULL ? base + (size_t)WL_ENDPOINT_CALLS * stride : NULL,
      base != NULL ? base + (size_t)(WL_ENDPOINT_CALLS + WL_ENDPOINT_REPLIES) * stride : NULL,
      stride,
      stride,
      stride,
      (uint8_t)(base != NULL),
      0U,
      metadata ? &metadata->client : NULL,
      metadata ? metadata->tx : NULL,
      WL_ENDPOINT_TX_COUNT,
  };
  return storage;
}

typedef struct {
  wl_packet_port_t *port;
  wl_endpoint_storage_t storage;
  wl_endpoint_route_fn route;
  wl_endpoint_error_fn on_error;
  void *user;
  wl_endpoint_session_t *session;
  wl_endpoint_session_config_t session_config;
  uint8_t tx_priority;
  uint8_t msg_policy;
} wl_endpoint_config_t;

/* Single owner, including all public operations and callbacks. I/O publishes
 * only through packet_port. No public operation calls terminal callbacks
 * inline except response dispatch during step. All fields are private. */
struct wl_endpoint {
  wl_packet_port_t *port;
  wl_endpoint_storage_t storage;
  wl_endpoint_route_fn route;
  wl_endpoint_error_fn on_error;
  void *user;
  wl_endpoint_session_t *session;
  wl_packet_borrow_t rx;
  wl_packet_token_t flight_token;
  uint8_t flight;
  uint8_t tx_queue[WL_ENDPOINT_TX_QUEUE_CAP];
  uint8_t request_slots;
  uint8_t message_first;
  uint8_t tx_slots;
  uint8_t msg_claim_slot;
  uint8_t tx_priority;
  uint8_t msg_policy;
  uint8_t tx_head;
  uint8_t tx_count;
  uint8_t call_cursor;
  uint8_t active_calls;
  uint8_t rx_held;
  uint8_t rx_blocked;
  uint8_t tx_blocked;
  uint8_t rx_turn;
  uint8_t in_step;
  uint8_t closed;
};

wl_err_t wl_endpoint_init(wl_endpoint_t *, const wl_endpoint_config_t *);

/* Zero-callback ordinary message send: claim frame buffer, encode at
 * frame + WL_WIRE_NATIVE_HEADER, seal 4B header, and commit total length. */
WL_HOT_ATTR wl_err_t wl_endpoint_msg_claim(wl_endpoint_t *, uint8_t **out_frame,
                                         size_t *out_capacity);
WL_HOT_ATTR wl_err_t wl_endpoint_msg_commit(wl_endpoint_t *, size_t frame_length);

/* Zero-callback RPC request: claim slot + payload buffer (after 12B headers),
 * encode request body, then commit with timeout (1..INT32_MAX ticks).
 * has_now != 0 starts the timeout at now; otherwise the next step starts it.
 * out_handle may be NULL when cancellation is not needed. */
WL_HOT_ATTR wl_err_t wl_endpoint_call_claim(wl_endpoint_t *, uint8_t *out_slot,
                                          uint8_t **out_payload,
                                          size_t *out_capacity);
WL_HOT_ATTR wl_err_t wl_endpoint_call_commit(
    wl_endpoint_t *, uint8_t slot, uint16_t request_id, uint16_t response_id,
    size_t body_length, uint32_t now, uint32_t timeout, uint8_t has_now, wl_endpoint_complete_fn,
    void (*callback)(void), void *user, wl_call_handle_t *);

wl_err_t wl_endpoint_cancel(wl_endpoint_t *, wl_call_handle_t);

/* budget is 1..WL_ENDPOINT_BUDGET events. Eligible terminals precede RX;
 * RX/TX turns persist across calls so even budget=1 makes progress both ways. */
WL_HOT_ATTR wl_err_t wl_endpoint_step(wl_endpoint_t *, uint32_t now, unsigned budget);
/* Runnability and earliest call or session deadline. Outer runtime must use a
 * latched event and check activity again across query/wait. */
WL_HOT_ATTR int wl_endpoint_ready(const wl_endpoint_t *, uint32_t now,
                                int *has_deadline, uint32_t *deadline);
/* Owner only: latch a transport edge for the next step. */
void wl_endpoint_link_lost(wl_endpoint_t *endpoint);
wl_err_t wl_endpoint_session_close(wl_endpoint_t *endpoint);
wl_err_t wl_endpoint_close(wl_endpoint_t *);
int wl_endpoint_quiescent(const wl_endpoint_t *);

/* Generated routing internals: claim before decoding/handler side effects.
 * These are owner-step scoped, never application reply tokens or late finish. */
WL_HOT_ATTR wl_err_t wl_endpoint_reply_claim(
    wl_endpoint_t *, uint16_t response_id,
    const wl_rpc_metadata_t *request, uint8_t *out_slot,
    uint8_t **out_payload, size_t *out_capacity);
WL_HOT_ATTR void wl_endpoint_reply_abort(wl_endpoint_t *, uint8_t slot);
WL_HOT_ATTR wl_err_t wl_endpoint_reply_commit(wl_endpoint_t *, uint8_t slot,
                                            size_t body_length);
WL_HOT_ATTR wl_err_t wl_endpoint_reply_error(wl_endpoint_t *, uint8_t slot,
                                           int32_t status);
WL_HOT_ATTR wl_err_t wl_endpoint_response(wl_endpoint_t *, const wl_wire_frame_t *);

#ifdef __cplusplus
}
#endif

#endif
