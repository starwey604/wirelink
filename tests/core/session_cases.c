/* SPDX-License-Identifier: Apache-2.0 */
#include "../fixtures/model_transport.h"
#include "session.h"
#include "wirelink/environment.h"
#include <stdio.h>
#include <string.h>
#define CHECK(x) do { if (!(x)) { printf("SESSION line=%d: %s FAIL\n", __LINE__, #x); return 1; } } while (0)
typedef struct {
  session_node_t endpoint;
  model_transport_t transport;
  wl_packet_port_t *peer;
  uint8_t captured[96];
  size_t length;
  uint32_t previous;
} owner_t;
static owner_t client, server;
static uint32_t identity = UINT32_C(0x12345678);
static unsigned source_reads, executed, notifications;
static uint32_t now;
static int source_mode;
static response_t owned;
static wl_rpc_result_t result;
static wl_err_t next_identity(void *context, uint32_t *out) {
  (void)context; ++source_reads;
  if (source_mode == 1) return WL_ERR_IO;
  *out = source_mode == 2 ? 0 : source_mode == 3 ? identity : ++identity;
  return WL_OK;
}
static wl_err_t inject(wl_packet_port_t *peer, const uint8_t *data, size_t length) {
  wl_packet_claim_t claim;
  wl_err_t error = wl_packet_rx_claim(peer, length, &claim);
  if (error != WL_OK) return error;
  memcpy(claim.span.data, data, length);
  return wl_packet_rx_commit(peer, &claim, length);
}
static wl_packet_submit_t send(void *user, const uint8_t *data, size_t length,
                               wl_packet_token_t token) {
  owner_t *owner = user; (void)token;
  if (length > sizeof(owner->captured)) return WL_PACKET_FAILED;
  wl_err_t error = inject(owner->peer, data, length);
  if (error == WL_ERR_WOULD_BLOCK) return WL_PACKET_BUSY;
  if (error != WL_OK) return WL_PACKET_FAILED;
  memcpy(owner->captured, data, length); owner->length = length;
  /* A synchronous RAM driver: SENT follows the actual peer copy. */
  return WL_PACKET_SENT;
}
static int32_t execute(void *user, const request_t *request, response_t *response) {
  (void)user; ++executed;
  if (request->input < 0) return 7;
  response->output = request->input + 1;
  return 0;
}
static void completed(void *user, wl_rpc_result_t value, const response_t *view) {
  (void)user; result = value; ++notifications;
  if (value.outcome == WL_RPC_SUCCESS) {
    /* No borrowed response survives this callback. */
    if (!view)
      result = (wl_rpc_result_t){WL_RPC_LOCAL_ERROR, WL_ERR_CORRUPT_PAYLOAD};
    else
      owned = *view;
  }
}
static wl_err_t init(owner_t *owner, wl_session_source_t source, bool service) {
  uint32_t fresh = 0;
  wl_err_t error = wl_session_next(source, owner->previous, &fresh);
  if (error != WL_OK) return error;
  owner->transport = (model_transport_t){.base = {&model_transport_ops},
      .sink = send, .context = owner};
  session_handlers_t handlers = {.on_execute = service ? execute : NULL};
  error = session_bind_instance(&owner->endpoint, fresh, &owner->transport.base, &handlers, NULL);
  if (error == WL_OK) owner->previous = fresh;
  return error;
}
static int close_owner(owner_t *owner) {
  CHECK(wl_endpoint_close(&owner->endpoint.node.core) == WL_OK);
  /* RAM submit never retains a physical source after returning. */
  wl_packet_stop(&owner->endpoint.node.port);
  CHECK(wl_node_step(&owner->endpoint.node, now) == WL_OK);
  CHECK(wl_endpoint_quiescent(&owner->endpoint.node.core)); return 0;
}
static int drain(void) {
  for (unsigned i = 0; i < 8; ++i) {
    /* A peer credit change wakes a previously busy synchronous driver. */
    if (wl_packet_rx_available(&server.endpoint.node.port)) wl_packet_activity(&client.endpoint.node.port);
    if (wl_packet_rx_available(&client.endpoint.node.port)) wl_packet_activity(&server.endpoint.node.port);
    CHECK(wl_node_step(&client.endpoint.node, now) == WL_OK);
    CHECK(wl_node_step(&server.endpoint.node, now) == WL_OK); ++now;
  }
  return 0;
}
static wl_err_t call(int value, wl_call_handle_t *handle) {
  request_t request = {.input = value};
  return session_call_execute_ex(&client.endpoint, &request, now, 100,
    completed, NULL, handle);
}
/* A native packet link driven entirely by the owner's simulated clock. The
 * server's destination is selected explicitly when testing a second instance. */
typedef struct {
  wl_node_t node;
  wl_packet_rx_meta_t rx_meta[WL_PACKET_RX_SLOTS];
  wl_endpoint_session_t session;
  model_transport_t transport;
  wl_transport_ops_t ops;
  wl_node_t *destination;
  uint8_t rx[2][32];
  unsigned opens, closes, resets, routed, pings, rejects;
  uint32_t opened_peer, closed_peer;
  wl_session_close_reason_t reason;
  int lost;
} lease_node_t;

static wl_packet_submit_t forward_packet(void *user, const uint8_t *data, size_t length,
                                         wl_packet_token_t token) {
  lease_node_t *n = user;
  (void)token;
  if (data[1] == WL_WIRE_SESSION) {
    if (data[2] == WL_WIRE_SESSION_PING) ++n->pings;
    if (data[2] == WL_WIRE_SESSION_REJECT) ++n->rejects;
  }
  if (!n->destination) return WL_PACKET_SENT; /* Black hole. */
  wl_err_t error = wl_node_rx_packet(n->destination, data, length);
  return error == WL_OK ? WL_PACKET_SENT :
         error == WL_ERR_WOULD_BLOCK ? WL_PACKET_BUSY : WL_PACKET_FAILED;
}

static void opened(void *user, uint32_t peer) {
  lease_node_t *n = user;
  ++n->opens;
  n->opened_peer = peer;
}

static void closed(void *user, uint32_t peer, wl_session_close_reason_t reason) {
  lease_node_t *n = user;
  ++n->closes;
  n->closed_peer = peer;
  n->reason = reason;
}

static int take_loss(wl_transport_t *transport) {
  lease_node_t *n = ((model_transport_t *)transport)->context;
  int edge = n->lost;
  n->lost = 0;
  return edge;
}

static void reset_peer(wl_transport_t *transport) {
  lease_node_t *n = ((model_transport_t *)transport)->context;
  ++n->resets;
}

static wl_err_t count_route(wl_endpoint_t *ep, const wl_wire_frame_t *frame) {
  lease_node_t *n = (lease_node_t *)ep;
  (void)frame;
  ++n->routed;
  return WL_OK;
}

static int bind_lease(lease_node_t *n, uint8_t role, uint32_t id, uint32_t lease) {
  n->ops = model_transport_ops;
  n->ops.reset_peer = reset_peer;
  n->ops.take_link_loss = take_loss;
  n->transport = (model_transport_t){.base = {&n->ops}, .sink = forward_packet, .context = n};
  wl_node_layout_t layout = {
      .rx_meta = n->rx_meta, .instance = id, .session = role == WL_SESSION_NONE ? NULL : &n->session,
      .session_config = {.ops = &wl_endpoint_session_ops, .role = role, .lease_ms = lease, .session_user = n,
                         .on_open = opened, .on_close = closed},
      .rx_storage = n->rx[0], .rx_storage_size = sizeof(n->rx), .rx_unit_size = 32,
      .rx_wire_max = 31, .tx_wire_max = 31, .route = count_route};
  CHECK(wl_node_bind_transport(&n->node, &layout, &n->transport.base) == WL_OK);
  CHECK(wl_node_session_role(&n->node) == role);
  return 0;
}

static int exchange(lease_node_t *c, lease_node_t *s, uint32_t tick) {
  CHECK(wl_node_step(&c->node, tick) == WL_OK);
  CHECK(wl_node_step(&s->node, tick) == WL_OK);
  CHECK(wl_node_step(&c->node, tick) == WL_OK);
  return 0;
}

static int test_leases(void) {
  static lease_node_t a, b, s;
  CHECK(!bind_lease(&a, WL_SESSION_NONE, 5, 0));
  a.lost = 1;
  uint8_t open[WL_WIRE_SESSION_FRAME_SIZE];
  CHECK(wl_wire_session_seal(open, sizeof(open), WL_WIRE_SESSION_OPEN, 2, 45, 0) == WL_OK);
  CHECK(wl_node_rx_packet(&a.node, open, sizeof(open)) == WL_OK);
  CHECK(wl_node_step(&a.node, 0) == WL_ERR_NOT_SUPPORTED && !a.routed && a.lost);
  CHECK(wl_node_close(&a.node, 0) == WL_OK);
  a.lost = 0;
  CHECK(!bind_lease(&a, WL_SESSION_CLIENT, 1, 45));
  CHECK(!bind_lease(&s, WL_SESSION_SERVER, 3, 30));
  CHECK(!bind_lease(&b, WL_SESSION_CLIENT, 2, 45));
  a.destination = b.destination = &s.node;
  s.destination = &b.node;
  uint8_t msg[] = {0x57, WL_WIRE_MSG, 1, 0};
  uint8_t request[] = {0x57, WL_WIRE_RPC_REQ, 1, 0, 2, 0, 0, 0, 1, 0, 0, 0};
  CHECK(wl_node_rx_packet(&s.node, msg, sizeof(msg)) == WL_OK);
  CHECK(wl_node_rx_packet(&s.node, request, sizeof(request)) == WL_OK);
  uint32_t base = UINT32_MAX - 16U;
  CHECK(wl_node_step(&s.node, base) == WL_OK && !s.routed);
  b.destination = NULL;
  CHECK(wl_node_step(&b.node, base) == WL_OK);
  CHECK(wl_node_session_reject_status(&b.node) == WL_ERR_NOT_CONNECTED);
  b.destination = &s.node;
  s.destination = &a.node;
  CHECK(!exchange(&a, &s, base));
  CHECK(a.opens == 1 && s.opens == 1 && s.opened_peer == 1 && a.opened_peer == 1);
  CHECK(wl_node_peer_session(&s.node) == 1 && a.session.granted_lease_ms == 30);
  CHECK(wl_node_readiness(&a.node, base).next_deadline_ms == 10);
  CHECK(wl_node_readiness(&s.node, base).next_deadline_ms == 30);

  for (unsigned i = 1; i <= 300; ++i) CHECK(!exchange(&a, &s, base + i));
  CHECK(a.pings == 30 && !a.closes && !s.closes);
  a.destination = NULL; /* Continue running the client, but drop its keepalives. */
  for (unsigned i = 301; i <= 325; ++i) CHECK(wl_node_step(&a.node, base + i) == WL_OK);
  CHECK(a.pings == 32 && !a.closes);
  /* Only the incumbent's request renews the lease; MSG has no identity. */
  uint32_t t = base + 325;
  request[4] = 1;
  CHECK(wl_node_rx_packet(&s.node, request, sizeof(request)) == WL_OK);
  CHECK(wl_node_step(&s.node, t) == WL_OK && s.routed == 1);
  CHECK(wl_node_readiness(&s.node, t).next_deadline_ms == 30);
  CHECK(wl_node_rx_packet(&s.node, msg, sizeof(msg)) == WL_OK);
  CHECK(wl_node_step(&s.node, t + 1) == WL_OK && s.routed == 2);
  CHECK(wl_node_readiness(&s.node, t + 1).next_deadline_ms == 29);

  s.destination = &b.node;
  request[4] = 2;
  CHECK(wl_node_rx_packet(&s.node, request, sizeof(request)) == WL_OK);
  CHECK(wl_node_step(&s.node, t + 2) == WL_OK);
  CHECK(wl_node_step(&b.node, t + 2) == WL_OK);
  CHECK(wl_node_session_reject_status(&b.node) == WL_ERR_BUSY && s.routed == 2);
  unsigned rejects = s.rejects;
  CHECK(!exchange(&b, &s, t + 3) && s.rejects == rejects + 1);
  CHECK(wl_node_session_state(&b.node) == WL_SESSION_CONNECTING);
  CHECK(wl_node_session_reject_status(&b.node) == WL_ERR_BUSY);
  CHECK(wl_node_peer_session(&s.node) == 1 && s.opens == 1);
  CHECK(wl_node_step(&a.node, t + 5) == WL_OK);
  CHECK(a.reason == WL_SESSION_CLOSE_TIMEOUT && a.closes == 1);
  for (unsigned i = 4; i <= 47; ++i) CHECK(!exchange(&b, &s, t + i));
  CHECK(s.reason == WL_SESSION_CLOSE_TIMEOUT && s.closed_peer == 1 && s.resets == 1);
  CHECK(wl_node_session_state(&b.node) == WL_SESSION_ACTIVE && b.opens == 1);
  CHECK(wl_node_session_reject_status(&b.node) == 0 && wl_node_peer_session(&s.node) == 2);
  CHECK(s.opens == 2);
  CHECK(wl_node_session_close(&b.node) == WL_OK);
  CHECK(wl_node_session_state(&b.node) == WL_SESSION_CLOSING && !b.closes);
  CHECK(!exchange(&b, &s, t + 47));
  CHECK(b.reason == WL_SESSION_CLOSE_LOCAL && b.closes == 1);
  CHECK(s.reason == WL_SESSION_CLOSE_PEER && s.closed_peer == 2 && s.resets == 2);
  CHECK(wl_node_session_state(&b.node) == WL_SESSION_IDLE);

  CHECK(wl_node_close(&b.node, t + 47) == WL_OK);
  CHECK(!bind_lease(&b, WL_SESSION_CLIENT, 4, 45));
  CHECK(!exchange(&b, &s, t + 47));
  s.lost = 1;
  CHECK(wl_node_step(&s.node, t + 47) == WL_OK && s.reason == WL_SESSION_CLOSE_LINK_LOST);
  CHECK(s.resets == 3 && s.closed_peer == 4 && !s.lost);
  CHECK(wl_node_close(&s.node, t + 47) == WL_OK && wl_node_close(&a.node, t + 47) == WL_OK);
  CHECK(wl_node_close(&b.node, t + 47) == WL_OK && b.reason == WL_SESSION_CLOSE_LOCAL);
  return 0;
}

/* Generated bind entry points own all session storage and callback wiring. */
static lease_client_node_t host;
static lease_server_node_t device;
static uint32_t timed_out_peer;
static int32_t rpc_output;

static wl_err_t host_write(lease_client_node_t *self, const uint8_t *data, size_t length) {
  (void)self;
  return wl_node_rx_packet(&device.node, data, length);
}
static wl_err_t device_write(lease_server_node_t *self, const uint8_t *data, size_t length) {
  (void)self;
  return wl_node_rx_packet(&host.node, data, length);
}
static void host_open(void *user, uint32_t peer) {
  *(uint32_t *)user = peer;
}
int32_t lease_server_on_execute(lease_server_node_t *self, const request_t *request,
                                response_t *response) {
  if (self != &device) return WL_ERR_INVALID_ARG;
  response->output = request->input + 1;
  return WL_OK;
}
static void host_response(lease_client_node_t *self, wl_rpc_result_t value,
                          const response_t *response) {
  if (self == &host && value.outcome == WL_RPC_SUCCESS && response)
    rpc_output = response->output;
}
void lease_server_on_session_close(lease_server_node_t *self, uint32_t peer,
                                   wl_session_close_reason_t reason) {
  if (self == &device && reason == WL_SESSION_CLOSE_TIMEOUT) timed_out_peer = peer;
}

static int generated_session(void) {
  uint32_t opened_peer = 0;
  const lease_client_handlers_t handlers = {.on_session_open = host_open};
  const request_t request = {.input = 41};
  CHECK(lease_server_bind_sync_instance(&device, 22, device_write) == WL_OK);
  CHECK(lease_client_bind_sync_instance(&host, 11, host_write, &handlers, &opened_peer) == WL_OK);
  CHECK(lease_client_call_execute(&host, &request, host_response) == WL_ERR_NOT_CONNECTED);
  CHECK(wl_node_step(&host.node, 0) == WL_OK);
  CHECK(wl_node_step(&device.node, 0) == WL_OK);
  CHECK(wl_node_step(&host.node, 0) == WL_OK && opened_peer == 11);
  CHECK(wl_node_peer_session(&device.node) == 11);

  /* At 9 ms no keepalive is due. Only Execute renews the 30 ms server lease. */
  CHECK(lease_client_call_execute(&host, &request, host_response) == WL_OK);
  CHECK(wl_node_step(&host.node, 9) == WL_OK);
  CHECK(wl_node_step(&device.node, 9) == WL_OK);
  CHECK(wl_node_step(&host.node, 9) == WL_OK && rpc_output == 42);
  CHECK(wl_node_step(&device.node, 38) == WL_OK);
  CHECK(wl_node_session_state(&device.node) == WL_SESSION_ACTIVE && timed_out_peer == 0);
  CHECK(wl_node_step(&device.node, 39) == WL_OK);
  CHECK(wl_node_session_state(&device.node) == WL_SESSION_IDLE && timed_out_peer == 11);
  CHECK(wl_node_close(&host.node, 39) == WL_OK);
  CHECK(wl_node_close(&device.node, 39) == WL_OK);
  return 0;
}

int session_run(wl_session_source_t native) {
  CHECK(generated_session() == 0);
  CHECK(test_leases() == 0);
  wl_session_source_t source = {next_identity, NULL};
  wl_call_handle_t old, current;
  uint32_t sentinel = 42;
  source_mode = 1;
  CHECK(wl_session_next(source, 0, &sentinel) == WL_ERR_IO && sentinel == 42);
  CHECK(init(&client, source, false) == WL_ERR_IO);
  source_mode = 2;
  CHECK(wl_session_next(source, 0, &sentinel) == WL_ERR_INVALID_STATE && sentinel == 42);
  CHECK(init(&client, source, false) == WL_ERR_INVALID_STATE);
  source_mode = 3;
  CHECK(wl_session_next(source, identity, &sentinel) == WL_ERR_INVALID_STATE && sentinel == 42);
  source_mode = 0;
  client.peer = &server.endpoint.node.port; server.peer = &client.endpoint.node.port;
  CHECK(init(&client, source, false) == WL_OK && init(&server, source, true) == WL_OK);
  CHECK(client.previous != server.previous);
  unsigned reads = source_reads;
  CHECK(call(40, &old) == WL_OK && old.operation == 1 && drain() == 0);
  CHECK(notifications == 1 && executed == 1 && result.outcome == WL_RPC_SUCCESS && owned.output == 41);
  uint8_t stale_request[96], stale_success[96], stale_reject[96];
  size_t request_size = client.length, success_size = server.length, metadata_size = 0;
  memcpy(stale_request, client.captured, request_size);
  memcpy(stale_success, server.captured, success_size);
  CHECK(wl_wire_rpc_write(stale_reject + 4, sizeof(stale_reject) - 4,
    old.instance, old.operation, 7, &metadata_size) == WL_OK);
  CHECK(wl_wire_frame_seal(stale_reject, sizeof(stale_reject), WL_WIRE_RPC_ERR, RESPONSE_MESSAGE_ID, metadata_size) == WL_OK);
  CHECK(source_reads == reads && close_owner(&client) == 0);
  source_mode = 3; identity = old.instance;
  CHECK(init(&client, source, false) == WL_ERR_INVALID_STATE);
  source_mode = 0; identity += 100;
  CHECK(init(&client, source, false) == WL_OK);
  CHECK(call(50, &current) == WL_OK && current.operation == old.operation && current.instance != old.instance);
  CHECK(wl_endpoint_cancel(&client.endpoint.node.core, old) == WL_ERR_NOT_FOUND);
  CHECK(inject(&client.endpoint.node.port, stale_success, success_size) == WL_OK);
  CHECK(inject(&client.endpoint.node.port, stale_reject, metadata_size + 4) == WL_OK);
  CHECK(wl_node_step(&client.endpoint.node, now) == WL_OK && notifications == 1);
  /* Requests are not replay-deduplicated. The old request executes again, but
   * its response cannot complete a call from the new instance. */
  CHECK(inject(&server.endpoint.node.port, stale_request, request_size) == WL_OK);
  CHECK(drain() == 0 && notifications == 2 && executed == 3);
  CHECK(result.outcome == WL_RPC_SUCCESS && owned.output == 51);
  reads = source_reads;
  CHECK(call(-1, &current) == WL_OK && drain() == 0);
  CHECK(result.outcome == WL_RPC_REJECTED && result.status == 7);
  for (unsigned i = 0; i < 100; ++i) {
    CHECK(call((int)i, &current) == WL_OK && drain() == 0);
    CHECK(result.outcome == WL_RPC_SUCCESS && owned.output == (int32_t)i + 1);
  }
  CHECK(source_reads == reads);
  /* Test-only private-state seed: production exposes no operation-ID knob. */
  client.endpoint.client.operation = UINT32_MAX - 1;
  CHECK(call(80, &old) == WL_OK && old.operation == UINT32_MAX && drain() == 0);
  unsigned count = notifications;
  CHECK(call(90, &current) == WL_ERR_ID_EXHAUSTED && notifications == count);
  CHECK(close_owner(&client) == 0 && owned.output == 81);
  CHECK(init(&client, source, false) == WL_OK);
  CHECK(call(90, &current) == WL_OK && current.operation == 1 && current.instance != old.instance);
  CHECK(wl_endpoint_cancel(&client.endpoint.node.core, old) == WL_ERR_NOT_FOUND);
  CHECK(drain() == 0 && notifications == count + 1 && owned.output == 91);
  CHECK(close_owner(&client) == 0 && close_owner(&server) == 0 && owned.output == 91);
  printf("SESSION fresh/old-success/old-reject/replayed-request/exhaustion hot_reads=0 endpoint_bytes=%u PASS\n",
    (unsigned)sizeof(client.endpoint));
  /* Native source initialization is explicit outer work too. */
  sentinel = 0;
  wl_err_t error = wl_session_next(native, 0, &sentinel);
  if (error == WL_OK) {
    CHECK(init(&client, native, false) == WL_OK);
    uint32_t previous = client.previous;
    CHECK(close_owner(&client) == 0 && init(&client, native, false) == WL_OK);
    CHECK(client.previous != previous && close_owner(&client) == 0);
    puts("SESSION platform endpoint reinit PASS");
  } else CHECK(error == WL_ERR_NOT_SUPPORTED);
  return 0;
}
