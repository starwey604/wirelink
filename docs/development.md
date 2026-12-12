# 开发与验证指南

[返回文档总览](README.md) · [线协议规范](wire-format.md) · [传输层移植指南](porting-adapters.md)

---

## 一、仓库目录职责

| 目录 | 定位与职责 | 核心约束 |
| --- | --- | --- |
| [`src/`](../src/) · [`include/wirelink/`](../include/wirelink/) | 纯 ISO C11 核心运行库 | **严禁**引入 OS、驱动、线程、时钟读取与动态内存分配（`-Wall -Wextra -Wpedantic -Werror`） |
| [`adapters/`](../adapters/) | 硬件与传输适配器（`zephyr/`、`udp/`、`usb_ctrl/`、`linux_spi/`、`astrial/`、`astrial_usb/`） | 通过 `wl_transport_t` 绑定节点，用端口或字节 FIFO 提交 I/O |
| [`runtime/`](../runtime/) | 执行期封装：`host/`（C++20 Executor/Session）、`platform/`、`zephyr/`（静态锁存 waiter） | 不得与核心维护第二套并行 RPC 状态机 |
| [`bindings/cpp/`](../bindings/cpp/) | 自持式 C++20 客户端底层支持库 | 配合 `wlc sdk` 生成包使用 |
| [`wlc/`](https://github.com/starwey604/wlc) | 独立 Rust Schema 编译器（词法/语义/Plan/生成引擎与 SDK 打包） | 生成代码引擎位于 `wlc/src/codegen/`；保持输出字节 100% 确定性 |
| [`examples/`](../examples/) | 教学示例与 SDK 演示（`00_telemetry` ~ `07_device_sdk`、`bare_metal_loopback.c`） | 文档锚点源码由 `tests/tutorials/doc_sources.py` 自动校验 |
| [`samples/zephyr/`](../samples/zephyr/) | Zephyr RTOS 平台独立工程示例 | 覆盖 `endpoint_clock`、`composed_services`、`rpc_usability`、`session`、`udp_peer` 等 |
| [`tests/`](../tests/) | 测试矩阵：`core/`、`packet_tools/`、`package/`、`tutorials/`、`zephyr/`、`fixtures/` | `tests/fixtures/wlc/generated/` 保留兼容演化验证基线 |
| [`fuzz/`](../fuzz/) | Clang libFuzzer + ASan/UBSan 模糊测试目标 | 覆盖 `codec_tlv`、`codec_positional`、`generated_codec`、`stream_cobs_crc16` 等 |
| [`benchmarks/`](../benchmarks/) | 静态代码体积测算（`footprint/footprint.py`）与微基准套件 | 构建依赖不污染 core |

---

## 兼容性

- **源码**：从 1.0.0 起遵循 SemVer。`find_package(Wirelink 1.0.0 CONFIG REQUIRED)` 按 `SameMajorVersion` 接受不低于请求版本的 1.x 包。WLC 主版本须与 Wirelink 一致；`wlc inspect` 和生成清单中的 `wirelink_major`、`wirelink_min_minor` 分别指定所需主版本和最低次版本。生成头文件执行相同检查。仅当生成代码用到更新的 API 时才提高最低次版本。
- **二进制**：优先静态嵌入。升级时一并重编应用、生成代码和 SDK；不保证跨次版本直接替换共享库的二进制 ABI 兼容性。
- **通信**：1.x 保持[线协议](wire-format.md)稳定。两端仍需使用相容的 schema、编码与分帧方式。用 `wlc validate new.wl --previous old.wl` 检查 schema 演进。

## 二、常用构建与测试命令

### 1. 默认核心构建与基础测试（无需 WLC 或硬件）

默认启用测试，需 C11、C++20 编译器与 CMake 3.21+；C++20 用于 `packet_port_cpp` 等跨语言 ABI 测试。核心与回环示例保持纯 C11。

```sh
cmake -S . -B build/core -DCMAKE_BUILD_TYPE=Release
cmake --build build/core --parallel
ctest --test-dir build/core --output-on-failure
```

默认构建包含核心库、仓库自带的回环示例和主机测试。找到主版本匹配的 WLC 后，CMake 会加入生成节点的示例和测试，包括 RPC 生命周期与 USB 应用测试。在主机上原生构建时，UDP 教程的发布端、订阅端、客户端与服务端也会出现在命令行和 CLion 的构建目标中。

通过 `add_subdirectory` 集成纯 C 核心时，即使父项目开启了 `BUILD_TESTING`，也不会引入 Wirelink 的测试、测试专用平台库或 C++ 编译器。独立构建纯 C11 核心时，配置 `-DBUILD_TESTING=OFF -DWIRELINK_BUILD_EXAMPLES=OFF`。

### 2. 编译 Rust 编译器 `wlc` 并运行编译器测试

WLC 是独立 Cargo 项目。以下命令在 WLC 仓库根目录执行。用 `wlc --version` 查看编译器版本。CI 使用 stable Rust。

```sh
cargo fmt --check
cargo clippy --all-targets --all-features -- -D warnings
cargo test --locked
cargo build --release --locked
```

### 3. 全量生成教程、Host Owner 与 C++/Python SDK 验证

先构建本地 WLC。CMake 在仓库内的 `wlc/`、同级的 `../wlc/` 中依次检查 `target/release` 与 `target/debug`，最后检查 `PATH`。使用其他位置的编译器时可设置 `WIRELINK_WLC_EXECUTABLE`。

开启 C++ bindings 会一并构建 host runtime、UDP 适配器和 platform，并启用位置无关代码。开启测试时，host runtime 还会构建 owner-pass 测试。

```sh
cmake -S . -B build/all -DCMAKE_BUILD_TYPE=Release \
  -DWIRELINK_BUILD_CPP_BINDINGS=ON
cmake --build build/all --parallel
ctest --test-dir build/all --output-on-failure
```

主机 USB EP0 控制传输用 `WIRELINK_BUILD_USB_CTRL_ADAPTER=ON` 构建，依赖 libusb-1.0；安装后纯 C11 项目即可使用 `Wirelink::usb_ctrl`。

主机串口、USB Bulk 分别用选项 `WIRELINK_BUILD_ASTRIAL_ADAPTER`、`WIRELINK_BUILD_ASTRIAL_USB_ADAPTER` 构建。安装后使用组件名 `serial`、`usb`，目标为 `Wirelink::serial`、`Wirelink::usb`；适配器的头文件路径不变。使用 `wirelink_target_schema(reader device.wl NODE reader TRANSPORT usb_bulk)` 即可将生成协议和 USB 传输链接到已有目标 `reader`。详见 [WLC 与 CMake 集成](../site/src/content/docs/zh-cn/concepts/wlc-and-cmake.mdx)。

安装 Wirelink 后，构建 `examples/06_bindings` 与 `examples/07_device_sdk`，并运行各自的测试。消费端检查见 [tests/package](../tests/package/)。

### 4. libFuzzer + ASan/UBSan（需 Clang）

```sh
cmake -S . -B build/fuzz -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
  -DWIRELINK_BUILD_FUZZERS=ON
cmake --build build/fuzz --parallel
ctest --test-dir build/fuzz --output-on-failure
```

### 5. Zephyr Twister 单元测试与集成仿真

在已初始化的 Zephyr 工作区（设置好 `ZEPHYR_BASE` 与 `ZEPHYR_SDK_INSTALL_DIR`）执行：

```sh
west twister -T tests/zephyr/unit -T tests/zephyr/integration \
  -p unit_testing -p native_sim -p qemu_cortex_m3 -p qemu_riscv32 -p qemu_x86_64
west twister -T samples/zephyr \
  -p native_sim -p qemu_cortex_m3 -p qemu_x86_64
```

当前活跃单元测试与集成套件目录：
- `tests/zephyr/unit/`: `cobs`、`generated_codec`、`static_packet_port`、`static_stream`
- `tests/zephyr/integration/`: `cobs`、`mixed_traffic`、`static_can`、`static_spi`、`static_uart`、`static_udp`、`static_usb_bulk`、`static_usb_cdc`、`static_usb_ctrl`、`udp_socket_contract`、`waiter`

### 6. 静态代码体积测算（`-Os`）

```sh
python3 benchmarks/footprint/footprint.py --no-digests --json build/footprint.json
```

Cortex-M4 静态 RAM 对照：用 `wlc compile tests/fixtures/static_endpoint/session.wl --node lease_server --out-dir build/lease` 生成默认节点，再加 `--tx-reply-slots 1` 生成单槽版本。以 Zephyr SDK 1.0.1 的 GCC 14.3.0、`-mcpu=cortex-m4 -mthumb -Os` 编译声明全局 `lease_server_node_t` 的 C 文件，用 `arm-zephyr-eabi-nm -S -t d` 读取符号大小。默认三槽为 **452 B**，单槽为 **400 B**，均含租约状态、两个 RX 槽和各自的元数据。两者都不分配出站调用记录。回复步长为 20 B，每条 TX 记录为 6 B。

更新布局后请用配套 WLC 重新生成节点和 SDK，并重新编译所有使用方。按 `-ffunction-sections -fdata-sections` 编译并以 `--gc-sections` 链接时，无会话节点可裁去租约状态机。检查 map 时，直接编解码仍可能使用变长整数和未知字段跳过函数；这些函数不依赖通用描述符编解码器。

---

## 三、按修改模块定位源代码与对应测试

| 修改目标 | 主要源码 | 必跑验收项 |
| --- | --- | --- |
| 内核状态机 / 队列 / 超时取消 | [`src/endpoint.c`](../src/endpoint.c)、[`endpoint.h`](../include/wirelink/endpoint.h) | `ctest --test-dir build/core`、`tests/zephyr/unit/static_packet_port`、`tests/zephyr/integration/mixed_traffic` |
| 规范帧头 / RPC 子头 | [`wire.h`](../include/wirelink/wire.h)、`wlc/src/codegen/wire.rs` | `cargo test`、`build/fuzz`、`tests/zephyr/unit/generated_codec` |
| TLV / Positional 编解码运行时 | [`src/codec.c`](../src/codec.c)、[`codec.h`](../include/wirelink/codec.h) | `tests/zephyr/unit/generated_codec`、`cargo test`、`build/fuzz` |
| `cobs_crc16` / `length16` / `length16_crc16` 流连接器 | [`src/cobs_crc16_stream.c`](../src/cobs_crc16_stream.c)、[`src/length16_none_stream.c`](../src/length16_none_stream.c)、[`src/length16_crc16_stream.c`](../src/length16_crc16_stream.c)、[`src/crc.c`](../src/crc.c) | `tests/zephyr/unit/{cobs,static_stream}`、`tests/core/packet_tool.c`、`build/fuzz` |
| `wlc` 代码生成引擎与单结构体 API | `wlc/src/codegen/` | `cargo test`、`cargo clippy`、用配套 WLC 构建并运行默认示例与生成节点测试 |
| 文档与示例片段同步 | `README*.md`、`docs/*.md`、`wlc/README.md`、`examples/` 锚点 | `python3 tests/tutorials/doc_sources.py` |


## 四、生成代码与文档的验收边界

当前生成入口是单个 `.wl`，节点选择通过 CLI `--node` / `--all-nodes` 或 CMake `NODE` / `ALL_NODES`。有多个节点时不能依赖默认选择。生成输出为单对 `.h/.c` 与 manifest；安装消费工程应只链接实际需要的节点，验证默认链接选项下不产生未实现的其他角色静态钩子。

默认必选字段直接生成值。旧可选字段显式写 `optional`，旧可选数组写 `optional packed`。修改 schema 后同时检查生成布局、初始化、业务回调、测试和 SDK。同步驱动验证 TX 忙后通过 `tx_ready` 恢复、保留 `consumed` 之外的流接收尾部，以及停 RX 后关闭半帧并推进到 quiescent。异步驱动还需验证物理租约完成与停止。

文档代码锚点直接取自可运行示例：

```sh
python3 tests/tutorials/doc_sources.py
ctest --test-dir build/core -R wirelink_tutorial_doc_sources --output-on-failure
```

体积报告应同时列出节点、端口、RX、stream、FIFO 与 TX 存储；缓冲移到结构体内部不等于减少总 RAM。本机 x86-64 双向 demo 的 native 节点为 816 B，length16 节点为 968 B，COBS 节点加示例 FIFO 为 1,084 B。对象统计中的进程级自动实例号另占 `.bss` 4 B；不要把对象总和或 `sizeof(node)` 当作最终固件资源。
