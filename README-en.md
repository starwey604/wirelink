# Wirelink

[简体中文](README.md) · [Documentation](docs/README-en.md) · [Compiler reference](https://github.com/starwey604/wlc/blob/main/README-en.md)

Wirelink is an allocation-free ISO C11 communication library for embedded MCUs and host tools over UART, USB bulk or EP0 control, UDP, or SPI. One `.wl` file declares messages, RPCs, and node roles; WLC generates one C header/source pair. Nodes embed their ports and RX storage and default to static handlers. Fields are required by default; only explicit `optional` fields carry presence flags.

Wirelink and WLC **1.0.0** use SemVer. Generated C requires Wirelink 1.x, minimum 1.0.0. See [source and wire compatibility](docs/README-en.md#compatibility).

## Three steps

1. Declare messages, `rpc MoveJoint(MoveJointRequest) -> MoveJointResponse;`, and node roles such as `node controller { call MoveJoint; }` / `node arm { serve MoveJoint; }` in one file. See [arm_control.wl](examples/01_rpc/arm_control.wl).
2. Generate the role you deploy:

   ```sh
   wlc compile examples/01_rpc/arm_control.wl --node arm --out-dir build/arm
   # Use --all-nodes for a process hosting both roles.
   wlc sdk examples/01_rpc/arm_control.wl --node controller --name arm_control --out-dir build/sdk
   ```

   No nodes means codec-only output. One node is selected automatically; multiple nodes require `--node` or `--all-nodes` for C generation. To attach the schema to an existing CMake target, use `wirelink_target_schema(app arm_control.wl NODE arm)`.
3. Implement `arm_on_move_joint()` and the whole-frame synchronous `arm_tx_write()` hook, call `arm_bind_sync(&arm, arm_tx_write)`, deliver packets through `wl_node_rx_packet(&arm.node, bytes, length)`, and advance `wl_node_step(&arm.node, now)`. See the [two-process UDP example](examples/01_rpc/). Notify `wl_node_tx_ready(&arm.node)` after a busy sink becomes writable. Use `arm_bind` for asynchronous DMA or zero-copy drivers.

Simple RPC calls start their timeout at the next owner step. The `_ex` form accepts explicit time, timeout, callback context, and an optional cancellation handle. Stop the external RX producer before closing a synchronously bound node. Retry `wl_node_close` until `wl_node_quiescent` is true before reusing storage.

### USB without spare endpoints

For configuration and low-rate RPCs, add `--transport usb_ctrl` to the `wlc sdk` command instead of using the default UDP transport. Zephyr exposes a zero-endpoint `FF/57/43` interface on EP0, even in a composite device, with no additional PMA. Install libusb-1.0 and build Wirelink with `WIRELINK_BUILD_USB_CTRL_ADAPTER=ON` for the C11 host. Use `TRANSPORT usb_ctrl` in CMake or enable `WIRELINK_BUILD_CPP_BINDINGS=ON` as well for the [generated SDK](https://github.com/starwey604/wlc/blob/main/docs/sdk.md).

## Local build without WLC or hardware

```sh
cmake -S . -B build/core -DCMAKE_BUILD_TYPE=Release
cmake --build build/core --parallel
ctest --test-dir build/core --output-on-failure
./build/core/examples/wirelink_bare_metal_loopback
```

This default build needs C11 and C++20 compilers plus CMake 3.21+. C++20 is used by the C/C++ packet-port ABI tests; the core and checked-in loopback demo remain pure C11. Detailed engineering documentation is in Simplified Chinese: [wire format](docs/wire-format.md), [transport adapters](docs/porting-adapters.md), and [development/testing](docs/development.md).

## Static footprint

On x86-64 (GCC 16.2.1, `-Os`), `python3 benchmarks/footprint/footprint.py --no-digests` reports 28,395 B of `.text`, 1,765 B of `.rodata`, 136 B of `.data` and 4 B of `.bss` across all 14 core objects **before** linker garbage collection.

| Bidirectional demo | RAM including the embedded port and buffers |
| --- | ---: |
| `native` | 816 B |
| `length16` | 968 B |
| `cobs_crc16` with FIFO (968 B node + 116 B FIFO) | 1,084 B |

See the [footprint methodology](benchmarks/footprint/README.md) for the storage breakdown and linked-image measurements.

On Cortex-M4 the static `lease_server` in [session.wl](tests/fixtures/static_endpoint/session.wl) uses **452 B** with no outgoing call records. For serialized requests, `tx_reply_slots = 1;` (default 3) reduces this to **400 B**. The next request waits until the previous reply drains. Override with `--tx-reply-slots 1` or CMake `TX_REPLY_SLOTS 1`.

[Apache-2.0 License](LICENSE)
