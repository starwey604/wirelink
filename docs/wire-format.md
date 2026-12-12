# 二进制线协议规范

[返回文档总览](README.md) · [传输层移植指南](porting-adapters.md) · 头文件对照：[`wire.h`](../include/wirelink/wire.h) · [`codec.h`](../include/wirelink/codec.h)

Wirelink 1.x 保持本规范定义的线格式稳定。软件包版本不写入帧头；通信双方须选用兼容的消息定义、编码和分帧方式。

**规范帧（Canonical Frame）**面向包边界直接解析；字节流传输（UART/串行总线）只需在规范帧外侧包裹一层轻量化连接器（`COBS+CRC16`、`Length16` 或 `Length16+CRC16`），内层帧头与 Payload 格式完全不变。

---

## 一、全局小端规范帧结构

每个规范帧固定由 **4 字节小端帧头**（`WL_WIRE_NATIVE_HEADER = 4`）和 **Payload**（`0..2048` 字节，`WL_WIRE_MAX_PAYLOAD = 2048`）组成，最大规范帧长度为 **2052 字节**：

```text
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
| magic = 0x57  |     kind      |        route_id (uint16 LE)   |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                Payload (0 .. 2048 bytes)                      |
|     - kind=0: 直接为消息体 (TLV 或 Positional-v1)              |
|     - kind=1/2/3: 先接 RPC 子头 (8B 或 12B)，再接消息体       |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
```

| 字段 | 偏移 | 长度 | 值与约束 |
| --- | --- | --- | --- |
| `magic` | 0 | 1 B | 固定魔数 `WL_WIRE_MAGIC = 0x57`（ASCII `'W'`），不匹配返回 `WL_ERR_BAD_FRAME` |
| `kind` | 1 | 1 B | `0 = WL_WIRE_MSG`（普通单向消息）、`1 = WL_WIRE_RPC_REQ`、`2 = WL_WIRE_RPC_RESP`、`3 = WL_WIRE_RPC_ERR`、`4 = WL_WIRE_SESSION`，越界返回 `WL_ERR_NOT_SUPPORTED` |
| `route_id` | 2 | 2 B | **小端** `uint16_t`，会话帧使用操作码，其他帧使用 `.wl` 消息的 `@id(...)`（必须 `!= 0`，`0` 返回 `WL_ERR_BAD_FRAME`） |

---

### 会话控制帧（`kind = 4`，固定 12 字节）

帧头中的 `route_id` 是操作码。Payload 的前 4 字节为客户端的非零实例号（uint32 LE）；后 4 字节按操作码解释：

| 操作码 | 后 4 字节（小端） |
| --- | --- |
| 1 OPEN、2 PING、3 ACK | 租期（毫秒），范围 1..INT32_MAX。ACK 返回协商后的租期。 |
| 4 CLOSE | 有符号 32 位关闭原因，可为零。 |
| 5 REJECT | 有符号 32 位拒绝状态，不能为零。 |

在 `.wl` 中，`node host { lease_ms = 500; call Read; }` 向对端请求 500 毫秒租期；`node device { lease_ms = 300; serve Read; }` 将租期限制为 300 毫秒，因此 ACK 携带 300。若节点同时声明 `call` 和 `serve`，或两者都没有，需用 `session_role = client;` 或 `session_role = server;` 指明哪一端发送 OPEN。

服务端仅同时接受一个客户端。相同实例的 OPEN 重试、PING 或 RPC 请求会续租；普通消息没有实例号，不能为服务端续租。未启用会话的节点不处理控制帧，原有消息与 RPC 的编码不变。

## 二、RPC 定长小端子头（`kind = 1, 2, 3`）

所有 RPC 元数据字段均为固定长度的 **32 位小端整数**，通过 `wl_wire_get_u32` / `wl_wire_put_u32` 读写；输入缓冲不要求自然对齐：

### 1. 请求与成功响应（`WL_WIRE_RPC_REQ = 1`, `WL_WIRE_RPC_RESP = 2`，8 字节）

```text
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                       session (uint32 LE)                     |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                      operation (uint32 LE)                    |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|              Encoded Request / Response Message Body          |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
```

### 2. 业务拒绝响应（`WL_WIRE_RPC_ERR = 3`，固定 12 字节，无消息体）

```text
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                       session (uint32 LE)                     |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                      operation (uint32 LE)                    |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                       status (int32 LE)                       |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
```

- `session` 与 `operation` 必须均 **非零**（`0` 返回 `WL_ERR_CORRUPT_PAYLOAD`）。
- 当服务端 Handler 返回非零 `int32_t` 业务状态码时，内核发送 `WL_WIRE_RPC_ERR`，Payload 总长严格等于 `WL_WIRE_RPC_HEADER_ERR = 12` 字节，无额外消息体；`status == 0` 视为畸形包。
- 请求方回调通过 `wl_rpc_result_t` 精确区分协议层结果：
  - `WL_RPC_SUCCESS`：收到成功响应（`status == 0`），解码后的响应体有效至回调返回前。
  - `WL_RPC_REJECTED`：收到对端业务拒绝（`result.status` 即对端返回的非零 `int32_t`）。
  - `WL_RPC_TIMED_OUT` / `WL_RPC_CANCELLED` / `WL_RPC_LOCAL_ERROR` / `WL_RPC_CLOSED`：本地超时、取消、I/O 失败或端点关闭（`result.status` 为本地 `wl_err_t`）。

---

## 三、消息体编码：Schema-v1 TLV 与 Positional-v1

消息体编码由共享 C11 运行时 [`src/codec.c`](../src/codec.c) 与 `wlc` 生成的描述符/窄类型特化共同驱动。

### 1. Schema-v1 TLV（默认编码，支持前后向演进）

每个字段以 `tag` 开头：

```text
tag = varint( (field_number << 3) | wire_type )
```

| `wire_type` | 含义 | 适用 `.wl` 类型 | 编码细则 |
| :---: | --- | --- | --- |
| `0` | Varint | `bool`, `uint32`, `uint64`, `int32`, `sint32`, `int64`, `sint64`, `enum` | unsigned 用 LEB128；**所有有符号整数与 `enum` 均先做 ZigZag 映射后再编码 Varint** |
| `1` | 64-bit | `fixed64`, `double` (`float64`) | 固定 **8 字节小端**（`wl_codec_put_le64`） |
| `2` | Length-delimited | `string`, `bytes`, `string<N>`, `bytes<N>`, 嵌套 `message`, `packed` 数组 | 先编码 `varint(byte_len)`，再紧跟原始字节；`string` 解码时强制执行 RFC-3629 UTF-8 校验 |
| `5` | 32-bit | `fixed32`, `float` (`float32`) | 固定 **4 字节小端**（`wl_codec_put_le32`） |

- 不接受非规范冗长 Varint（前导高字节不能全 0，否则返回 `WL_CODEC_ERR_MALFORMED`）。
- 未知 `field_number` 允许按 `wire_type` 安全跳过（`wl_codec_skip`），保证字段演进兼容性。
- 字段默认必选，显式 `required` 含义相同；必选字段不生成 `has_*`。只有 `optional` / `optional packed` 使用存在位。必选字段缺失返回 `WL_CODEC_ERR_MISSING_REQUIRED_FIELD`；重复非 `repeated` 字段返回 `WL_CODEC_ERR_DUPLICATE_FIELD`。

`repeated uint16 faults<8> @id(1);` 表示 0 到 8 个元素。每个元素各写一次字段 Tag 和值，不写总数，也不引入新的 wire type。例如 `[7, 300]` 编码为 `08 07 08 AC 02`，空数组则不写任何字节。对同一组值，有界和无界 `repeated` 的编码完全相同；解码第 9 个元素返回 `WL_CODEC_ERR_CAPACITY`，普通事务解码不提交结果。

`repeated bytes<64> chunks<8>` 中，64 限制每块的字节数，8 限制块数；最坏载荷为 8 倍的「Tag + 长度前缀 + 64 字节」。与之不同，`packed float32 axes[3]` 恰好含 3 个元素，只写一次 Tag。`positional_v1` 不支持有界或无界 `repeated`。

### 2. Positional-v1（可选超紧凑定序编码，仅限普通消息路由）

当 `.wl` 节点设置 `codec = positional_v1`，或普通 `send` / `recv` 路由使用 `@codec(positional_v1)` 时，取消字段 Tag。RPC 不使用此编码：

```text
+------------------------------+------------------------------------------+
| Optional Presence Bitmap     | Present Fields in Declaration Order      |
| ceil(optional_count / 8) B   | (raw encoded values, no field tags)      |
+------------------------------+------------------------------------------+
```

- 存在位图仅按声明中 `optional` / `optional packed` 字段顺序从 Byte 0 的 LSB（bit 0）起排布；末尾未使用的填充 bit 必须为 `0`。
- 没有显式 optional 字段时，`presence_bytes = 0`，无位图开销。`packed` 默认必选；从旧版可选 packed 迁移时应写 `optional packed`。
- 两端需使用一致的字段顺序、类型与 optional 布局。

---

## 四、流式连接器外层分帧

针对无天然包边界的流式物理链路（如 UART / RS-485 / SPI 字节流），在 [`packet_stream.h`](../include/wirelink/packet_stream.h) 中提供三种独立连接器，**所有校验与分帧与内层 `wl_endpoint_t` 完全正交**：

### 1. `framing = cobs_crc16`（COBS + CRC-16/CCITT-FALSE，UART 推荐）

```text
+-------------------------------------------------------+------+
| COBS Encode( Canonical Frame (4..2052 B) || CRC16_BE )| 0x00 |
+-------------------------------------------------------+------+
                                              ^ big-endian 2B
```

- **CRC 算法**：CRC-16/CCITT-FALSE（初值 `0xFFFF`，多项式 `0x1021`，无反转），以**大端 2 字节**附加在规范帧尾后一起进行 COBS 编码，确保线上传输的帧体中绝不出现 `0x00`。
- **帧界恢复**：发生字节丢失或 CRC 错误时，连接器返回 `WL_ERR_BAD_FRAME` / `WL_ERR_COBS_DECODE` / `WL_ERR_CRC`，并自动丢弃至下一个 `0x00` 定界符恢复后续包同步。
- **静态表开销**：`src/crc.c` 采用 16 项 nibble 查表，`.rodata` 仅 **32 字节**（恰好占用单条 32 B I-Cache Line）。
- **缓冲区上界**：TX/RX 物理缓冲至少需 `wl_packet_stream_cobs_crc16_bound(max_canonical_size)` 字节（当 `max = 2052` 时，最大 COBS 编码体含 `0x00` 尾符不超过 `2064` 字节）。

### 2. `framing = length16`（Length16 / NONE，干净硬件总线）

```text
+--------------------+----------------------------------+
| len (uint16 LE)    | Canonical Frame (len bytes)      |
+--------------------+----------------------------------+
```

- 前导 2 字节小端无符号长度 `len`（合法范围 `4 <= len <= maximum_rx_frame_size <= 2052`）。
- 无校验开销；若发生丢字节需由物理总线帧同步机制重启流连接器。
- **缓冲区上界**：`wl_packet_stream_length16_none_bound(size) = size + 2`。

### 3. `framing = length16_crc16`（带长度校验的字节流及定长块）

```text
len (uint16 LE) || Canonical Frame (len bytes) || CRC16 (uint16 BE)
```

`len` 包含 4 字节规范帧头，取值 4..2052。CRC-16/CCITT-FALSE 从长度低字节开始，覆盖两个长度字节和整个规范帧；线上长度为 `len + 4`，最多 2056 字节。

- **字节流**：帧间无填充。CRC 错误返回 `WL_ERR_CRC`，接着处理下一帧；非法的非零长度会跳过其声明的帧体和两字节 CRC。长度为零是坏帧，仅消耗两字节前缀。长度前缀损坏时仍需依靠外部边界重新同步。
- **SPI 片选 / DMA 块或数据报**：每块最多一帧。驱动用 `wl_packet_length16_crc16_decode(data, length, &canonical)` 原地移除前缀，只交付前 `canonical` 字节；CRC 后的填充不参与校验。零长度前缀表示空闲槽，返回 `WL_ERR_NO_DATA`；截断或校验失败时不交付数据。

## 五、USB EP0 厂商控制传输 v1（`usb_ctrl`）

接口描述符为 `bInterfaceClass = 0xFF`、`bInterfaceSubClass = 0x57`、
`bInterfaceProtocol = 0x43`（'C'）、`bAlternateSetting = 0`、`bNumEndpoints = 0`。
复用 EP0，不新增端点或 PMA。每次传输至多一帧，格式为
`0x57 | kind | route_id_le16 | payload`，不拼帧、不分片，也不加流式连接器。
默认整帧 256 字节，即 252 字节 Payload，普通 RPC 请求或成功响应的消息体最多 244 字节。

所有请求的 `wIndex` 低字节是实际的 `bInterfaceNumber`，高字节为零。
`bmRequestType` 为 OUT `0x41` 或 IN `0xC1`（厂商、接口接收者）。

| bRequest | 方向 | wValue | wLength | 结果 |
| --- | --- | --- | --- | --- |
| `0x50 GET_INFO` | IN | 0 | 12 | 返回下表的状态 |
| `0x51 WRITE_FRAME` | OUT | `write_seq` | 4..max_out | 设备 RX 成功入队一帧才递增序号 |
| `0x52 READ_FRAME` | IN | 0 | max_in | 返回一整帧；空闲返回 0 字节 ZLP，不 STALL |
| `0x53 RESET` | OUT | 0 | 0 | 只重置当前 Wirelink 接口的传输状态 |

`GET_INFO` 按字节序列化，不直接传输 C 结构体：

| 字节偏移 | 值 |
| --- | --- |
| 0..3 | ASCII `WLCT` |
| 4 | 协议版本 1 |
| 5 | bit 0 就绪，bit 1 设备 RX 暂不可写；其余位保留为零 |
| 6..7 | `max_out`，主机到设备的整帧上限，LE16 |
| 8..9 | `max_in`，设备到主机的整帧上限，LE16 |
| 10..11 | `next_write_seq`，下一次写入序号，LE16 |

请求码、方向、接收者、接口、长度、序号或帧头无效，以及 RX 已满时，对相应请求返回 STALL，不改变序号。
写入序号按 65536 取模。若写入超时或 STALL，主机先用 `GET_INFO` 核对：序号已加一表示已接收；
序号不变则待可写后重试同一帧；其他值表示失步，结束连接。读操作没有重放机制。

`RESET` 将序号清零，在途发送只报错一次，锁存断链并唤醒 owner。清除旧 RX 之前暂停接收新帧。
不重置整台 USB 设备，也不影响复合设备的 `gs_usb` 接口 0。
