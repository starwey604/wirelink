// SPDX-License-Identifier: ISC
message Pulse @id(1) { uint32 sequence @id(1); }
node serial_echo { framing = cobs_crc16; send Pulse; recv Pulse; }
