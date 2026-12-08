// SPDX-License-Identifier: Apache-2.0
message Sample @id(10) { uint32 sequence @id(1); }
message Batch @id(11) {
  repeated fixed32 samples<8> @id(1);
}
message Request @id(20) { uint8 value @id(1); }
message Response @id(21) { uint8 value @id(1); }
rpc Echo(Request) -> Response;

node controller {
  session_role = client;
  lease_ms = 300;
  call Echo;
  serve Echo;
  send Batch;
  recv Sample;
}
node peripheral {
  session_role = server;
  lease_ms = 300;
  call Echo;
  serve Echo;
  recv Batch;
  send Sample;
}
