/* SPDX-License-Identifier: Apache-2.0 */
#define _POSIX_C_SOURCE 200809L
#include "spi_internal.h"
#include "../../spi_common/block.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/gpio.h>
#include <linux/spi/spidev.h>
#include <poll.h>
#include <stdlib.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

struct wl_spi {
  wl_transport_t transport;
  wl_spi_backend_t backend;
  wl_spi_config_t config;
  wl_packet_port_t *port;
  wl_spi_stats_t stats;
  int fd, wake_fd, drdy_fd;
  size_t block_size, rx_frame_max;
  uint32_t last_poll;
  bool polled, drdy_pending;
  uint8_t tx[WL_SPI_BLOCK_MAX], rx[WL_SPI_BLOCK_MAX];
};

static int control(wl_spi_t *s, int fd, unsigned long request, void *arg) {
  return s->backend.control(s->backend.user, fd, request, arg);
}

static int level(const wl_spi_t *s) {
  if (s->drdy_fd < 0) return 0;
  struct gpio_v2_line_values v = {.mask = 1};
  if (s->backend.control(s->backend.user, s->drdy_fd, GPIO_V2_LINE_GET_VALUES_IOCTL, &v) < 0)
    return -1;
  return (v.bits & 1U) != 0;
}

static wl_err_t drain(int fd, void *buf, size_t n) {
  for (;;) {
    ssize_t count = read(fd, buf, n);
    if (count > 0 || (count < 0 && errno == EINTR)) continue;
    return count < 0 && errno == EAGAIN ? WL_OK : WL_ERR_IO;
  }
}

static wl_err_t attach(wl_transport_t *transport, const wl_transport_attach_t *info) {
  wl_spi_t *s = (wl_spi_t *)transport;
  if (s->port) return WL_ERR_BUSY;
  size_t n = wl_spi_block_size(s->config.block_size, info);
  if (!n) return WL_ERR_INVALID_ARG;
  struct gpio_v2_line_event event;
  if (s->drdy_fd >= 0 && drain(s->drdy_fd, &event, sizeof(event)) != WL_OK) return WL_ERR_IO;
  int active = level(s);
  if (active < 0) return WL_ERR_IO;
  s->drdy_pending = active != 0;
  s->polled = false;
  s->block_size = n;
  s->rx_frame_max = info->rx_wire_max >= 4U ? info->rx_wire_max - 4U : 0;
  s->port = info->port;
  return WL_OK;
}

static wl_err_t exchange(wl_spi_t *s, const uint8_t *data, size_t length, bool *idle) {
  wl_spi_stage(s->tx, s->block_size, data, length);
  struct spi_ioc_transfer xfer = {.tx_buf = (uintptr_t)s->tx, .rx_buf = (uintptr_t)s->rx,
                                  .len = (uint32_t)s->block_size};
  s->drdy_pending = false;
  if (control(s, s->fd, SPI_IOC_MESSAGE(1), &xfer) != (int)s->block_size) {
    ++s->stats.errors;
    return WL_ERR_IO;
  }
  wl_err_t err = wl_spi_receive(s->port, s->rx, s->block_size, s->rx_frame_max);
  *idle = err == WL_ERR_NO_DATA;
  if (err == WL_OK) ++s->stats.received;
  else if (err == WL_ERR_WOULD_BLOCK) ++s->stats.rx_drops;
  else if (!*idle) ++s->stats.rejected;
  int active = level(s);
  if (active < 0) ++s->stats.errors; /* The SPI transfer itself already completed. */
  s->drdy_pending = active > 0;
  return WL_OK;
}

static wl_packet_submit_t submit(wl_transport_t *t, const uint8_t *data, size_t n,
                                 wl_packet_token_t token) {
  (void)token;
  wl_spi_t *s = (wl_spi_t *)t;
  bool idle;
  if (!s->port || !data || n < 4 || n > s->block_size || exchange(s, data, n, &idle) != WL_OK)
    return WL_PACKET_FAILED;
  ++s->stats.sent;
  return WL_PACKET_SENT;
}

static wl_io_readiness_t readiness(const wl_transport_t *t, uint32_t now) {
  const wl_spi_t *s = (const wl_spi_t *)t;
  if (s->port && wl_packet_rx_available(s->port)) {
    if (s->drdy_pending || level(s) != 0) return wl_io_readiness_at(0);
    if (s->config.poll_ms)
      return wl_io_readiness_at(wl_spi_poll_delay(now, s->last_poll, s->config.poll_ms, s->polled));
  }
  return wl_io_readiness_idle();
}

static wl_err_t service(wl_transport_t *t, uint32_t now) {
  wl_spi_t *s = (wl_spi_t *)t;
  if (!s->port) return WL_OK;
  bool due = s->config.poll_ms && !wl_spi_poll_delay(now, s->last_poll, s->config.poll_ms, s->polled);
  for (unsigned i = 0; i < s->config.service_budget && wl_packet_rx_available(s->port); ++i) {
    if (!due && !s->drdy_pending) {
      int active = level(s);
      if (active < 0) { ++s->stats.errors; return WL_ERR_IO; }
      if (!active) break;
    }
    if (i && s->config.inter_frame_delay_us) {
      struct timespec ts = {.tv_nsec = s->config.inter_frame_delay_us * 1000L};
      while (nanosleep(&ts, &ts) && errno == EINTR) {}
    }
    s->polled = true;
    s->last_poll = now;
    bool idle;
    if (exchange(s, NULL, 0, &idle) != WL_OK) return WL_ERR_IO;
    due = s->drdy_fd < 0 && !idle;
  }
  return WL_OK;
}

static void notify(wl_transport_t *t) {
  uint64_t one = 1;
  while (write(((wl_spi_t *)t)->wake_fd, &one, sizeof(one)) < 0 && errno == EINTR) {}
}

static wl_err_t wait(wl_transport_t *t, uint32_t ms) {
  wl_spi_t *s = (wl_spi_t *)t;
  struct pollfd fds[] = {{s->wake_fd, POLLIN, 0}, {s->drdy_fd, POLLIN, 0}};
  /* An interrupted wait returns to the owner to resample its deadlines. */
  int n = poll(fds, 2, ms == UINT32_MAX ? -1 : ms > INT_MAX ? INT_MAX : (int)ms);
  if (!n) return WL_ERR_NO_DATA;
  if (n < 0) return errno == EINTR ? WL_OK : WL_ERR_IO;
  if ((fds[0].revents | fds[1].revents) & (POLLERR | POLLHUP | POLLNVAL)) return WL_ERR_IO;
  uint64_t count;
  if ((fds[0].revents & POLLIN) && drain(s->wake_fd, &count, sizeof(count)) != WL_OK)
    return WL_ERR_IO;
  if (fds[1].revents & POLLIN) {
    struct gpio_v2_line_event event;
    s->drdy_pending = true;
    return drain(s->drdy_fd, &event, sizeof(event));
  }
  return WL_OK;
}

static wl_err_t stop(wl_transport_t *t) {
  ((wl_spi_t *)t)->port = NULL;
  return WL_OK;
}

static const wl_transport_ops_t ops = {.attach = attach, .submit = submit, .service = service,
  .readiness = readiness, .notify = notify, .wait = wait, .stop = stop};

static int request_line(wl_spi_t *s, const wl_spi_config_t *c) {
  int chip = open(c->drdy_chip, O_RDONLY | O_CLOEXEC);
  if (chip < 0) return -1;
  struct gpio_v2_line_request req = {.offsets = {c->drdy_line}, .num_lines = 1,
    .consumer = "wirelink", .config.flags = GPIO_V2_LINE_FLAG_INPUT | GPIO_V2_LINE_FLAG_EDGE_RISING |
      (c->drdy_active_low ? GPIO_V2_LINE_FLAG_ACTIVE_LOW : 0)};
  int ret = control(s, chip, GPIO_V2_GET_LINE_IOCTL, &req);
  int saved = errno;
  close(chip);
  if (ret < 0) { errno = saved; return -1; }
  s->drdy_fd = req.fd;
  int flags = fcntl(req.fd, F_GETFL);
  return flags < 0 ? -1 : fcntl(req.fd, F_SETFL, flags | O_NONBLOCK);
}

wl_err_t wl_spi_open_with_backend(wl_spi_t **out, const wl_spi_config_t *c, int *os_error,
                                  const wl_spi_backend_t *backend) {
  if (os_error) *os_error = 0;
  if (!out) return WL_ERR_INVALID_ARG;
  *out = NULL;
  if (!c || !c->device || !*c->device || c->mode > 3 ||
      (c->bits_per_word && c->bits_per_word != 8) || c->service_budget > 16 ||
      (c->block_size && (c->block_size < WL_SPI_BLOCK_MIN || c->block_size > WL_SPI_BLOCK_MAX)) ||
      !backend || !backend->control) return WL_ERR_INVALID_ARG;
  wl_spi_t *s = calloc(1, sizeof(*s));
  if (!s) return WL_ERR_NO_MEM;
  s->transport.ops = &ops;
  s->backend = *backend;
  s->config = *c;
  if (!s->config.service_budget) s->config.service_budget = 4;
  s->wake_fd = s->drdy_fd = -1;
  s->fd = open(c->device, O_RDWR | O_CLOEXEC);
  uint8_t bits = 8;
  if (s->fd < 0 || control(s, s->fd, SPI_IOC_WR_MODE, &s->config.mode) < 0 ||
      control(s, s->fd, SPI_IOC_WR_BITS_PER_WORD, &bits) < 0 ||
      (c->speed_hz && control(s, s->fd, SPI_IOC_WR_MAX_SPEED_HZ, &s->config.speed_hz) < 0) ||
      (s->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)) < 0 ||
      (c->drdy_chip && request_line(s, c) < 0)) {
    if (os_error) *os_error = errno;
    wl_spi_close(s);
    return WL_ERR_IO;
  }
  *out = s;
  return WL_OK;
}

static int device_control(void *user, int fd, unsigned long request, void *arg) {
  (void)user;
  return ioctl(fd, request, arg);
}

wl_err_t wl_spi_open(wl_spi_t **out, const wl_spi_config_t *c, int *os_error) {
  return wl_spi_open_with_backend(out, c, os_error, &(wl_spi_backend_t){device_control, NULL});
}

wl_transport_t *wl_spi_transport(wl_spi_t *s) { return s ? &s->transport : NULL; }

void wl_spi_close(wl_spi_t *s) {
  if (!s) return;
  if (s->drdy_fd >= 0) close(s->drdy_fd);
  if (s->wake_fd >= 0) close(s->wake_fd);
  if (s->fd >= 0) close(s->fd);
  free(s);
}

wl_spi_stats_t wl_spi_stats(const wl_spi_t *s) { return s ? s->stats : (wl_spi_stats_t){0}; }
