// SPDX-License-Identifier: Apache-2.0
version 1;

enum CanFlags @id(7) {
  CAN_FLAG_EXT = 1;
  CAN_FLAG_FD = 2;
  CAN_FLAG_BRS = 4;
  CAN_FLAG_RTR = 8;
}

message CanFrame @id(1) {
  uint32 id @id(1);
  uint32 timestamp_us @id(2);
  uint8 flags @id(3);
  bytes<64> data @id(4);
}
message BusConfig @id(2) {
  uint32 bitrate @id(1);
  uint32 bitrate_data @id(2);
  bool fd @id(3);
  bool loopback @id(4);
}
message BusStatus @id(3) {
  uint32 bitrate @id(1);
  uint32 bitrate_data @id(2);
  bool fd @id(3);
  bool started @id(4);
  uint32 rx_frames @id(5);
  uint32 tx_frames @id(6);
  uint32 rx_dropped @id(7);
  uint8 bus_state @id(8);
}
message Empty @id(4) {}
message FrameBatch @id(5) {
  uint32 sequence @id(1);
  repeated CanFrame frames<8> @id(2);
}
message SendFramesResult @id(6) {
  uint32 sent @id(1);
  uint32 failed @id(2);
}

// Each RPC needs its own route IDs, distinct from ordinary telemetry.
message StatusSnapshot @id(8) { BusStatus status @id(1); }
message SendFramesRequest @id(9) { FrameBatch batch @id(1); }

rpc ConfigureBus(BusConfig) -> BusStatus;
rpc GetStatus(Empty) -> StatusSnapshot;
rpc SendFrames(SendFramesRequest) -> SendFramesResult;

node device {
  handlers = static;
  session_role = server;
  lease_ms = 1000;
  tx_msg_slots = 4;
  msg_policy = overwrite;
  tx_priority = rpc_first;
  on_session_close = on_host_disconnected;
  serve ConfigureBus;
  serve GetStatus;
  serve SendFrames;
  send FrameBatch;
}

node host {
  handlers = static;
  session_role = client;
  lease_ms = 1000;
  call ConfigureBus;
  call GetStatus;
  call SendFrames;
  recv FrameBatch;
}
