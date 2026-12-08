# CDC IRQ capability probe

This build-only nRF52840 DK sample checks why the physical UART IRQ adapter
returns `WL_ERR_NOT_SUPPORTED` for Zephyr’s CDC-ACM UART: the driver exposes
FIFO acceptance but no `irq_tx_complete` operation. The probe does not enumerate USB.

For a working CDC serial transport, use [`wirelink,usb-cdc`](../../../docs/porting-adapters.md).
That adapter completes TX at FIFO acceptance and handles DTR and USB link loss.
Its [integration suite](../../../tests/zephyr/integration/static_usb_cdc/) exercises
session traffic and the standalone device on a virtual USB controller. For native
vendor bulk packets instead of serial framing, use [the USB bulk sample](../usb_bulk/).
