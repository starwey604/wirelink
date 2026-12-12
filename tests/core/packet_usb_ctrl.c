/* SPDX-License-Identifier: Apache-2.0 */
#include "ctrl_device.h"
#include "wirelink/wire.h"
#include <string.h>
#ifdef WL_PACKET_ZTEST
#include <zephyr/ztest.h>
#define CHECK(x) zassert_true((x), "%s:%d: %s", __FILE__, __LINE__, #x)
#else
#include <assert.h>
#include "discovery.h"
#include "wirelink/usb_ctrl.h"
#include "wirelink/node.h"
#define CHECK(x) assert(x)
#endif

typedef struct {
  wl_packet_port_t port;
  wl_packet_rx_meta_t meta[8];
  uint8_t rx[8][256];
} ring_t;

static void init_ring(ring_t *ring, void *user, wl_packet_sink_fn sink, uint8_t slots) {
  wl_packet_config_t cfg = {.instance = 1, .rx_slots = slots, .rx_meta = ring->meta,
      .rx_storage = ring->rx[0], .rx_storage_size = sizeof(ring->rx), .rx_unit_size = 256,
      .user = user, .submit = sink};
  CHECK(wl_packet_init(&ring->port, &cfg) == WL_OK);
}

static wl_packet_submit_t device_tx(void *user, const uint8_t *data, size_t n,
                                    wl_packet_token_t token) {
  return wl_ctrl_submit(user, data, n, token);
}

static void device_contract(void) {
  ring_t ring;
  wl_ctrl_device_t d = {.port = &ring.port, .mtu = 256, .enabled = true, .seq = UINT16_MAX};
  init_ring(&ring, &d, device_tx, 2);
  uint8_t frame[256] = {0x57, 0, 1}, data[256];
  wl_ctrl_request_t info = {0xc1, 0x50, 0, 1, 12}, read = {0xc1, 0x52, 0, 1, 256};
  wl_ctrl_request_t write = {0x41, 0x51, UINT16_MAX, 1, 256}, reset = {0x41, 0x53, 0, 1, 0};
  CHECK(wl_ctrl_in(&d, 1, info, data, 12) == 12);
  const uint8_t expected[] = {'W','L','C','T',1,1,0,1,0,1,255,255};
  CHECK(!memcmp(data, expected, 12));
  CHECK(wl_ctrl_in(&d, 1, read, data, 256) == 0);
  const wl_ctrl_request_t invalid[] = {
    {0x40,0x51,UINT16_MAX,1,256}, {0x41,0x51,UINT16_MAX,257,256},
    {0x41,0x51,UINT16_MAX,1,257}, {0x41,0x51,UINT16_MAX,1,3},
    {0x41,0x51,1,1,256}, {0x41,0x54,0,1,0}, {0x41,0x53,1,1,0}
  };
  for (size_t i = 0; i < sizeof(invalid)/sizeof(*invalid); ++i)
    CHECK(wl_ctrl_out(&d, 1, invalid[i], NULL, 0) < 0);
  CHECK(!wl_ctrl_out(&d, 1, write, NULL, 0));
  CHECK(!wl_packet_rx_ready(d.port) && wl_packet_rx_available(d.port) && d.seq == UINT16_MAX);
  CHECK(wl_ctrl_out(&d, 1, write, frame, 255) < 0);
  CHECK(!wl_ctrl_out(&d, 1, write, frame, 256) && d.seq == 0);
  CHECK(wl_ctrl_out(&d, 1, write, frame, 256) < 0);
  write.value = 0;
  CHECK(!wl_ctrl_out(&d, 1, write, frame, 256));
  write.value = 1;
  CHECK(wl_ctrl_out(&d, 1, write, NULL, 0) < 0 && d.seq == 1);
  CHECK(wl_ctrl_in(&d, 1, info, data, 12) == 12 && data[5] == 3);
  wl_packet_token_t token;
  CHECK(!wl_packet_tx_submit(d.port, frame, 256, &token));
  CHECK(d.tx == frame && wl_ctrl_in(&d, 1, read, data, 255) < 0 && d.tx == frame);
  CHECK(!wl_ctrl_out(&d, 1, reset, NULL, 0) && !d.seq);
  wl_ctrl_bus(&d, true, true);
  CHECK(wl_packet_tx_take(d.port, &token) & WL_PACKET_TX_ERROR);
  CHECK(!wl_packet_tx_take(d.port, &token));
  CHECK(wl_ctrl_in(&d, 1, read, data, 256) < 0);
  wl_ctrl_bus(&d, true, false);
  wl_ctrl_service(&d, false);
  CHECK(!wl_packet_rx_ready(d.port));
  const uint16_t sizes[] = {63,64,65,127,128,192,255,256};
  for (size_t i = 0; i < sizeof(sizes)/sizeof(*sizes); ++i) {
    uint16_t n = sizes[i];
    frame[n-1] = (uint8_t)i;
    CHECK(!wl_packet_tx_submit(d.port, frame, n, &token));
    CHECK(wl_ctrl_in(&d, 1, read, data, 256) == n && !memcmp(data, frame, n));
    CHECK(wl_packet_tx_take(d.port, &token) == (WL_PACKET_CONSUMED | WL_PACKET_DRAINED));
    CHECK(wl_ctrl_in(&d, 1, read, data, 256) == 0);
  }
}

#ifdef WL_PACKET_ZTEST
ZTEST(usb_ctrl, protocol) { device_contract(); }
ZTEST_SUITE(usb_ctrl, NULL, NULL, NULL, NULL, NULL);
#else
typedef struct {
  wl_ctrl_device_t device;
  unsigned closes, reads, writes, infos, burst;
  bool timeout_write, timeout_info, disconnect, bad_version, bad_mtu;
} bus_t;

static int control(void *user, uint8_t type, uint8_t op, uint16_t value, uint16_t index,
                   uint8_t *data, uint16_t length, uint32_t timeout) {
  bus_t *b = user;
  CHECK(index == 1 && timeout == 100 && !b->closes);
  wl_ctrl_request_t r = {type, op, value, index, length};
  if (type == WL_CTRL_IN) {
    if (op == WL_CTRL_INFO) {
      ++b->infos;
      if (b->timeout_info) {
        b->timeout_info = false;
        return WL_USB_CTRL_TIMEOUT;
      }
    } else {
      ++b->reads;
      if (b->burst) {
        --b->burst;
        CHECK(!wl_wire_frame_seal(data, length, WL_WIRE_MSG, 1, 0));
        return 4;
      }
    }
    int n = wl_ctrl_in(&b->device, 1, r, data, length);
    if (op == WL_CTRL_INFO && b->bad_version) data[4] = 2;
    if (op == WL_CTRL_INFO && b->bad_mtu) data[9] = 3;
    return n;
  }
  if (op == WL_CTRL_WRITE) {
    ++b->writes;
    if (b->disconnect) return WL_USB_CTRL_DISCONNECTED;
  }
  if (wl_ctrl_out(&b->device, 1, r, NULL, 0)) return WL_USB_CTRL_STALL;
  if (length && wl_ctrl_out(&b->device, 1, r, data, length)) return WL_USB_CTRL_STALL;
  if (length && b->timeout_write) {
    b->timeout_write = false;
    return WL_USB_CTRL_TIMEOUT; /* Admission succeeded, status lost. */
  }
  return length;
}

static void close_io(void *user) { ++((bus_t *)user)->closes; }

static wl_err_t open_bus(bus_t *bus, wl_usb_ctrl_t **out) {
  wl_usb_ctrl_io_t io = {bus, control, close_io};
  wl_usb_ctrl_config_t cfg = {.io = &io, .interface_number = 1};
  return wl_usb_ctrl_open(out, &cfg);
}

static wl_packet_submit_t host_tx(void *user, const uint8_t *data, size_t n,
                                  wl_packet_token_t token) {
  wl_transport_t *t = user;
  return t->ops->submit(t, data, n, token);
}

static void host_contract(void) {
  ring_t peer, host;
  bus_t b = {.device = {.port = &peer.port, .mtu = 256, .enabled = true}};
  init_ring(&peer, &b.device, device_tx, 2);
  wl_usb_ctrl_t *a;
  b.bad_version = true;
  CHECK(open_bus(&b, &a) == WL_ERR_PROTOCOL_VERSION && !a && b.closes == 1);
  b.bad_version = false;
  b.bad_mtu = true;
  b.closes = 0;
  CHECK(open_bus(&b, &a) == WL_ERR_BAD_FRAME && !a && b.closes == 1);
  b.bad_mtu = false;
  b.closes = 0;
  CHECK(!open_bus(&b, &a));
  wl_ctrl_service(&b.device, false);
  wl_transport_t *t = wl_usb_ctrl_transport(a);
  init_ring(&host, t, host_tx, 8);
  const wl_transport_ops_t *ops = t->ops;
  wl_transport_attach_t layout = {.port = &host.port, .rx_wire_max = 256, .tx_wire_max = 257};
  CHECK(ops->attach(t, &layout) == WL_ERR_FRAME_TOO_LONG);
  layout.tx_wire_max = 256;
  CHECK(!ops->attach(t, &layout));
  uint32_t now = UINT32_MAX - 5;
  for (unsigned ms = 1; ms <= 16; ms *= 2) {
    CHECK(!ops->service(t, now));
    CHECK(ops->readiness(t, now).next_deadline_ms == ms);
    now += ms;
  }
  b.burst = 9;
  CHECK(!ops->service(t, now) && b.burst == 5);
  CHECK(!ops->service(t, now) && b.burst == 1);
  CHECK(!ops->service(t, now) && b.burst == 1 && !ops->readiness(t, now).runnable);
  CHECK(!wl_packet_rx_purge(&host.port));
  CHECK(!ops->service(t, now) && !b.burst);
  uint8_t frame[4] = {0x57, 0, 1};
  wl_packet_token_t token;
  b.timeout_write = b.timeout_info = true;
  unsigned reads = b.reads, infos = b.infos;
  CHECK(!wl_packet_tx_submit(&host.port, frame, 4, &token));
  CHECK(!ops->service(t, now) && b.reads > reads && b.infos == infos + 1);
  CHECK(!wl_packet_tx_ready(&host.port) && b.device.seq == 1);
  CHECK(!ops->service(t, ++now) && b.writes == 1 && b.infos == infos + 2);
  CHECK(wl_packet_tx_take(&host.port, &token) & WL_PACKET_DRAINED);
  CHECK(!wl_packet_rx_push(&peer.port, frame, 4));
  CHECK(!wl_packet_tx_submit(&host.port, frame, 4, &token));
  CHECK(!ops->service(t, now) && !wl_packet_tx_ready(&host.port) && b.device.seq == 1);
  CHECK(!wl_packet_rx_purge(&peer.port));
  CHECK(!ops->service(t, ++now));
  CHECK(!ops->service(t, ++now) && b.device.seq == 2);
  CHECK(wl_packet_tx_take(&host.port, &token) & WL_PACKET_DRAINED);
  wl_usb_ctrl_stats_t stats;
  wl_usb_ctrl_get_stats(a, &stats);
  CHECK(stats.sent == 2 && stats.stalls == 1 && stats.timeouts == 2 && stats.received == 9);
  b.disconnect = true;
  CHECK(!wl_packet_tx_submit(&host.port, frame, 4, &token));
  CHECK(ops->service(t, now) == WL_ERR_IO && ops->take_link_loss(t) && !ops->take_link_loss(t));
  CHECK(wl_packet_tx_take(&host.port, &token) & WL_PACKET_TX_ERROR);
  CHECK(!ops->stop(t));
  wl_usb_ctrl_close(a);
  CHECK(b.closes == 1);
}

static void discovery(void) {
  struct libusb_interface_descriptor gs = {.bInterfaceClass = 0xff, .bNumEndpoints = 2};
  struct libusb_interface_descriptor ctrl = {.bInterfaceNumber = 1, .bInterfaceClass = 0xff,
      .bInterfaceSubClass = 0x57, .bInterfaceProtocol = 0x43};
  struct libusb_interface interfaces[] = {{&gs, 1}, {&ctrl, 1}};
  struct libusb_config_descriptor cfg = {.bNumInterfaces = 2, .interface = interfaces};
  uint8_t number = 0;
  CHECK(wl_usb_ctrl_scan(&cfg, -1, false, &number) == WL_OK && number == 1);
  CHECK(wl_usb_ctrl_scan(&cfg, 0, false, &number) == WL_ERR_NOT_FOUND);
  CHECK(wl_usb_ctrl_scan(&cfg, -1, true, &number) == WL_ERR_BUSY); /* Second matching device. */
  ctrl.bAlternateSetting = 1;
  CHECK(wl_usb_ctrl_scan(&cfg, -1, false, &number) == WL_ERR_NOT_FOUND);
  ctrl.bAlternateSetting = 0;
  ctrl.bNumEndpoints = 1;
  CHECK(wl_usb_ctrl_scan(&cfg, -1, false, &number) == WL_ERR_NOT_FOUND);
  ctrl.bNumEndpoints = 0;
  gs = ctrl;
  gs.bInterfaceNumber = 0;
  CHECK(wl_usb_ctrl_scan(&cfg, -1, false, &number) == WL_ERR_BUSY);
  CHECK(wl_usb_ctrl_scan(&cfg, 0, false, &number) == WL_OK && number == 0);
}

#ifdef WL_TEST_CTRL_NODES
#include "session.h"
#include "../fixtures/model_transport.h"
static lease_server_node_t server;
static lease_client_node_t client;
static int answer, calls, closed;

static int loss(wl_transport_t *t) {
  return wl_ctrl_take_loss(((model_transport_t *)t)->context);
}
static wl_err_t pump(wl_transport_t *t, uint32_t now) {
  (void)now;
  wl_ctrl_service(((model_transport_t *)t)->context, true);
  return WL_OK;
}
int32_t lease_server_on_execute(lease_server_node_t *s, const request_t *r, response_t *out) {
  CHECK(s == &server);
  ++calls;
  out->output = r->input + 1;
  return WL_OK;
}
void lease_server_on_session_close(lease_server_node_t *s, uint32_t peer,
                                   wl_session_close_reason_t reason) {
  CHECK(s == &server && peer == 11 && reason == WL_SESSION_CLOSE_PEER);
  ++closed;
}
static void response(lease_client_node_t *c, wl_rpc_result_t result, const response_t *r) {
  CHECK(c == &client && result.outcome == WL_RPC_SUCCESS && r);
  answer = r->output;
}
static void session(void) {
  bus_t b = {.device = {.port = &server.node.port, .mtu = 256, .enabled = true}};
  wl_transport_ops_t ops = model_transport_ops;
  ops.take_link_loss = loss;
  ops.service = pump;
  model_transport_t transport = {.base = {&ops}, .sink = device_tx, .context = &b.device};
  CHECK(!lease_server_bind_instance(&server, 22, &transport.base));
  uint8_t stale[WL_WIRE_SESSION_FRAME_SIZE];
  CHECK(!wl_wire_session_seal(stale, sizeof(stale), WL_WIRE_SESSION_OPEN, 33, 30, 0));
  CHECK(control(&b, 0x41, 0x51, 0, 1, stale, sizeof(stale), 100) == sizeof(stale) && b.device.seq == 1);
  wl_usb_ctrl_t *a;
  CHECK(!open_bus(&b, &a) && !b.device.seq);
  CHECK(!wl_node_step(&server.node, 0) && !wl_node_step(&server.node, 0));
  CHECK(wl_node_session_state(&server.node) == WL_SESSION_IDLE && !b.device.tx);
  lease_client_handlers_t handlers = {0};
  CHECK(!lease_client_bind_instance(&client, 11, wl_usb_ctrl_transport(a), &handlers, NULL));
  for (unsigned i = 0; i < 18; ++i) {
    if (i == 5) {
      CHECK(wl_node_peer_session(&server.node) == 11);
      b.timeout_write = true;
      CHECK(!lease_client_call_execute(&client, &(request_t){.input = 41}, response));
    }
    if (i == 12) {
      CHECK(answer == 42 && calls == 1);
      CHECK(!wl_node_session_close(&client.node));
    }
    CHECK(!wl_node_step(&client.node, i));
    CHECK(!wl_node_step(&server.node, i));
  }
  CHECK(closed == 1 && wl_node_session_state(&client.node) == WL_SESSION_IDLE);
  CHECK(!wl_node_close(&server.node, 18) && !wl_node_close(&client.node, 18));
  wl_usb_ctrl_close(a);
  CHECK(b.closes == 1);
}
#endif

int main(void) {
  discovery();
  device_contract();
  host_contract();
#ifdef WL_TEST_CTRL_NODES
  session();
#endif
  return 0;
}
#endif
