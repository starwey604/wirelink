// SPDX-License-Identifier: Apache-2.0
message Sample @id(255) {
  float32 sequence @id(1);
  float32 reading @id(2);
}
message Batch @id(16383) {
  fixed32 sequence @id(1);
  repeated bool flags<29> @id(2);
}
message Request @id(310) { uint8 value @id(1); }
message Response @id(311) { uint8 value @id(1); }
rpc Echo(Request) -> Response;

node classic {
  codec = positional_v1;
  send Sample;
  recv Sample;
}
node client {
  lease_ms = 300;
  call Echo;
  send Batch;
}
node server {
  lease_ms = 300;
  on_session_close = server_closed;
  serve Echo;
  recv Batch;
}
