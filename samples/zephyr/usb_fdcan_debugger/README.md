<!-- SPDX-License-Identifier: Apache-2.0 -->
# USB-to-FDCAN debugger

Use the FRDM-MCXN947 as a USB probe for Classic CAN and CAN FD. Start with
controller loopback: one host can send and capture its own frames without a
second CAN node. The bus stays stopped until the host calls `ConfigureBus`.

## Build and flash

From this directory in a Zephyr west workspace, with the manifest-matched NXP
HAL and a current `wlc` on PATH, choose one firmware image:

```sh
# USB vendor bulk (default)
west build -b frdm_mcxn947/mcxn947/cpu0 -d build/bulk .
west flash -d build/bulk

# USB CDC-ACM instead
west build -b frdm_mcxn947/mcxn947/cpu0 -d build/cdc . -- -DDTC_OVERLAY_FILE=cdc.overlay
west flash -d build/cdc
```

Flash via the debug probe. Connect the host SDK to the **target high-speed USB
port** (USB1), not the probe's console. FlexCAN0 uses P1_10 (TX) and P1_11 (RX).
For an external bus, use a CAN FD transceiver, proper bus termination, matching
bitrates and an acknowledging peer. `SendFrames` waits for each transmission:
the 10 ms timeout covers mailbox acquisition, not the time to receive a CAN ACK.

## Generate a host SDK

Each command emits both a C++20 client and a Python package. Use the transport
matching the flashed image; bulk uses native packets, CDC uses COBS/CRC16.

```sh
wlc sdk fdcan_debugger.wl --node host --transport usb_bulk --out-dir sdk/bulk --name fdcan_debugger
wlc sdk fdcan_debugger.wl --node host --transport serial --out-dir sdk/cdc --name fdcan_debugger
```

Follow the generated SDK's README to build against an installed Wirelink prefix
with C++ bindings and the matching transport component. Install the resulting
Python wheel in your environment. Both SDKs use the same package name; install
only the one matching your firmware.

## Send one frame and read it back

```python
import asyncio
from fdcan_debugger_sdk import AsyncClient, CanFlags, CanFrame, FrameBatch, UsbBulk

async def main():
    async with AsyncClient.connect(UsbBulk()) as client:
        await client.configure_bus(bitrate=500_000, bitrate_data=2_000_000,
                                   fd=True, loopback=True)
        frame = CanFrame(id=0x123, timestamp_us=0,
                         flags=CanFlags.CAN_FLAG_FD | CanFlags.CAN_FLAG_BRS,
                         data=bytes(range(27)))
        result = await client.send_frames(batch=FrameBatch(sequence=0, frames=(frame,)))
        if result.sent != 1:
            raise RuntimeError(f"CAN send failed: {result}")
        async for batch in client.iter_frame_batch():
            for rx in batch.frames:
                print(batch.sequence, rx.timestamp_us, hex(rx.id), rx.data.hex(" "))
            break

asyncio.run(main())
```

Expect 27 payload bytes followed by five zeros: CAN FD rounds up to a 32-byte
wire length. For CDC, import `Serial` instead of `UsbBulk` and connect with
`Serial(port=...)` using the target CDC port. To stream external traffic, set
`loopback=False` and keep iterating instead of breaking after one batch.

## Reading capture under load

The ISR queues up to 32 frames. The owner drains at most eight per batch; the
generated maximum encoded `FrameBatch` is **670 bytes** (limit: 2048). Four TX
message slots retain recent telemetry by replacing the oldest unsent batch;
RPC traffic goes first. Sequence gaps show lost batches. Read
`(await client.get_status()).status.rx_dropped` for **CAN RX queue overruns**,
not overwritten batches. Frame counters and batch sequence persist across
sessions; timestamps are microseconds since boot modulo 2³², at millisecond
resolution.

The schema uses two small envelopes because WLC requires distinct route IDs:
`GetStatus` returns `StatusSnapshot.status`; `SendFrames` takes
`SendFramesRequest.batch`. Session close or lease expiry removes the filters,
stops FlexCAN and discards queued captures. A new host must configure the bus.

## Test without hardware

```sh
west twister -T . -p native_sim -p native_sim/native/64 --inline-logs
```

The ZTest connects both generated nodes over packet loopback and drives
Zephyr's CAN loopback controller through the same RPC handlers as the firmware.
