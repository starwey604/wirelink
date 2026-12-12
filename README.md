# Wirelink

[English](README-en.md) · [工程文档](docs/README.md) · [WLC 编译器手册](https://github.com/starwey604/wlc) · [在线交互式文档](https://docs.silkenkite.ink/wirelink/)

面向嵌入式 MCU（裸机 / RTOS / Zephyr）与上位机的 **纯 ISO C11、零堆分配（0 `malloc`）** 通信中间件。

只需写一份 `.wl` 协议文件定义消息（`message`）、远程调用（`rpc`）与通信两端角色（`node`），即可自动生成一对干净的 `.h/.c` 下位机固件节点代码，以及带完整类型提示的 **Python / C++20 上位机客户端 SDK**。

- **单线程 `step(now)` 驱动**：主循环推进 C11 端点。出站 RPC 的超时使用调用方传入的单调毫秒时间，中断（ISR）与 DMA 操作传输边界。
- **双向 RPC 与单向 Telemetry 协同**：同一份协议同时支持一问一答的双向 RPC（`call` / `serve`，自动管理会话、超时、取消与业务拒绝码）与高频单向遥测/事件推送（`send` / `recv`）。
- **按角色精确裁剪的固定静态内存**：默认节点内嵌端口与定长收发缓冲（最多 4 路并发出站 RPC、3 个待发回复、1 个普通消息快照槽）。未声明的方向不分配对应的缓冲和元数据；槽位暂满时显式返回 `WL_ERR_WOULD_BLOCK`。
- **正交的线缆分帧**：一行 `framing = cobs_crc16;` 即可在 UART 串口字节流上自动完成 `0x00` 断包与 CRC-16/CCITT-FALSE 校验；UDP 等自带包边界通道使用默认的 `framing = native;`。

---

## 三步打通你的第一个上下位机通信

Wirelink 与 WLC **1.0.0** 遵循 SemVer。生成的 C 代码要求 Wirelink 1.x，最低为 1.0.0。详见[兼容性说明](docs/development.md#兼容性)。

### 第一步：在一份 `.wl` 中定义消息、RPC 与两端角色

查看 [`examples/01_rpc/arm_control.wl`](examples/01_rpc/arm_control.wl)：

<!-- [docs:calculator_schema] -->
```wl
message MoveJointRequest @id(20) {
  uint8 joint_id @id(1);
  int32 target_cdeg @id(2);
}
message MoveJointResponse @id(21) { int32 applied_cdeg @id(1); }
rpc MoveJoint(MoveJointRequest) -> MoveJointResponse;
node controller { call MoveJoint; }
node arm { serve MoveJoint; }
```
<!-- [/docs:calculator_schema] -->

节点默认采用 `handlers = static; framing = native; codec = schema_v1; timeout_ms = 500;`，节点内置端口和缓冲区。同步驱动向 `<node>_bind_sync` 传发送函数，异步驱动通过 `<node>_bind` 接线。

### 第二步：用 `wlc` 生成下位机 C11 节点与上位机 SDK

```sh
# 1. 从 Wirelink 根目录构建同级的 WLC 仓库（若检出到子目录，改用 wlc）
WLC_DIR=../wlc
cargo build --release --locked --manifest-path "$WLC_DIR/Cargo.toml"
export PATH="$PWD/$WLC_DIR/target/release:$PATH"

# 2. 为下位机 MCU 固件生成服务端 C11 代码（--node arm）
wlc compile examples/01_rpc/arm_control.wl \
  --node arm --out-dir build/arm

# 3. 为上位机生成 Python / C++20 客户端 SDK（--node controller）
wlc sdk examples/01_rpc/arm_control.wl \
  --node controller --name arm_control --out-dir build/arm-sdk
```

*(提示：若想在同一个 C 进程内同时运行 `controller` 和 `arm` 做本地回环测试，将 `--node arm` 替换为 `--all-nodes` 即可；在 CMake 工程中可直接使用 `wirelink_target_schema(app arm_control.wl NODE arm)` 或 `ALL_NODES` 自动管理生成与依赖追踪。)*

SDK 默认使用 UDP。若复合 USB 设备没有空余端点，可在 `wlc sdk` 命令中加 `--transport usb_ctrl`，通过 EP0 发送低频 RPC。Zephyr 的 `FF/57/43` 接口不占额外端点或 PMA。纯 C11 主机启用 `WIRELINK_BUILD_USB_CTRL_ADAPTER=ON` 并安装 libusb-1.0；构建 SDK 时还需启用 `WIRELINK_BUILD_CPP_BINDINGS=ON`。详见 [USB EP0 接入指南](docs/porting-adapters.md#usb-ep0在复合设备上增加控制通道)。

### 第三步：在下位机实现业务函数，从上位机或 C 客户端调用

下位机服务端直接实现生成头文件中声明的 `arm_on_move_joint` 函数（返回 `0` 发送响应结构体，返回非零 `int32_t` 发送 16 字节紧凑业务拒绝帧）：

<!-- [docs:calculator_server] -->
```c
int32_t arm_on_move_joint(arm_node_t *self,
                          const move_joint_request_t *request,
                          move_joint_response_t *response) {
  (void)self;
  if (request->joint_id >= 6U ||
      request->target_cdeg < -18000 || request->target_cdeg > 18000)
    return 1;
  response->applied_cdeg = request->target_cdeg;
  return 0;
}
```
<!-- [/docs:calculator_server] -->

当服务端运行起来后（完整双端联调见 [UDP 双端示例](examples/05_zephyr_udp/) 与 [SDK 打包示例](examples/06_bindings/)），上位机 Python 客户端即可像调用本地函数一样调用机械臂，并直接将下位机的限位拒绝码捕获为 `RejectedError` 异常：

```python
with Client.connect(Udp(peer=('127.0.0.1', port))) as client:
    saved = client.move_joint(joint_id=0, target_cdeg=4500)
    assert saved.applied_cdeg == 4500
    try:
        client.move_joint(joint_id=0, target_cdeg=25000)
    except RejectedError as error:
        assert error.status == 1
```

如果调用方也是 C11 节点（如 [`examples/01_rpc/client_async.c`](examples/01_rpc/client_async.c)），客户端无需阻塞等待，可连续并发发起最多 4 个在途 RPC 请求（请求结构体在返回 `WL_OK` 前已编码快照进节点内部，局部变量可立即销毁）：

<!-- [docs:calculator_async_rpc] -->
```c
wl_err_t arm_async_example(controller_node_t *controller) {
  /* Four accepted calls coexist; request values are copied during admission. */
  for (uint8_t joint = 0; joint < 4; ++joint) {
    const wl_err_t error = controller_call_move_joint(
        controller,
        &(move_joint_request_t){.joint_id = joint, .target_cdeg = 4500},
        done);
    if (error != WL_OK) return error;
  }
  return WL_OK;
}
```
<!-- [/docs:calculator_async_rpc] -->

主循环调用 `wl_node_step(&node.node, now)` 处理解包、回调、超时和发送。只接收消息或提供 RPC 服务的节点可以传 `0`。

---

## 附：30 秒免安装 WLC 验证本地 C 工具链

仓库已附带一份预生成的 C11 节点代码（[`examples/endpoint/generated/`](examples/endpoint/generated/)）。只要有 CMake 3.21+ 与 C11/C++20 编译器，即可直接编译并运行双端内存回环测试：

```sh
cmake -S . -B build/core -DCMAKE_BUILD_TYPE=Release
cmake --build build/core --parallel
ctest --test-dir build/core --output-on-failure
./build/core/examples/wirelink_bare_metal_loopback
```

终端输出：

```text
6 bidirectional RPC completions, 2 telemetry messages; both endpoints quiescent
```

---

## 实测静态体积：完整通信装配账本

使用 `python3 benchmarks/footprint/footprint.py --no-digests` 测量（x86-64，GCC 16.2.1，`-Os`）：
- **核心库代码体积**：`src/*.c` 全部 14 个目标文件未裁剪总和为 `.text = 28,395 B`、`.rodata = 1,765 B`、`.data = 136 B`、`.bss = 4 B`（实际链接固件开启 `--gc-sections` 后会自动剔除未使用的流分帧器与辅助模块）。
- **完整双向节点装配总 RAM**：节点已内嵌端口、双 RX 接收槽及所选分帧器。下表包含这些成员和串口示例额外的 FIFO：

| 完整通信装配方案 | 实测总 RAM | 包含的静态组件 |
| :--- | ---: | :--- |
| `native` 分帧装配 | **816 B** | native 节点，含端口与双 RX 接收槽 |
| `length16` 分帧装配 | **968 B** | length16 节点，含流连接器与收发缓冲 |
| `cobs_crc16` 串口装配 | **1,084 B** | COBS 节点（968 B）与 FIFO 对象及暂存（116 B） |

在 Cortex-M4 上，静态单 RPC 服务端（`tests/fixtures/static_endpoint/session.wl` 的 `lease_server`，启用租约）占 **452 B**，不分配出站调用记录。串行请求或半双工链路可用 `tx_reply_slots = 1;`（默认 3，也可用 `--tx-reply-slots 1` 或 CMake `TX_REPLY_SLOTS 1`），降至 **400 B**。上一回复发送完毕后才处理下一请求。复现命令与统计口径见 [Footprint 测量指南](benchmarks/footprint/README-cn.md)。

---

## 渐进式教程与专题文档导航

- **[核心心智模型](site/src/content/docs/zh-cn/overview/mental-model.mdx)**：`Node`、4 种角色（`send`/`recv` 与 `call`/`serve`）以及 `Transport ← Node` 运行时模型。
- **[实践教程（01 ~ 05 篇）](site/src/content/docs/zh-cn/learn/)**：
  1. [01 单向遥测（Publish / Subscribe）](site/src/content/docs/zh-cn/learn/01-publish-subscribe.mdx)
  2. [02 请求与响应（Request / Response RPC）](site/src/content/docs/zh-cn/learn/02-request-response.mdx)
  3. [03 复杂数据类型与模块拆分](site/src/content/docs/zh-cn/learn/03-data-and-composition.mdx)
  4. [04 并发调用、取消与长任务](site/src/content/docs/zh-cn/learn/04-concurrency-and-patterns.mdx)
  5. [05 跨语言上位机：Python 与 C++20 SDK](site/src/content/docs/zh-cn/learn/05-transports-and-host-sdk.mdx)
- **[WLC 语言、CLI 与生成 API 手册](https://github.com/starwey604/wlc)**：`.wl` 类型系统、`node` 配置、生成的 C11 函数签名与 CMake 集成。
- **[驱动移植指南（UART / USB / UDP / SPI）](docs/porting-adapters.md)**：同步整帧发送与异步零拷贝 DMA 租约。
- **[二进制线协议规范](docs/wire-format.md)**：4B 帧头、8/12B RPC 子头、TLV / Positional-v1 与 COBS+CRC16 字节图解。
- **[开发与验证指南](docs/development.md)**：目录职责、测试矩阵、Zephyr Twister、libFuzzer 与体积验收命令。
- **[可编译教学示例 (`examples/`)](examples/)** · **[Zephyr 工程示例 (`samples/zephyr/`)](samples/zephyr/)** · **[基准测试 (`benchmarks/`)](benchmarks/)**

[Apache-2.0 许可证](LICENSE)
