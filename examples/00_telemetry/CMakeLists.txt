# SPDX-License-Identifier: Apache-2.0
add_executable(telemetry_publisher publisher.c)
add_executable(telemetry_subscriber subscriber.c)
wirelink_target_schema(telemetry_publisher telemetry.wl NODE arm TRANSPORT udp)
wirelink_target_schema(telemetry_subscriber telemetry.wl NODE dashboard TRANSPORT udp)
target_link_libraries(telemetry_publisher PRIVATE wirelink_tutorial_host)
target_link_libraries(telemetry_subscriber PRIVATE wirelink_tutorial_host)
wl_warnings(telemetry_publisher PRIVATE -Wall -Wextra -Wpedantic -Werror)
wl_warnings(telemetry_subscriber PRIVATE -Wall -Wextra -Wpedantic -Werror)
