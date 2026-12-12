# 接入同步与异步物理链路

[文档总览](README.md) · [节点与生成 API](https://github.com/starwey604/wlc) · [packet_port.h](../include/wirelink/packet_port.h) · [packet_stream.h](../include/wirelink/packet_stream.h)

Wirelink 核心不读取时钟，也不运行线程、ISR、DMA 或 socket。节点内置端口、默认双 RX 槽和所选流连接器。同步发送使用 `<node>_bind_sync` 绑定整帧写函数。异步驱动使用 `<node>_bind` 绑定提交和唤醒回调，USB Bulk 可指定满足硬件步长要求的外部 RX 槽。

## 一、同步整帧收发

以下用 [遥测示例](../examples/00_telemetry/) 的 `arm` 和 `dashboard` 演示进程内回环。先生成两个节点：

```sh
wlc compile examples/00_telemetry/telemetry.wl --all-nodes --out-dir build/telemetry
```

### 初始化与 native 接收

```c
#include "telemetry.h"
static arm_node_t arm;
static dashboard_node_t dashboard;

static wl_err_t arm_tx_write(arm_node_t *self, const uint8_t *data, size_t length) {
  (void)self;
  return wl_node_rx_packet(&dashboard.node, data, length);
}
```

调用 `arm_bind_sync(&arm, arm_tx_write)` 和 `dashboard_bind_sync(&dashboard)` 并检查返回值。提交 `arm_send_joint_state()` 后，owner 分别调用 `wl_node_step(&arm.node, now)` 和 `wl_node_step(&dashboard.node, now)`。应用实现 `dashboard_on_joint_state()` 接收业务值。实际驱动把完整包交给 `wl_node_rx_packet()`，返回成功表示完整包已复制到节点 RX 槽，回调随后由 owner 执行。

默认初始化通过进程级 `wl_packet_instance_next()` 分配非零、不会回绕的实例号，分配失败会传递给调用者。它保证本进程内自动分配之间唯一。链路可能残留重启前旧包时，用 `arm_bind_sync_instance(&arm, id, arm_tx_write)` 接入应用的持久会话身份策略，并避免显式 ID 与自动 ID 冲突。

### TX 是整帧事务，忙后必须通知恢复

owner 步进时调用初始化中传入的 `tx_write(self, bytes, length)`：

- 返回 `WL_OK`：已在返回前同步消费并完成整帧物理发送，之后不再保留此指针。
- 返回 `WL_ERR_WOULD_BLOCK` 或 `WL_ERR_BUSY`：没有接受任何字节。待硬件或对端 RX 槽恢复可用后，调用 `wl_node_tx_ready(&self->node)`，让 owner 重试。
- 其他错误：发送失败，按节点错误/调用完成路径报告。

如果物理设备需要部分写入或异步持有指针，使用 `<node>_bind` 绑定驱动，由驱动管理物理租约。

回环中的可写条件是对端 RX 有空槽：owner 消费完接收包后通知发送端 `tx_ready()`。单次普通消息提交成功不等于槽位已可复用；后续提交背压时保留业务值，待步进/恢复事件后再试。

### 流接收必须保留 consumed 之外的尾部

在节点中选择 `cobs_crc16`、`length16` 或 `length16_crc16` 分帧后，用以下入口喂入字节流：

```c
size_t consumed = 0;
wl_err_t error = wl_node_rx_feed(&sensor.node, bytes, length, &consumed);
```

这里假定节点名为 `sensor`。返回值 `error` 是 `wl_err_t` 状态，`consumed` 输出已消费字节数。无论返回成功、背压还是坏帧，都按 `consumed` 推进输入；只重试 `bytes + consumed` 之后的尾部。RX 暂满时等待 owner 释放槽位再继续，不能丢尾部、重复喂入前缀或原地忙循环。`rx_feed` 的生产者必须串行；若 ISR 无法保留尾部，先通过 SPSC 字节 FIFO 交给 owner，再由 owner 喂入。字节确实丢失时应走所用连接器的断流/重同步路径，不能当作成功接收。

### 关闭顺序

1. 停止并确认 RX 生产者不再调用 `rx_packet()` / `rx_feed()`。
2. owner 调用 `wl_node_close(&self->node, now)`。流式节点会撤销尚未完成的半帧 RX claim。
3. 遇到 `WL_ERR_BUSY` 或 `WL_ERR_WOULD_BLOCK` 时重新采时并重试关闭，直到 `wl_node_quiescent(&self->node)` 为真，再释放或重新初始化节点存储。

## 二、绑定异步驱动与物理租约

应用先准备驱动，再调用生成的 `<node>_bind`。绑定期间，节点通过 `attach` 向驱动提供已初始化的端口、流和收发上限。驱动可用 `info->rx_routes` 配置硬件接收过滤器：表按 `route_id` 升序排列，同一 ID 的帧种类合并为 `kind_mask`（第 N 位对应 kind N）。`rx_route_count == 0` 时没有可用表，旧生成代码仍可绑定。动态处理器节点在绑定时追加回调表与用户指针。下段来自 [裸机回环](../examples/bare_metal_loopback.c)。

<!-- [docs:loopback_setup] -->
```c
wl_transport_t *link = wl_packet_loopback_transport(&transport, side);
demo_handlers_t handlers = {.on_execute = execute, .on_event = received};
require(demo_bind_instance(&endpoints[side], 1001U + side, link, &handlers, NULL) == WL_OK);
```
<!-- [/docs:loopback_setup] -->

`instance` 为零时自动分配实例号。节点的 `rx_slots` 可设为 2（默认）、4 或 8。每个 RX 槽另有一条长度和序号记录，驱动覆盖接收缓冲时仍由节点持有。内置 RX 槽的默认大小为 `<N>_RX_WIRE_MAX + 1U`，多出的字节用于识别超长报文。USB Bulk 等硬件需要特定步长或对齐时，可通过驱动的 `configure_rx` 回调同时填写 `rx_storage`、`rx_storage_size` 和 `rx_unit_size`。每槽至少为 `<N>_RX_WIRE_MAX + 1U`，总容量至少为 `rx_slots * rx_unit_size`。

串行请求或半双工服务端可用 `tx_reply_slots = 1;`（默认 3；CMake 为 `TX_REPLY_SLOTS 1`）。没有可用回复槽时，节点保留请求，待槽位释放后才调用处理函数。异步驱动须报告 `DRAINED`，仅报告 `CONSUMED` 不会释放回复槽。没有 `serve` 路由时不分配回复池。

### 异步 TX：submit 与 completion

owner 调用 transport 的 `submit` 回调。驱动返回值决定是否持有传入的数据指针和 token：

| 返回值 | 接受状态 | 后续义务 |
| --- | --- | --- |
| `WL_PACKET_SENT` | 返回前已消费整帧，物理发送也已完成 | 无 completion |
| `WL_PACKET_STARTED` | 已接受，DMA/设备仍持有稳定指针 | 携带原 token 发布最终 completion |
| `WL_PACKET_BUSY` | 未接受任何字节 | 资源恢复时 `wl_packet_activity(port)` 唤醒 owner |
| `WL_PACKET_FAILED` | 未接受，确定发送失败 | 无 completion；相关请求报告本地 I/O 错误 |

异步驱动用 `wl_packet_tx_publish(port, token, flags)` 发布状态：

- `WL_PACKET_CONSUMED`：外设已不再读取源缓冲，但物理总线可能仍忙。
- `WL_PACKET_DRAINED`：物理发送完成，隐含 `CONSUMED`，允许释放租约。
- `WL_PACKET_TX_ERROR`：传输失败，隐含 `CONSUMED | DRAINED`。

业务 RPC 超时或取消不会使仍在 DMA 使用中的缓冲提前失效。节点与驱动存储必须保留到实际租约归还。

### RX：完整包或单生产者字节 FIFO

完整包驱动可直接使用 `wl_packet_rx_push(port, bytes, length)` 复制一包，并检查返回值。真正零拷贝时先 `wl_packet_rx_claim()`，把 `claim.span.data` 交给 DMA，完成后 `wl_packet_rx_commit()`；失败时 `wl_packet_rx_abort()`。RX 队列满时，由硬件流控或应用丢包策略处理，不能覆盖已提交的槽。

UART 等流式链路使用节点内的 `wl_packet_stream_t`，可按需增加 `wl_byte_fifo_t` 隔离 ISR 与 owner。参考 [Zephyr UART 适配器](../adapters/zephyr/)：

- 初始化按节点的 TX 和 RX 规范帧上界配置连接器，并分配 `<N>_TX_WIRE_MAX` 大小的 TX 存储。
- ISR 使用 `wl_byte_fifo_reserve()` / `commit()`；FIFO 满导致字节丢失时调用 `wl_byte_fifo_note_gap()`。
- owner 用 `wl_byte_fifo_to_cobs()` 排入 stream；直接调用 stream `feed()` 时也必须处理 `consumed` 尾部。

### 单 owner 与安全关闭

所有节点调用、发送、步进、取消、关闭及业务回调都在同一 owner 中顺序运行。ISR / I/O 线程只能使用传输层允许的单生产者/原子入口：RX claim/commit/abort/push、FIFO reserve/commit/note_gap、TX publish 与 activity 通知；不能运行内核。

异步驱动按以下顺序关闭：

1. owner 调用 `wl_node_close(&self->node, now)` 停止新提交并请求驱动停机。
2. 若返回 `WL_ERR_WOULD_BLOCK`，驱动仍在停机；若返回 `WL_ERR_BUSY`，节点仍在排空。保持缓冲有效，待进展后用最新时间重试关闭。
3. 硬件错误传给调用方处理。关闭返回 `WL_OK` 后，驱动已停止，半帧 RX、物理租约与终态回调均已清理，可以释放或重用存储。

### Zephyr UDP：固定对端或动态监听

`wirelink,udp` 的固定对端需要成对设置 `peer-addr` 和非零 `peer-port`。需要接收地址未知的主机时，省略这两项并设置 `learn-peer;`。会话服务端只接受合法 OPEN 建立绑定；连接前的 PING 和 RPC 请求收到 `WL_ERR_NOT_CONNECTED`，竞争客户端的 OPEN 收到 `WL_ERR_BUSY`。拒绝包按当前分帧发给请求源。无会话节点从首个合法帧学习对端。

`NET_EVENT_IF_DOWN` 会唤醒 owner：绑定具体 IP 时仅响应所属接口，通配地址响应所有接口。启用 `CONFIG_NET_MGMT_EVENT` 时，活动会话无须等租约超时，下一步即以 `WL_SESSION_CLOSE_LINK_LOST` 结束。服务端释放学到的对端并清空旧 RX 包。owner 可在绑定后调用 `wl_zephyr_udp_set_peer(&adapter, &peer)` 固定目的 IPv4 地址和端口；固定对端会保留。

### USB EP0：在复合设备上增加控制通道

当其他功能已经用完端点时，选用 [`usb_ctrl` v1](wire-format.md#五usb-ep0-厂商控制传输-v1usb_ctrl)。
它复用 EP0，不占额外端点或 PMA，适合配置和低频 RPC。主机需安装 libusb-1.0，构建时启用
`WIRELINK_BUILD_USB_CTRL_ADAPTER=ON`，C11 工程即可使用：

```cmake
find_package(Wirelink 1 CONFIG REQUIRED COMPONENTS usb_ctrl)
wirelink_target_schema(controller device.wl NODE controller TRANSPORT usb_ctrl)
```

这会链接 `Wirelink::usb_ctrl`，选择 `native` 和默认 `MAX_PAYLOAD 252`，不按 Bulk 的 512 字节对齐。
主机用 `wl_usb_ctrl_config_t cfg = {.interface_number = -1};` 自动发现。
`vid`、`pid` 为零时不限；多台设备可用 `serial_number` 筛选，多个接口可指定接口号。
`wl_usb_ctrl_open(&adapter, &cfg)` 只认当前配置中唯一的 FF/57/43 零端点接口，
只申请该接口，不解绑内核驱动、不改配置。它验证版本及两个方向的 MTU，再发接口 RESET。
把 `wl_usb_ctrl_transport(adapter)` 传给节点绑定函数，节点关闭且静默后调用 `wl_usb_ctrl_close(adapter)`。
通过 `cfg.io` 注入 `wl_usb_ctrl_io_t` 时，适配器复制回调表；调用方须保持 `user` 有效直到最后一次同步 I/O 返回并调用可选的 `close`。

主机 owner 依据 `wl_node_readiness` 调度 `wl_node_step`。写后立即尝试读取，每轮最多读四帧，
RX 满时停止读取。空读间隔从 1、2、4、8 毫秒递增至 `idle_poll_ms`（默认 16 毫秒）。
`transfer_timeout_ms` 默认 100 毫秒。断开后关闭节点并重新打开适配器。
启用 C++ 绑定后可用 `Wirelink::cpp_usb_ctrl` 和 `wirelink::connect_usb_ctrl`；
`wlc sdk --transport usb_ctrl` 生成的 Python 客户端使用 `UsbCtrl()`。

Zephyr 在设备树中声明 `compatible = "wirelink,usb-ctrl"`，由
`WL_ZEPHYR_TRANSPORT_DT_DEFINE` 和 `wl_zephyr_transport_dt` 绑定一个节点。
`max-frame-size` 为 16..512，默认 256；两端生成的最大帧都须适配设备，修改时同步设置
`MAX_PAYLOAD` 为整帧上限减四。独立设备可设置 `udc`、`vid`、`pid`、
`manufacturer`、`product`、`max-power`（单位 2 mA），设 `no-auto-enable;` 时由应用调用
`wl_zephyr_usb_ctrl_device_enable()` 和 `wl_zephyr_usb_ctrl_device_disable()`。
复合设备设 `composite-device;`，由应用向自己的 USBD 配置注册
`WL_ZEPHYR_USB_CTRL_CLASS_NAME`（`wirelink_ctrl_0`）；适配器不启停全局 USB。

带数据的 OUT 在 SETUP 只校验，不占槽；DATA 校验实际长度后只入队一次。零长度 RESET 仅有 SETUP。
发送端保留帧指针及令牌，直到 READ 将数据复制到 USBD 的 `net_buf` 才发布 DRAINED；
分配失败保留租约。空读返回有效的空缓冲。短于请求且恰为最大包长整数倍的帧，由 USBD 补一个 ZLP。
禁用、挂起或 RESET 使在途租约报错并唤醒 owner；重新启用或恢复后仍需 owner 完成清理。
会话节点在处理断链时先释放等待回复槽的请求，再丢弃 RX 队列快照，即使尚在等待 OPEN 也一样。

### Zephyr USB CDC-ACM：把 DTR 与会话生命周期相连

在 USB 控制器下声明专用的 `zephyr,cdc-acm-uart` 子节点，用 `wirelink,usb-cdc` 的 `uart` 指向它。使用 `WL_ZEPHYR_TRANSPORT_DT_DEFINE` 和普通节点绑定即可启动独立 USBD 设备；CMake 自动选用 `cobs_crc16`。整帧写入 CDC FIFO 即可释放发送缓冲，不需要 `irq_tx_complete`，也不代表主机已收到。设置 `require-dtr;` 后，DTR 未拉高时提交立即返回 `WL_PACKET_FAILED`。

主机撤销 DTR 或发生 USB 复位、拔线、挂起时，适配器唤醒 owner，活动会话以 `WL_SESSION_CLOSE_LINK_LOST` 结束。卡住的发送以 `WL_PACKET_TX_ERROR` 完成，owner 回收这笔发送时会收到 `WL_ERR_IO`。使用 `wl_zephyr_node_run` 的常驻服务端应在 `on_error` 中处理这次断线并返回 `true` 继续监听。未拼完的 COBS 帧不会延续到下一条连接。

独立设备自动转发 USBD 事件。复合设备设置 `composite-device;`，由应用注册 CDC 类：把对应 UART 的 `USBD_MSG_CDC_ACM_CONTROL_LINE_STATE` 交给 `wl_zephyr_usb_cdc_notify_line_state`，把 `USBD_MSG_RESET`、`USBD_MSG_SUSPEND`、`USBD_MSG_VBUS_REMOVED` 交给 `wl_zephyr_usb_cdc_notify_link_loss`。若没有 DTR 事件，设非零 `dtr-poll-ms` 指定 owner 采样间隔（毫秒）；默认不轮询。回收适配器存储前须停止应用侧通知。

### Zephyr CAN：一个 native 包对应一帧

在 overlay 中用 `wirelink,can` 指向控制器，应用仍然用
`WL_ZEPHYR_TRANSPORT_DT_DEFINE(link, DT_NODELABEL(wl_link))` 定义 transport，
再调用 `<node>_bind(&self, wl_zephyr_transport_dt(link))`。启用 `CONFIG_CAN=y`；
使用 FD 时还要启用 `CONFIG_CAN_FD_MODE=y`。

```dts
/ {
  wl_link: wirelink-can {
    compatible = "wirelink,can";
    can = <&flexcan0>;
    id-mode = "ext";
    local-id = <1>;
    peer-id = <2>;
    fd;
    brs;
    shared-bus;
  };
};
```

这个例子连接节点 1 与节点 2；对端交换两个地址。多个节点共用一个控制器时，
每个对端使用独立的 transport 并设 `shared-bus`，由应用统一配置、启动和停止控制器。
独占时可省略该属性；适配器按需设置 FD 模式及非零的 `bitrate` / `bitrate-data`
（bit/s），且只停止由自己启动的控制器。Zephyr 没有读取当前位时序的通用接口：
若设置速率后启动失败，已写入的速率会保留。需要保留应用原有时序时，两项速率均留零。

| 地址模式 | 仲裁 ID（高位在左） | 路由 ID |
| --- | --- | --- |
| `std`（默认，点对点） | 优先级 3 位 · 路由 8 位 | 1–255 |
| `ext` | 优先级 3 位 · 路由 14 位 · 目的 6 位 · 源 6 位 | 1–16383 |

优先级 0–4 依次为 SESSION、RPC 请求、RPC 响应、RPC 错误、普通消息。
`wl_zephyr_can_id_encode` / `wl_zephyr_can_id_decode` 可用于抓包诊断。
CAN 数据区不含 4 字节 Wirelink 包头。Classic 最多传 8 字节；FD 也原样传 0–8 字节，
9–63 字节则在数据区首字节记录实际长度，尾部补零到合法 DLC。例如，8 字节会话帧
无需前缀；12 字节 RPC 错误占用 16 字节数据区。没有分片。可在 WLC 生成时用
`--max-payload` 和 `--max-route-id` 检查协议是否适合链路；绑定时也会检查收发上界。

接收端优先为每个订阅的路由与种类安装精确过滤器。超过 16 项、硬件槽不足、
没有路由表或使用 `force-fallback-filter` 时，改用单个过滤器（扩展模式仍匹配源/目的地址）。
RX 槽已满则丢弃新帧并增加 `rx_drops`。Bus-off 或控制器停止会唤醒 owner；
下次 step 以 `WL_SESSION_CLOSE_LINK_LOST` 结束活动会话。关闭和复用遵循上述异步租约规则。

### SPI：两端先约定同一个块长

Zephyr 和 Linux 使用同一种全双工格式：每次 CS 有效期间，MOSI 和 MISO **各传恰好 `block-size` 字节**。每个方向独立携带一帧或一个空块。前两个字节是小端 native 帧长，随后是 native 帧和大端 CRC16；CRC 覆盖长度和帧，剩余字节补零。全零块表示空闲，CRC 错误只丢弃当前方向的这一帧。

两端均选择 `FRAMING length16_crc16`。块长取 8–2056 字节，至少容纳**两个节点**的 RX/TX wire 上界。C 配置中零表示取本节点两个上界的较大值，不会与对端协商。缓存对齐只影响本地缓冲容量，不改变总线上的字节数。

#### Zephyr：用 DRDY 通知控制器提供时钟

启用 `CONFIG_SPI=y`，把链路声明在 SPI 总线下面；再用 `WL_ZEPHYR_TRANSPORT_DT_DEFINE(link, DT_NODELABEL(wl_link))` 和 `<node>_bind(&self, wl_zephyr_transport_dt(link))` 绑定。

```dts
&spi0 {
  wl_link: wirelink@0 {
    compatible = "wirelink,spi";
    reg = <0>;
    spi-max-frequency = <10000000>;
    block-size = <128>;
    drdy-gpios = <&gpio0 3 GPIO_ACTIVE_HIGH>;
  };
};
```

默认角色为控制器。外设端设置 `role = "peripheral";`，启用 `CONFIG_SPI_PERIPHERAL=y` 和 `CONFIG_SPI_ASYNC=y`，使用支持在完成回调中重新启动异步传输的驱动。DRDY 是外设输出、控制器输入；双方使用相同的有效极性。外设始终预备好一个块：有待发帧时先拉起 DRDY，让控制器移出已预备的空块；外设随后撤销 DRDY，装入数据并重新启动传输后再拉起。控制器每次交换后查看电平，在 RX 有空位时继续读取。每次 service 默认最多交换 4 次，可用 `service-budget`（1–16）和 `inter-frame-delay-us` 调整。

不接 DRDY 时，DT 默认每 1 ms 轮询；接 DRDY 时默认不轮询。显式 `poll-ms = <0>;` 或 C 配置 `poll_ms = 0` 均关闭周期轮询。此时若也没有 DRDY，只有控制器主动发送时才能收到外设数据。

关闭外设时，先请求 `wl_node_close`，**保留节点、适配器及两个 DMA 缓冲区**。若驱动不能取消已预备的块，控制器必须再提供一次完整事务的时钟，即使 DRDY 已撤销。等完成回调归还缓冲区后重试关闭；节点静止后才可重绑。

#### Linux：在纯 C 工程使用 spidev 控制器

构建 Wirelink 时启用 `-DWIRELINK_BUILD_SPI_ADAPTER=ON`。使用方加载 `find_package(Wirelink REQUIRED COMPONENTS spi)`，再用 `wirelink_target_schema(app device.wl NODE controller TRANSPORT spi)` 自动选择分帧并链接。包含 `<wirelink/spi.h>`：

```c
wl_spi_config_t cfg = {
  .device = "/dev/spidev0.0", .speed_hz = 10000000, .block_size = 128,
  .drdy_chip = "/dev/gpiochip0", .drdy_line = 3
};
```

检查 `wl_spi_open(&spi, &cfg, &os_error)` 的返回值，再用
`controller_bind(&self, wl_spi_transport(spi))` 绑定。无 DRDY 时省略 `drdy_chip` 并设置非零 `poll_ms`。owner 使用 `wl_node_poll` 等待 GPIO 边沿、节点唤醒和协议期限；节点关闭成功后再调用 `wl_spi_close(spi)`。

## 三、Host / RTOS 事件循环

桌面 UDP 程序包含 `<wirelink/udp.h>` 并链接 `Wirelink::udp`。在只启用 C 的 CMake 工程中，用 `find_package(Wirelink CONFIG REQUIRED COMPONENTS udp)` 加载适配器即可。

调用 `wl_udp_open(&udp, &config, &os_error)` 绑定套接字，再通过 `<node>_bind(&self, wl_udp_transport(udp))` 启动节点 I/O。默认收发上限来自所绑定的节点。owner 在 `wl_node_step` 后重新采时，再调用 `wl_node_wait`；节点关闭成功后调用 `wl_udp_close`。以下循环来自 [Host UDP 示例](../examples/05_zephyr_udp/)。

<!-- [docs:udp_server_loop] -->
```c
while (example_running()) {
  /* 1. Wirelink: process incoming RPCs and TX completions first. */
  uint32_t now = example_now_ms();
  if (wl_node_step(&server.node, now) != WL_OK) { status = 1; break; }

  /* 2. Wirelink: enqueue periodic telemetry (skip if slot busy). */
  if ((int32_t)(now - due) >= 0) {
    telemetry_t sample = {.sample = ++sequence};
    const wl_err_t error = udp_server_send_telemetry(&server, &sample);
    if (error != WL_OK && error != WL_ERR_WOULD_BLOCK) {
      status = 1;
      break;
    }
    due = now + 20;
  }

  /* 3. Wirelink: resample clock, then wait up to next telemetry. */
  now = example_now_ms();
  uint32_t wait = (int32_t)(due - now) > 0 ? due - now : 0;
  if (wl_node_wait(&server.node, now, wait) != WL_OK) {
    status = 1;
    break;
  }
}
```
<!-- [/docs:udp_server_loop] -->

简化 RPC 从下一次 owner step 才开始超时；`_ex` 和 SDK 使用显式时刻，排队时间计入预算。恢复可写、RX 到达、关闭或未挂表调用都应能唤醒 owner，不应依赖固定周期轮询。

现成适配器： [Zephyr](../adapters/zephyr/)（SPI、CAN / CAN FD、UART DMA / IRQ、USB CDC-ACM、USB Bulk、USB EP0、UDP）、[主机 USB EP0](../adapters/usb_ctrl/)、[Linux SPI](../adapters/linux_spi/)、[主机 UDP](../adapters/udp/)、[Astrial 串口](../adapters/astrial/)、[Astrial USB](../adapters/astrial_usb/)。
