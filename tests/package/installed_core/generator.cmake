# SPDX-License-Identifier: Apache-2.0
get_filename_component(fixture "${CMAKE_CURRENT_SOURCE_DIR}/../../fixtures/static_endpoint" ABSOLUTE)
add_library(probe_api INTERFACE)
wirelink_target_schema(probe_api "${fixture}/probe.wl" TRANSPORT loopback PROTOCOL_TARGET probe_native)
consumer(installed_c native.c probe_api)
consumer(installed_cpp generated.cpp probe_api)
consumer(installed_cobs cobs.c)
if(TARGET Wirelink::serial)
  wirelink_target_schema(installed_cobs SCHEMA "${fixture}/probe.wl" TRANSPORT serial)
else()
  wirelink_target_schema(installed_cobs SCHEMA "${fixture}/probe.wl" FRAMING cobs_crc16)
endif()
if(WIRELINK_CONSUMER_HOST)
  consumer(installed_session "${CMAKE_CURRENT_SOURCE_DIR}/../../../bindings/cpp/tests/session.cpp"
    probe_native Wirelink::cpp_host Wirelink::udp)
  set_tests_properties(installed_session PROPERTIES TIMEOUT 30)
endif()
# Keyword escaping is shared with WLC; no CMake-side copy of identifier rules.
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/switch.wl" "version 1; message Empty @id(1) {}\n")
wirelink_wlc_generate(TARGET keyword_codec SCHEMA "${CMAKE_CURRENT_BINARY_DIR}/switch.wl")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/keyword.c"
  "#include \"switch_.h\"\nint main(void) { empty_t value; empty_clear(&value); return 0; }\n")
consumer(installed_keyword "${CMAKE_CURRENT_BINARY_DIR}/keyword.c" keyword_codec)
find_package(Python3 COMPONENTS Interpreter REQUIRED)
add_test(NAME generator_diagnostics COMMAND ${Python3_EXECUTABLE}
  "${CMAKE_CURRENT_SOURCE_DIR}/check_diagnostics.py" --cmake "${CMAKE_COMMAND}"
  --prefix "${CMAKE_PREFIX_PATH}" --wlc "${WIRELINK_WLC_EXECUTABLE}")
# Compile/link with the consumer defaults: no function-section/GC requirement.
consumer(installed_client_only client_only.c)
if(TARGET Wirelink::usb)
  wirelink_target_schema(installed_client_only roles.wl NODE client TRANSPORT usb_bulk)
  target_compile_definitions(installed_client_only PRIVATE EXPECT_USB_RX_UNIT=512)
else()
  wirelink_target_schema(installed_client_only roles.wl NODE client)
endif()
consumer(installed_all_nodes all_nodes.c)
wirelink_target_schema(installed_all_nodes roles.wl ALL_NODES RX_SLOTS 4 RX_UNIT_ALIGN 64 TX_REPLY_SLOTS 1)
