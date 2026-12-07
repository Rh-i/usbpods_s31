# 05 SDK 补丁详解

这篇文档解释 `sdk-patches/` 下的两个补丁。它们不是“可选优化”，而是本工程能正常工作的前提。

英文原版说明已按整理要求删除；本文是补丁的完整中文说明。上游项目：[https://github.com/wasdwasd0105/USBPods-Pico2W](https://github.com/wasdwasd0105/USBPods-Pico2W)。

## 5.1 为什么需要改 pico-sdk

pico-sdk 里自带两份第三方协议栈：

- `lib/btstack/`：BlueKitchen BTstack，负责蓝牙；
- `lib/tinyusb/`：TinyUSB，负责 USB。

本工程对这两份代码的行为有特定要求。官方 2.1.1 的代码**能编译、能跑**，但空口行为不对，最严重的两个例子：

1. 官方 BTstack 把 `HCI_EVENT_FLUSH_OCCURRED` 当成“链路看门狗触发”，收到就主动断开 ACL。本工程需要的是 macOS 语义：flush 只是 200 ms 自动冲刷超时在劣化链路上正常工作，**不能断链**。
2. 官方 BTstack 只按“控制器是否支持非冲刷包边界 + 自动冲刷超时是否为 0”来决定所有 ACL 包的 PB 标志。本工程需要**按 L2CAP 通道区分**：只有 AVDTP 媒体通道可以自动冲刷，信令和 AACP 必须保持可靠传输。

因此工程在 `CMakeLists.txt` 的配置阶段就检查这些补丁标记，缺一个就中止：

```cmake
foreach(_usbpods_check
        "lib/btstack/src/hci.c|usbpods"
        "lib/btstack/src/l2cap.c|l2cap_set_flushable_local_cid"
        "lib/btstack/src/classic/avdtp_source.c|usbpods"
        "lib/tinyusb/src/portable/raspberrypi/rp2040/rp2040_usb.c|// panic(\"ep")
    ...
    if(_usbpods_found EQUAL -1)
        message(FATAL_ERROR "... Apply sdk-patches/*.patch first ...")
    endif()
endforeach()
```

注意：补丁改的是 `~/.pico-sdk`，不在本仓库里。重装 SDK 后必须重新应用。

## 5.2 先补一点蓝牙/USB 背景

### ACL、L2CAP、AVDTP、A2DP

```
应用层        A2DP（音频）
               │
               ▼
信令/传输     AVDTP（Signaling + Media）
               │
               ▼
L2CAP         把上层数据切成 channel，用 CID 标识
               │
               ▼
HCI/ACL       主机控制器接口，ACL 包承载 L2CAP
               │
               ▼
控制器        CYW43439
```

- **ACL**：蓝牙的异步数据链路，音频和信令都走它。
- **L2CAP channel**：每条逻辑通道有一个本地 CID（Local CID）。
- **AVDTP**：A2DP 的传输协议。信令通道负责“发现能力、配置、开始/暂停”，媒体通道负责音频 RTP 包。
- **RTP**：媒体包格式，12 字节头里有序列号、时间戳、SSRC、负载类型。

### Packet Boundary Flag（PB 标志）

HCI ACL 包头里有 2 bit 的 Packet Boundary Flag：

| 值       | 含义                                       |
| -------- | ------------------------------------------ |
| `0b00` | 上层数据包的第一段，**不可自动冲刷** |
| `0b01` | 续段                                       |
| `0b10` | 上层数据包的第一段，**可自动冲刷**   |
| `0b11` | 保留                                       |

“自动冲刷”是控制器的能力：如果设置了自动冲刷超时（本工程是 200 ms），某个 ACL 包在超时内没发出去，控制器可以丢弃它并上报 `HCI_EVENT_FLUSH_OCCURRED`。

对音频来说这正是我们要的：链路差时宁可丢旧包，也不要无限重传导致延迟越积越大。但对信令/AACP 来说不能丢，否则协议状态会崩。

### 为什么 flush 不能等于断链

macOS 在链路劣化时会让控制器自动冲刷媒体包，接收端看到的是“有空洞的码流”，由耳机解码器掩盖。官方 BTstack 把 flush 事件当成链路故障并主动断开，结果就是：链路一差，音乐直接断连，而不是短暂卡顿。

### SSRC 是什么

RTP 头里的 32 位同步源标识。官方 BTstack 用 `0x11223344`，macOS 实际发送 `0x00000000`。工程为了和 macOS 空口行为一致，把它改成 0。

### HFP AG 和 RFCOMM

HFP（Hands-Free Profile）里的 AG（Audio Gateway）是手机/音频网关角色。AT 命令通过 RFCOMM 传输。有些主机（例如 PipeWire）会把多条 AT 命令塞进一个 RFCOMM 包，官方 BTstack 的 `->command` 状态会被覆盖，导致 CIND 查询重复、SLC 建立卡住。

### TinyUSB 端点缓冲

RP2040/RP2350 的 USB 控制器用 `buffer_control` 寄存器管理端点缓冲。TinyUSB 在设置 `USB_BUF_CTRL_AVAIL` 时如果发现它已经是 1，官方代码会 `panic()`。主机侧反复切换配置（Windows 装驱动、切换 USB 配置文件）时，这种“重复预置”是有可能发生的。

## 5.3 两个补丁文件

```
sdk-patches/
├── btstack-usbpods.patch    # 改 BTstack
└── tinyusb-usbpods.patch    # 改 TinyUSB
```

`btstack-usbpods.patch` 实际涉及 7 个文件、5 类改动：

| 文件                                | 改动                                     | 类型     |
| ----------------------------------- | ---------------------------------------- | -------- |
| `src/classic/avdtp_initiator.c`   | SET_CONFIGURATION 被拒时打印原始字节     | 诊断     |
| `src/classic/avdtp_source.c`      | RTP SSRC 改为 0                          | 空口对齐 |
| `src/classic/hfp.h`、`hfp_ag.c` | HFP AG 流水线命令缓冲 + Apple 信息 `=` | 兼容性   |
| `src/hci.c`                       | 收到 flush 事件不再断链                  | 行为     |
| `src/l2cap.c`、`l2cap.h`        | 按 CID 标记可冲刷 + PB 逻辑              | 行为     |

英文 README 主要概括了 flush、按 CID 冲刷、SSRC 三项，没有展开 AVDTP 诊断和 HFP 修复。这里按实际 patch 内容逐项说明。

## 5.4 btstack-usbpods.patch 逐项解释

### 5.4.1 `avdtp_initiator.c`：打印 SET_CONFIGURATION 拒绝原因

官方代码在收到 `AVDTP_SI_SET_CONFIGURATION` 的 reject 时只打印一句：

```
Received reject for set configuration
```

但 reject 包里其实带有“哪个服务类别被拒绝”和 AVDTP 错误码。补丁增加了原始字节打印：

```c
printf("AVDTP reject raw: size %u offset %d pkt_type %u :", ...);
for (uint16_t ri = 0; ri < size && ri < 12; ri++) printf(" %02x", packet[ri]);
```

常见错误码：

| 错误码   | 含义                       |
| -------- | -------------------------- |
| `0x29` | INVALID_CAPABILITIES       |
| `0x2B` | NOT_SUPPORTED_CODEC        |
| `0x35` | INVALID_OBJECT_TYPE        |
| `0x39` | INVALID_BIT_RATE           |
| `0x3A` | INVALID_SAMPLING_FREQUENCY |
| `0x3E` | INVALID_CHANNELS           |

**作用**：排查某款耳机为什么拒绝我们的配置。没有它，你只能看到“被拒绝”，不知道是码率、采样率还是声道数的问题。

**不打会怎样**：功能不受影响，只是调试信息少。

### 5.4.2 `avdtp_source.c`：RTP SSRC 固定为 0

```c
- uint32_t ssrc = 0x11223344;
+ uint32_t ssrc = 0x00000000;   /* macOS sends SSRC 0 always */
```

**作用**：与 macOS 的空口行为一致（已在 3732 个包上验证）。部分耳机对 SSRC 有隐含假设，统一为 0 可以减少兼容性问题。

**不打会怎样**：大多数耳机仍能播放，但空口行为与 macOS 不一致，排查问题时多一个变量。

### 5.4.3 `hfp.h` / `hfp_ag.c`：HFP AG 流水线修复

补丁在 `hfp_connection_t` 里增加：

```c
uint8_t ag_rx_pending[64];
uint8_t ag_rx_pending_len;
```

并新增两个函数：

- `hfp_ag_slc_response_in_flight()`：判断 AG 是否正在分段发送 SLC 响应；
- `hfp_ag_drain_pending_rx()`：等上一条响应发完，再处理缓存的下一批命令。

同时把 Apple 配件信息从：

```
+XAPL:iPhone,features
```

改为：

```
+XAPL=iPhone,features
```

**作用**：

- 防止 PipeWire 等主机把多条 AT 命令打包时覆盖 `->command`，导致 CIND 重复、SLC 建立失败；
- 使用 Apple 规范里的 `=`，避免 AirPods 把适配器当成“非 Apple 配件”。

**不打会怎样**：部分耳机的 HFP 电量/控制通道可能建立失败；AirPods 的 eSCO/兼容性可能变差。

### 5.4.4 `hci.c`：flush 事件不再断链

官方代码：

```c
case HCI_EVENT_FLUSH_OCCURRED:
    handle = ...;
    conn = hci_connection_for_handle(handle);
    if (conn) {
        log_info("Flush occurred, disconnect 0x%04x", handle);
        conn->state = SEND_DISCONNECT;
    }
    break;
```

补丁改为：

```c
case HCI_EVENT_FLUSH_OCCURRED:
    handle = ...;
    UNUSED(handle);
    break;
```

**作用**：控制器冲刷媒体包时保持连接，让耳机自己用解码器掩盖空洞。

**不打会怎样**：链路一差就断连。这是最严重的一条，官方 SDK 编译出来的固件会在劣化链路上反复掉线。

> 补丁注释特别说明：事件计数只在 `src/btstack/btstack_hci.c` 里做一次。早期版本 SDK 和工程各计一次，导致每个事件读成 2，进而得出了“每次手动 flush 产生 +2 事件”的错误结论。

### 5.4.5 `l2cap.c` / `l2cap.h`：按 CID 设置可冲刷性

新增接口：

```c
static uint16_t l2cap_flushable_local_cid;
void l2cap_set_flushable_local_cid(uint16_t local_cid){
    l2cap_flushable_local_cid = local_cid;
}
```

修改 PB 标志的默认逻辑：

```c
- return (hci_non_flushable_packet_boundary_flag_supported() &&
-         (hci_automatic_flush_timeout() == 0)) ? 0x00 : 0x02;
+ return hci_non_flushable_packet_boundary_flag_supported() ? 0x00 : 0x02;
```

在 `l2cap_send_prepared()` 里：

```c
uint8_t packet_boundary_flag = l2cap_classic_packet_boundary_flag();
if ((l2cap_flushable_local_cid != 0) &&
    (channel->local_cid == l2cap_flushable_local_cid)) {
    packet_boundary_flag = 0x02;   /* 媒体通道：可自动冲刷 */
    usbpods_flushable_tx_count++;  /* 证明标记真的生效 */
}
```

**作用**：

- 默认所有通道都是 `0b00`（不可冲刷），保证信令/AACP 可靠；
- 只有注册过的媒体 CID 用 `0b10`（可自动冲刷）；
- 每标记一个包，`usbpods_flushable_tx_count` 加 1，可以在运行时验证。

注册/清除位置在工程侧：

- `btstack_avdtp_source.c:2603`、`:2849`：流建立时注册媒体 CID；
- `btstack_avdtp_source.c:3334`：断开时清除（`l2cap_set_flushable_local_cid(0)`）。

**不打会怎样**：官方逻辑在设置了 200 ms 自动冲刷超时后，会把**所有** ACL 包都标成 `0b10`，连信令和 AACP 也会被控制器丢弃。链路差时协议状态直接崩，表现为断连或配对信息损坏。

## 5.5 tinyusb-usbpods.patch

补丁只有一行：注释掉 `_hw_endpoint_buffer_control_update32()` 里的 panic：

```c
- panic("ep %02X was already available", ep->ep_addr);
+ // panic("ep %02X was already available", ep->ep_addr);
```

**作用**：主机侧端点反复变更（Windows 驱动安装、USB 配置切换、重新枚举）可能重新预置一个仍处于 available 的端点。官方选择 panic，本工程选择容忍。

**不打会怎样**：偶发死机/重启，尤其是插拔频繁或主机切换驱动时。对用户来说表现为“适配器突然没了”。

## 5.6 应用补丁

```bash
REPO=~/AAA/Obsidian/MP4/RP2350B/USBPods-Pico2W
SDK=~/.pico-sdk/sdk/2.1.1

git -C "$SDK/lib/btstack" apply "$REPO/sdk-patches/btstack-usbpods.patch"
git -C "$SDK/lib/tinyusb" apply "$REPO/sdk-patches/tinyusb-usbpods.patch"
```

先检查能否干净应用：

```bash
git -C "$SDK/lib/btstack" apply --check "$REPO/sdk-patches/btstack-usbpods.patch"
git -C "$SDK/lib/tinyusb" apply --check "$REPO/sdk-patches/tinyusb-usbpods.patch"
```

验证：

```bash
grep -c usbpods "$SDK/lib/btstack/src/hci.c"
grep -c l2cap_set_flushable_local_cid "$SDK/lib/btstack/src/l2cap.c"
grep -c usbpods "$SDK/lib/btstack/src/classic/avdtp_source.c"
grep -c '// panic("ep' "$SDK/lib/tinyusb/src/portable/raspberrypi/rp2040/rp2040_usb.c"
```

四个结果都应为 `1`。CMake 配置阶段也会再检查一次。

## 5.7 回滚补丁

```bash
git -C "$SDK/lib/btstack" apply -R "$REPO/sdk-patches/btstack-usbpods.patch"
git -C "$SDK/lib/tinyusb" apply -R "$REPO/sdk-patches/tinyusb-usbpods.patch"
```

不建议直接 `git checkout -- .`，因为那会把 SDK 里其他本地修改一起清掉。

## 5.8 修改 SDK 后重新生成补丁

如果你自己又改了 SDK，可以重新导出：

```bash
git -C "$SDK/lib/btstack" diff > "$REPO/sdk-patches/btstack-usbpods.patch"
git -C "$SDK/lib/tinyusb" diff > "$REPO/sdk-patches/tinyusb-usbpods.patch"
```

注意：`git diff` 会包含 SDK 里的**所有**本地修改，不只是 usbpods 的改动。导出前先确认没有别的脏改动。

## 5.9 运行时怎么确认补丁生效

在串口控制台按 `R`（状态报告）可以看到：

| 计数器                                | 含义                           |
| ------------------------------------- | ------------------------------ |
| `usbpods_flush_occurred_count`      | 控制器自动冲刷事件次数         |
| `usbpods_enhanced_flush_done_count` | 手动 Enhanced Flush 完成次数   |
| `usbpods_flushable_tx_count`        | 被标记为可自动冲刷的媒体包数量 |

判断方法：

- 串流时 `usbpods_flushable_tx_count` 应该持续增长。如果一直是 0，说明媒体 CID 没有注册，自动冲刷没有作用到音频上。
- 链路差时 `flush_occurred_count` 增长但连接不断，说明 `hci.c` 补丁生效。
- 如果 `flush_occurred_count` 每次事件都跳 2，说明有重复计数（旧版问题）。

相关代码：

- 计数：`src/btstack/btstack_hci.c` 的 HCI 事件处理；
- 注册：`src/btstack/btstack_avdtp_source.c` 的 `STREAMING_CONNECTION_ESTABLISHED` 处理；
- 200 ms 超时：`btstack_main()` 里的 `gap_enable_link_watchdog(200)`。

## 5.10 cyw43 固件 blob：不需要补丁，但不要换版本

`cyw43-driver` 不需要打补丁，但蓝牙固件 blob 必须是 pico-sdk 2.1.1 自带的版本（`0031`）。调查期间曾换入 pico-sdk 2.3.0 的 `0065`，后来已回退；不要在 2.1.1 上混用新 blob。

## 5.11 症状速查

| 症状                                       | 可能缺的补丁                           |
| ------------------------------------------ | -------------------------------------- |
| 链路一差就断连                             | `hci.c` flush 不等于断链             |
| 信令/AACP 在弱链路下损坏                   | `l2cap.c` 按 CID 可分冲刷            |
| 串流时 `usbpods_flushable_tx_count` 为 0 | 媒体 CID 未注册或 `l2cap.c` 补丁缺失 |
| AirPods 兼容性差、电量/控制异常            | HFP AG 流水线 / Apple `=`            |
| 偶发 USB 死机、重新枚举后重启              | TinyUSB 端点 panic 补丁                |
| 某耳机 SET_CONFIGURATION 总被拒            | AVDTP reject 诊断补丁（用来定位）      |
| RTP SSRC 与 macOS 不一致                   | `avdtp_source.c` SSRC 补丁           |
