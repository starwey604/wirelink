# Minimal Zephyr Device (`hello_device`)

Demonstrates Wirelink's zero-boilerplate Zephyr integration using `device.wl`,
`wirelink_target_schema(app device.wl NODE device)`, `WL_ZEPHYR_TRANSPORT_DT_DEFINE`,
and `wl_zephyr_node_run`.

Switching between UART DMA and native USB Bulk changes only the Devicetree
overlay (`wl_link`), with no C or manual Kconfig driver changes:

```sh
# UART (DMA inferred from &uart1 dmas; cobs_crc16 framing inferred by CMake)
west build -b esp32s3_devkitc/esp32s3/procpu samples/zephyr/hello_device

# USB Bulk (512-byte RX alignment inferred by CMake)
west build -b esp32s3_devkitc/esp32s3/procpu samples/zephyr/hello_device \
  -- -DDTC_OVERLAY_FILE=usb.overlay
```
