// SPDX-License-Identifier: Apache-2.0
message Sample @id(10) { uint32 sequence @id(1); }
message Request @id(20) { uint8 value @id(1); }
message Response @id(21) { uint8 value @id(1); }
rpc Echo(Request) -> Response;

node client {
  session_role = client;
  lease_ms = 1000;
  call Echo;
  recv Sample;
}
node server {
  session_role = server;
  lease_ms = 1000;
  on_session_close = server_closed;
  serve Echo;
  send Sample;
}
