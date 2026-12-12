# Release notes

## 1.0.0

- **Compatibility.** Wirelink and WLC 1.0.0 use SemVer instead of separate
  code generation contract and binding API versions. CMake uses
  `SameMajorVersion`. Generated C checks `WIRELINK_VERSION_MAJOR` for equality
  and `WIRELINK_VERSION_MINOR` against the required minimum, matching
  `wlc inspect` and the manifest. The [1.x policy](docs/README-en.md#compatibility)
  covers source compatibility for static embedding, not a drop-in shared ABI.
  Regenerate pre-1.0 nodes and SDKs and rebuild consumers. Use
  `wirelink_wlc_generate` for both codecs and nodes.

- **Firmware footprint.** Size endpoint metadata by role and RX metadata by
  slot count. Serialized servers can set `tx_reply_slots = 1;` instead of the
  default 3. Separate session operations let `--gc-sections` discard lease
  handling on stateless nodes. CRC-16 now uses a 32-byte nibble table.
  The storage layout changed; the wire format and bind APIs did not.

- **USB EP0 vendor control.** Use [`usb_ctrl`](docs/porting-adapters.md) for
  low-rate RPCs. The pure C11 host uses libusb-1.0 or injected
  `wl_usb_ctrl_io_t` callbacks. Zephyr exposes a zero-endpoint `FF/57/43`
  interface on standalone or composite devices, using no additional packet
  memory (0 B PMA). Generate a client with `wlc sdk --transport usb_ctrl`.
- **Link loss.** Session nodes release a request waiting for a reply slot
  and purge stale queued RX frames, even while waiting for OPEN.

- Host `Executor::execute` and callable `Session::run` borrow synchronous work
  until it returns. Cross-thread sends and RPC admission share the bounded
  FIFO with `post()` without allocating command or cancellation storage.

- CMake uses `wlc inspect` to resolve imports and framing libraries at configure
  time. Use a matching compiler with this subcommand. Generated C, headers and
  provenance manifests are written only at build time.

- The host UDP adapter now builds and links as C11 against system sockets.
  C-only projects can load `Wirelink::udp` without C++, Threads or standalone
  Asio. After a peer change, the adapter checks each datagram's source so a
  late packet from the previous peer cannot be delivered as the new peer's.
  The public `<wirelink/udp.h>` API and ABI are unchanged.

- Build the host serial and USB bulk adapters against Astrial 0.1.0
  (CMake 3.22 or newer). Serial-only builds no longer probe or link libusb.

- Add the FRDM-MCXN947 USB-to-FDCAN debugger sample. Configure
  FlexCAN, send batches and stream timestamped capture over vendor bulk or
  CDC-ACM using the generated host SDK. Closing the session stops capture.

- C++ host sessions support serial and USB bulk through the optional
  `Wirelink::cpp_serial` and `Wirelink::cpp_usb` components. Use `Session::run`
  for owner-thread sends; endpoint close hooks wake receivers on disconnect.

- Zephyr UDP servers can use `learn-peer` to accept one session client at a time
  and release its address on teardown. Interface-down events wake the owner and
  close the session. Explicit peers, including those set by `wl_zephyr_udp_set_peer`,
  stay pinned.
- Add Zephyr `wirelink,usb-cdc` for COBS/CRC16 over standalone or composite
  CDC-ACM. DTR deassertion and USB link loss terminate the session and fail a
  stalled write. TX completes at CDC FIFO acceptance; `require-dtr` optionally
  gates writes on host readiness.

- Add fixed-block full-duplex SPI for Zephyr controllers and peripherals and
  Linux `spidev` controllers. Both ends use `length16_crc16` with optional
  DRDY signaling or controller polling. The installed `Wirelink::spi`
  component works in C-only projects.

- Add the Zephyr `wirelink,can` single-frame adapter. Classic CAN carries up
  to 8 native payload bytes and CAN FD up to 63. Extended IDs address multiple
  peers on one controller; route filters and bus-off notifications integrate
  with the generated node and lease-session lifecycle.

- Schema-v1 supports bounded repeated fields such as `repeated CanFrame frames<16>`.
  Generated C stores the count and elements inline; each active element uses the
  existing repeated-field wire encoding. Nodes and host SDKs accept these fields
  when each element has a finite encoded bound. Schemas using bounded repeated arrays need the updated codec runtime.

- Add `length16_crc16` framing for streams and padded DMA/SPI blocks. Generated
  nodes provide sorted RX route/kind filters to transports at attach time.
- Ordinary TX messages can use 1, 2 or 4 slots, replace the oldest unsent
  message, and yield to queued RPCs. The defaults remain one slot, backpressure
  and FIFO. WLC and CMake can constrain post-header payload size and route IDs
  at generation time. Rebuild consumers against the extended structs.

- Session-enabled C++ clients wait for a negotiated lease in `Session::connect`
  and attempt a graceful disconnect on close. Set `connect_timeout_ms` to bound
  the handshake, or pass `TransportOptions` to attach a non-UDP transport.
  Stateless nodes still open immediately. A learned UDP session peer is
  released on teardown; explicit peers stay pinned. USB disconnects and bus
  resets notify the owner without waiting for lease expiry.

- Add `wirelink_target_schema()` in `cmake/WirelinkWlc.cmake` to generate
  schemas, configure framing defaults (`cobs_crc16`, 512-byte align), and link
  host transports cleanly for both standalone CMake and Zephyr builds.
- Rename public host transport CMake targets and install components from
  `Wirelink::astrial` / `Wirelink::astrial_usb` to `Wirelink::serial` /
  `Wirelink::usb`, and rename `examples/astrial_typed_serial.cpp` to
  `examples/typed_serial.cpp`.
- Add Zephyr Devicetree bindings (`wirelink,uart`, `wirelink,usb-bulk`,
  `wirelink,udp`) with automatic Kconfig mode/driver selection, umbrella header
  `<wirelink/zephyr.h>` (`WL_ZEPHYR_TRANSPORT_DT_DEFINE`, `wl_zephyr_transport_dt`),
  and `wl_zephyr_node_run()`. Make Devicetree the single source of truth for USB
  bulk device descriptors and auto-enable/auto-recover.
- Zephyr IRQ UART now pipelines TX at FIFO acceptance and batches long RX
  frames by default. Set `wait_for_tx_idle` for physical drain or
  `disable_rx_batching` for per-read wakes. IRQ and DMA transports accept
  an optional 8N1 baud rate. DMA treats a zero TX timeout as unlimited.
- Use `wl_zephyr_node_poll` and `wl_zephyr_node_close` for the Zephyr owner
  loop. USB bulk now wakes the node directly and rearms a previously full RX
  ring in the step that frees space. Enable `WIRELINK_ZEPHYR_USB_BULK_DEVICE`
  for a standalone device; composite devices can register the class themselves.
- Nodes can supply aligned RX slots via `rx_unit_size`. CMake forwards
  `FRAMING`, `RX_SLOTS` and `RX_UNIT_ALIGN` to compilers supporting these
  options.
- Astrial USB reuses compatible node storage or allocates aligned RX slots.
  Astrial serial owns a 4096-byte FIFO by default and pipelines writes unless
  a physical drain callback is supplied.
- On Zephyr, the platform environment defaults on when a CSPRNG is available.
  If the application needs to enable hardware entropy, set `CONFIG_CSPRNG_NEEDED=y`.
  ESP32 builds now place core hot paths in IRAM by default.
- `PacketUsbAdapter` now polls USB on the owner thread by default for both
  stateless and session nodes. With `host::Executor` or `wirelink::Session`,
  set `PacketUsbConfig::external_wake` or supply a `wake` callback so
  cross-thread commands can interrupt an idle wait.
- Wirelink core and Zephyr USB Bulk optimize hot paths (unaligned ARM bulk byte
  copy fast-path `wl_codec_copy_bytes()`, relaxed single-writer stats, and
  reduced redundant checks in `wl_endpoint_step`/`wl_packet_port`).

## Pre-1.0 development

- Astrial USB terminates host writes on exact USB packet boundaries with a
  zero-length packet. Zephyr USB Bulk queues the next OUT read before waking
  the owner; owner service still arms the first read and resumes paused reads.

- UDP connects its socket for explicit peers and stateless peer learning.
  Peers may start late or restart on the same port. The transport discards queued
  datagrams from the old peer after a switch; new foreign datagrams filtered by
  the OS no longer increment `wl_udp_stats_t.rejected`.
  The data socket requests a 512 KiB receive buffer for short bursts when the
  system default is smaller.

- `Wirelink::udp` waits with one `poll()`/`WSAPoll()` over the socket and a
  loopback wake socket, and readiness no longer queries `FIONREAD`. An idle
  owner wait now costs one system call instead of an Asio timer/reactor cycle.

- Drive a C node with `wl_node_poll(&node, clock, max_wait_ms)`. It waits for
  work and steps once using the current time. Pass zero to step immediately.

- CMake discovers compatible WLC and standalone Asio for the default examples.
  Generated core tests run with `BUILD_TESTING` even when examples are disabled.
  C++ bindings and packet tools select their required components automatically.
  Use `WIRELINK_BUILD_BENCHMARKS` for optional benchmarks and
  `WIRELINK_BUILD_HOST_RUNTIME` with `BUILD_TESTING` for the owner-pass test.

- Regenerate nodes and SDKs with matching WLC. Bind drivers with
  `<node>_bind`, bind whole-frame writers with `<node>_bind_sync`, and pass
  `&instance.node` to the shared `wl_node_*` API. Earlier generated layouts and
  symbols require migration.
- Open UDP sockets with `wl_udp_open` from `<wirelink/udp.h>` and link
  `Wirelink::udp`. Node binding supplies both datagram size limits.
- Keep node and driver storage alive until `wl_node_close` confirms quiescence,
  including asynchronous stop, pending callbacks and physical DMA leases.
- Split UDP send and receive limits and run the three introductory demos as separate UDP peers.

- Rename the C core and CMake target to endpoint, expose the wire helpers in
  `wirelink/wire.h`, and rename the Wirelink Zephyr adapters.
- Replace release pairing and wheel qualification with build, test, and SDK
  smoke workflows.

## 0.14.0

- Replace binding profiles with single-file RPC and node declarations, explicit
  multi-node selection, and one generated C source/header pair.
- Make fields required by default and remove required-field presence members;
  retain presence only for optional fields and optional packed arrays.
- Generate static handlers and embedded packet/stream I/O by default, with
  explicit dynamic handlers and external asynchronous ports when needed.
- Size node TX/RX storage by role; expose consumed-byte and TX-ready backpressure
  contracts, deferred simple-call timeouts and explicit-time extended RPC calls.
- Qualify embeddable C/C++ packet-port layouts.
  Regenerate all SDKs and migrate installed, host and Zephyr consumers.

## 0.13.0

- Freeze the compiler source pair in `.github/release-pair.json`; add release
  rehearsals, complete SDK inventory/provenance checks and promotion of the
  original tested bundles after the matching compiler is published.

- Export C11 and repair MSVC atomics propagation for mixed C/C++ and installed consumers;
  regenerate codecs with portable descriptor definitions and ZigZag masks.
- Wait for observable UDP receipt in adapter tests, normalize footprint paths
  on Windows, and separate benchmark Python 3.11+ tooling from SDK Python 3.10
  runtime coverage.

- Allocation-free C11 endpoint kernel with static typed routing.
- Four concurrent outbound RPC calls, four reply snapshots and one ordinary
  message snapshot, scheduled through a nine-entry admission queue.
- Owner-supplied monotonic time, bounded work budgets and one terminal callback
  per admitted call.
- Packet ports with two RX units, token-validated completion and distinct
  source-consumed and physically-drained TX boundaries.
- Profile-v2 generation with WLC 0.13.
- Native/NONE, COBS/CRC16 and length16/NONE connectors; packet adapters for
  desktop and Zephyr integration.
- C++ and Python UDP SDKs with owned results and deterministic shutdown.

See the [porting guide](docs/porting-adapters.md) for execution and
ownership, and [development checks](docs/development.md) for validation.
