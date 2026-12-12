# SPDX-License-Identifier: Apache-2.0
include("${CMAKE_CURRENT_LIST_DIR}/../cmake/WirelinkWlc.cmake")
zephyr_library_named(wirelink)
set(_wl ${ZEPHYR_CURRENT_MODULE_DIR})
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${_wl}/zephyr/uart_modes.py)
zephyr_include_directories(${_wl}/include ${_wl}/runtime/zephyr/include
  ${_wl}/adapters/zephyr/uart_dma/include ${_wl}/adapters/zephyr/uart_irq/include
  ${_wl}/adapters/zephyr/uart_poll/include ${_wl}/adapters/zephyr/usb_bulk/include
  ${_wl}/adapters/zephyr/usb_ctrl/include
  ${_wl}/adapters/zephyr/udp/include ${_wl}/adapters/zephyr/can/include
  ${_wl}/adapters/zephyr/spi/include ${_wl}/adapters/zephyr/usb_cdc/include)
if(CONFIG_WIRELINK)
  if(CONFIG_DCACHE OR CONFIG_UDC_DRIVER_HIGH_SPEED_SUPPORT_ENABLED)
    if(CONFIG_DCACHE AND CONFIG_DCACHE_LINE_SIZE GREATER 32)
      zephyr_compile_definitions(WL_NODE_BUFFER_ALIGN=${CONFIG_DCACHE_LINE_SIZE}U)
    else()
      zephyr_compile_definitions(WL_NODE_BUFFER_ALIGN=32U)
    endif()
  endif()
  set(_core ${_wl}/src/node.c ${_wl}/src/endpoint.c ${_wl}/src/packet_port.c ${_wl}/src/types.c ${_wl}/src/codec.c)
  zephyr_library_sources(${_core})
  zephyr_library_compile_options(-std=c11)
  if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    set_property(SOURCE ${_core} APPEND PROPERTY COMPILE_OPTIONS -Wall -Wextra -Wpedantic)
  endif()
endif()
zephyr_library_sources_ifdef(CONFIG_WIRELINK_PACKET_LOOPBACK ${_wl}/src/packet_loopback.c)
zephyr_library_sources_ifdef(CONFIG_WIRELINK_PACKET_STREAM ${_wl}/src/packet_stream.c)
zephyr_library_sources_ifdef(CONFIG_WIRELINK_STREAM_COBS_CRC16 ${_wl}/src/cobs_crc16_stream.c)
zephyr_library_sources_ifdef(CONFIG_WIRELINK_STREAM_LENGTH16_CRC16 ${_wl}/src/length16_crc16_stream.c)
zephyr_library_sources_ifdef(CONFIG_WIRELINK_STREAM_LENGTH16_NONE ${_wl}/src/length16_none_stream.c)
zephyr_library_sources_ifdef(CONFIG_WIRELINK_FRAMING_PRIMITIVES ${_wl}/src/cobs.c ${_wl}/src/crc.c)
zephyr_library_sources_ifdef(CONFIG_WIRELINK_BYTE_FIFO ${_wl}/src/byte_fifo.c)
zephyr_library_sources_ifdef(CONFIG_WIRELINK_BYTE_FIFO_COBS ${_wl}/src/byte_fifo_cobs.c)
zephyr_library_sources_ifdef(CONFIG_WIRELINK_PLATFORM ${_wl}/runtime/zephyr/src/environment.c)
zephyr_library_sources_ifdef(CONFIG_WIRELINK_ZEPHYR_WAIT ${_wl}/runtime/zephyr/src/wait.c ${_wl}/runtime/zephyr/src/timeout.c)
if(CONFIG_WIRELINK_ZEPHYR_UART_DMA OR CONFIG_WIRELINK_ZEPHYR_UART_IRQ OR CONFIG_WIRELINK_ZEPHYR_USB_CDC)
  zephyr_library_sources(${_wl}/runtime/zephyr/src/uart_callbacks.c)
endif()
zephyr_library_sources_ifdef(CONFIG_WIRELINK_ZEPHYR_UART_DMA ${_wl}/adapters/zephyr/uart_dma/src/uart_dma.c)
zephyr_library_sources_ifdef(CONFIG_WIRELINK_ZEPHYR_UART_IRQ ${_wl}/adapters/zephyr/uart_irq/src/uart_irq.c)
zephyr_library_sources_ifdef(CONFIG_WIRELINK_ZEPHYR_UART_POLL_EXPERIMENTAL ${_wl}/adapters/zephyr/uart_poll/src/uart_poll.c)
zephyr_library_sources_ifdef(CONFIG_WIRELINK_ZEPHYR_USB_CDC ${_wl}/adapters/zephyr/usb_cdc/src/usb_cdc.c)
zephyr_library_sources_ifdef(CONFIG_WIRELINK_ZEPHYR_USB_CDC_DEVICE ${_wl}/adapters/zephyr/usb_cdc/src/usb_cdc_device.c)
zephyr_library_sources_ifdef(CONFIG_WIRELINK_ZEPHYR_USB_CTRL
  ${_wl}/adapters/zephyr/usb_ctrl/src/usb_ctrl.c ${_wl}/adapters/zephyr/usb_ctrl/src/protocol.c)
zephyr_library_sources_ifdef(CONFIG_WIRELINK_ZEPHYR_USB_CTRL_DEVICE ${_wl}/adapters/zephyr/usb_ctrl/src/usb_ctrl_device.c)
zephyr_library_sources_ifdef(CONFIG_WIRELINK_ZEPHYR_USB_BULK ${_wl}/adapters/zephyr/usb_bulk/src/usb_bulk.c)
zephyr_library_sources_ifdef(CONFIG_WIRELINK_ZEPHYR_USB_BULK_DEVICE ${_wl}/adapters/zephyr/usb_bulk/src/usb_bulk_device.c)
zephyr_library_sources_ifdef(CONFIG_WIRELINK_ZEPHYR_SPI ${_wl}/adapters/zephyr/spi/src/spi.c)
zephyr_library_sources_ifdef(CONFIG_WIRELINK_ZEPHYR_CAN ${_wl}/adapters/zephyr/can/src/can.c)
zephyr_library_sources_ifdef(CONFIG_WIRELINK_ZEPHYR_UDP
  ${_wl}/adapters/zephyr/udp/src/udp.c ${_wl}/adapters/zephyr/udp/src/udp_socket.c)
# Preserve the existing platform IRQ callback mapping, without moving kernel,
# framing, codecs or owner execution into IRAM.
if(CONFIG_WIRELINK_ZEPHYR_UART_IRQ AND CONFIG_SOC_FAMILY_ESPRESSIF_ESP32)
  set_property(SOURCE ${_wl}/adapters/zephyr/uart_irq/src/uart_irq.c APPEND PROPERTY
    COMPILE_OPTIONS -include ${_wl}/adapters/zephyr/uart_irq/platform/esp32_attributes.h)
endif()
if(CONFIG_WIRELINK_ZEPHYR_HOT_IRAM AND CONFIG_SOC_FAMILY_ESPRESSIF_ESP32 AND DEFINED _core)
  set_property(SOURCE ${_core} APPEND PROPERTY
    COMPILE_OPTIONS -include ${_wl}/zephyr/platform/esp32_hot_attributes.h)
endif()
