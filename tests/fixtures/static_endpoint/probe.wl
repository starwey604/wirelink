// SPDX-License-Identifier: Apache-2.0
version 1;
enum BusMode @id(43) { BUS_IDLE = 0; BUS_ACTIVE = 1; }
message CanFrame @id(44) {
  uint16 bus_id @id(1);
  bytes<2> payload @id(2);
}
message Request @id(40) {
  int32 input @id(1);
  repeated CanFrame frames<2> @id(2);
}
message Response @id(41) {
  int32 output @id(1);
  repeated CanFrame frames<2> @id(2);
}
message Event @id(42) {
  required bytes<9> data @id(1);
  repeated CanFrame frames<2> @id(2);
  repeated uint16 faults<2> @id(3);
  repeated BusMode modes<2> @id(4);
  repeated string<2> tags<2> @id(5);
  repeated bytes<2> chunks<1> @id(6);
}

rpc Execute(Request) -> Response;

node probe {
  handlers = dynamic;
  call Execute;
  serve Execute;
  send Event;
  recv Event;
}
