# S31 蓝牙 A2DP 连接失败分析

> **历史文档**：记录旧固件（normal / lhdc-high 双模式）或早期调试过程，当前统一双核布局、IRAM 和音频修复后行为/数值可能已不同。当前文档见 [docs/README.md](../../README.md)。


> 日期：2026-12-06
> 对象：ESP32-S31-WROOM-3 N32R16 + BTstack v1.8.3 + AirPods Pro 2
> 状态：暂停试错，先固定证据和对比结论

## 1. 现象

AirPods Pro 2 在配对模式（白灯）下：

1. inquiry 能找到：`20:15:82:E2:9C:71`，CoD `0x240418`，name `AirPods Pro`；
2. ACL 能建立；
3. SSP 能完成：`SSP complete: 0x00`，`link key notification`，`auth complete: 0x00`；
4. 随后 **SDP 的 L2CAP connection request 发出，但耳机不回**；
5. 约 10 秒后 `L2CAP RTX timeout 0x69`；
6. `SDP Client Connection failed 0x69`；
7. AVDTP 报 `status 105`，ACL 最终因监督超时断开。

## 2. HCI 原始证据

从启动开始打开 `hci_dump_embedded_stdout`，抓到的关键数据：

### 2.1 ACL 只有发出，没有收到

```text
ACL => 02 08 0C 00 08 00 01 00 02 01 04 00 01 00 80 00
ACL <= （0 条）
```

解析：

- HCI ACL：handle `0x0802`，ACL 长度 12；
- L2CAP：长度 8，CID `0x0001`（signaling）；
- 命令：`02 01 04 00 01 00 80 00` = L2CAP Connection Request，PSM `0x0001`（SDP），SCID `0x0080`。

也就是说：**主机把 SDP 的 L2CAP 连接请求交给了控制器，但耳机一个字节都没回。**

### 2.2 10 秒后超时

```text
l2cap_rtx_timeout for local cid 0x80
L2CAP_EVENT_CHANNEL_OPENED status 0x69 ... psm 0x1 local_cid 0x80 remote_cid 0x0
SDP Client Connection failed, status 0x69.
AVDTP signaling failed: status 105
```

`0x69` = `L2CAP_CONNECTION_RESPONSE_RESULT_RTX_TIMEOUT`，即对端没有回应。

### 2.3 加密命令没有得到任何响应

AirPods 配对/认证完成后，BTstack 发送：

```text
CMD => 13 04 03 02 08 01   （HCI_Set_Connection_Encryption，handle 0x0802，enable 1）
CMD => 13 04 03 02 08 01   （重复一次）
```

预期响应：

- Command Status（0x0F），以及
- Encryption Change（0x08）。

实际：

- **没有 Command Status**；
- **没有 Command Complete**；
- **没有 Encryption Change**。

这有两种解释：

1. 控制器（Orca BR/EDR）没有执行/拒绝该命令，但没有回事件；
2. 命令在 VHCI 发送路径被丢弃（我们已加 `esp_vhci_host_check_send_available()` 等待，仍无响应）。

### 2.4 控制器 ACL 缓冲正常

```text
READ_BUFFER_SIZE status=0 acl_mtu=1021 sco_mtu=240 acl_num=4 sco_num=0
```

所以不是 ACL 信用为 0。

### 2.5 配对本身是成功的

```text
SSP confirm value: ...
SSP complete: 0x00
link key notification (new key stored)
auth complete: 0x00
```

问题发生在“认证成功之后、加密/ SDP 阶段”。

## 3. 与 RP2350 成功路径的对比

| 项目 | RP2350（可用） | S31（失败） |
| --- | --- | --- |
| 控制器 | CYW43439（博通/CYW） | ESP32-S31 Orca BR/EDR |
| 主机栈 | BTstack **v1.6.2**（pico-sdk 2.1.1） | BTstack **v1.8.3** |
| HCI 传输 | Pico BTstack + CYW43 后台 IRQ | ESP32 VHCI（同步分支） |
| 配对 | SSP Just Works 成功 | SSP Just Works 成功 |
| 加密 | CYW43439 正常进入加密 | `HCI_Set_Connection_Encryption` 无任何响应 |
| SDP/AVDTP | 正常 | SDP L2CAP 请求发出后无回应 |
| AirPods | 能连接并播放 | 认证后断/超时 |

**结论：** 耳机侧没有问题；RP2350 与 AirPods 的 SSP/AVDTP 流程是通的。S31 的差异集中在
**Orca 控制器的加密路径 / BTstack v1.8.3 的 Classic 安全流程 / ESP32 VHCI 发送**三者之一。

## 4. 网上资料要点

### 4.1 S31 官方支持 Classic A2DP

- ESP-IDF 官方 `a2dp_source` 示例的 Supported Targets 明确包含 **ESP32 | ESP32-S31**；
- 示例走 Bluedroid，不是 BTstack；
- S31 使用新的 **Orca BR/EDR Controller**，通过 `bt/porting_btdm/controller/bredr/Kconfig.in` 配置；
- Orca 文档说明：BR/EDR 启用后，**配对、加密、sniff、role switch 等标准 HCI 命令默认可用**；可选 LM/LMP 功能需要显式 Kconfig；
- 控制器侧链路密钥存储是 **RAM only**，需要 `CONFIG_BT_CTRL_BR_EDR_LK_STORE_EN`；BTstack 使用 host 侧 NVS TLV，二者不是同一套存储。

### 4.2 BTstack 官方支持 S31

- BTstack README 的 chipset 表列出 **ESP32 / ESP32-S31：Dual mode + Wi-Fi，VHCI/H4**；
- BTstack v1.8.3 的 CHANGELOG 有 “esp32: select large app partition for esp32-s31 binaries”；
- 社区 Linux 移植在 S31 Korvo-1 上用 BTstack A2DP Sink + `/dev/s31-hci` 工作，说明 S31 + BTstack 的 Classic 通路在原则上可行。

### 4.3 已知的 ESP32 Classic 加密怪癖

- ESP-IDF issue #1082：Classic 配对成功后，`HCI_Set_Connection_Encryption` 返回
  `0x12 Invalid HCI Command Parameters`；同时控制器会**两次请求 link key**，并出现未请求的
  `Refresh Encryption Key` Command Disallowed。
- BTstack v1.8.2 变更：
  - GAP 默认最小加密密钥长度改为 **16**；
  - 需要时可 `gap_set_required_encryption_key_size()` 降低；
  - SSP 数字比较/Just Works 的自动接受默认关闭（v1.8.2）。
- BTstack v1.5.6 修复过 “A2DP: use samples as timestamp, fixes Apple AirPods Pro 2nd Gen”；
  v1.6 修复过 “AVDTP: limit L2CAP MTU to largest BR/EDR packet”。v1.8.3 已包含这些修复。

### 4.4 AirPods 的特殊行为

- BTstack 邮件列表有同类现象：AirPods 在 **SDP（PSM 0x01）之后、AVDTP 之前**断开，reason 0x13；
  维护者建议抓 HCI log、升级 BTstack 后复测。
- AirPods 对链路加密/SDP 时序比普通耳机敏感；如果链路没有进入加密，SDP/AVDTP 很可能被静默忽略。

## 5. 根因假设（按优先级）

| # | 假设 | 证据 | 验证方法 |
| --- | --- | --- | --- |
| H1 | Orca 控制器需要先执行 `HCI_Set_Min_Encryption_Key_Size`（16）才接受 Set Connection Encryption；BTstack 因 supported-commands 未置位而跳过 | 加密命令无任何响应；BTstack v1.8.2 默认最小 key size 16；Orca 文档未列该命令 | 显式发送 0x0C84(16)，看 Command Complete/加密是否继续 |
| H2 | 我们显式发的加密命令与 BTstack 安全状态机重复（同一 handle 连发两次），Orca 丢弃/卡住 | HCI dump 中 0x0413 出现两次 | 删除我们自己的 `hci_set_connection_encryption`，只让 BTstack 发一次；抓 HCI |
| H3 | ESP32 VHCI 同步发送仍会丢命令（虽然有 check_send_available） | 加密命令无 Command Status；其他命令有 | 用 Bluedroid 官方示例对比；或在发送后轮询 Command Status |
| H4 | BTstack v1.8.3 的 Classic 安全流程与 Orca 不兼容（v1.6.2 在 RP 上正常） | RP 用 v1.6.2；v1.8.2 改了 min key size 与 SSP auto-accept | 在 S31 上编译 BTstack v1.6.2 复测 |
| H5 | AirPods 对未加密链路的 SDP 直接忽略 | SDP 请求无回应；加密未完成 | 换一个非 AirPods 的 A2DP 音箱/耳机测试 |
| H6 | 控制器/预览固件本身在 BR/EDR 加密上有缺陷 | 加密命令无响应；S31 为 preview | Bluedroid 官方示例在同板复测 |

## 6. 建议的下一步（按顺序，先不改产品代码）

### E1（最省时、最有判定力）：官方 Bluedroid a2dp_source 示例

- 在 S31 上跑 ESP-IDF `examples/bluetooth/bluedroid/classic_bt/a2dp_source`；
- 用同一副 AirPods 复测；
- 如果 Bluedroid 能连接/出声 → 控制器和加密没问题，问题在 BTstack 安全流程/H1/H2；
- 如果 Bluedroid 也失败 → 控制器/预览问题（H6），应直接评估 Bluedroid 作为第一版方案或等 IDF 修复。

### E2：显式最小加密密钥长度

- 在 `btstack_main` 的 HCI 初始化后发送 `hci_set_min_encryption_key_size(16)`；
- 抓 Command Complete 与 Encryption Change；
- 同时删除我们自己的 `hci_set_connection_encryption`，避免重复（H2）。

### E3：非 AirPods 耳机/音箱

- 用任意 SBC/AAC A2DP 音箱复测；
- 如果普通设备能出声 → 问题是 AirPods 的加密/SDP 时序（H5），不是 S31 全盘不通。

### E4：BTstack v1.6.2 对照

- 用 RP2350 同版本 BTstack v1.6.2 在 S31 上编译最小 A2DP source；
- 如果 v1.6.2 能连、v1.8.3 不能 → v1.8.3 的 Classic 安全/MTU 行为回归（H4）。

### E5：抓 RP2350 成功时的 HCI log

- 用同一副 AirPods 连接 RP2350 固件；
- 对比 SDP/加密/AVDTP 的 HCI 序列，确认 CYW43439 是否先完成加密、何时发 SDP。

### E6：Fallback

- 若 Bluedroid 路线可用，按移植方案 G2 切 Bluedroid/`esp_bt_audio`；
- 代价：现有 `btstack_avdtp_source.c` 引擎和 per-CID flush/PB 不能直接用。

## 7. 当前代码里的调试改动（后续需清理）

- `btstack_config.h` 打开了 `ENABLE_LOG_DEBUG`；
- `btstack_main` 调用了 `hci_dump_init(hci_dump_embedded_stdout_get_instance())`；
- `components/btstack/hci_transport_esp32_vhci_s31.c` 增加了发送前 `esp_vhci_host_check_send_available()` 等待；
- 引擎增加了 dedicated bonding、link key DB 只读包装、认证后 AVDTP 重试、显式加密请求等实验代码；
- ERTM 已关闭。

这些是调试态，不是最终实现；在确定根因后要收敛。

## 8. 参考资料

- [ESP32-S31 status](https://developer.espressif.com/hardware/esp32s31/)
- [ESP-IDF a2dp_source example (Supported Targets: ESP32, ESP32-S31)](https://github.com/espressif/esp-idf/blob/master/examples/bluetooth/bluedroid/classic_bt/a2dp_source/README.md)
- [ESP-IDF BR/EDR Controller Feature Configuration (S31)](https://docs.espressif.com/projects/esp-idf/en/v6.1.1/esp32s31/api-guides/classic-bt/esp-bredr-controller-kconfig.html)
- [ESP-IDF issue #1082: HCI Set Connection Encryption fails unexpectedly](https://github.com/espressif/esp-idf/issues/1082)
- [BTstack chipset support (ESP32-S31, VHCI/H4)](https://github.com/bluekitchen/btstack)
- [BTstack CHANGELOG (v1.5.6 AirPods timestamp, v1.6 AVDTP MTU, v1.8.2 encryption key size)](https://github.com/bluekitchen/btstack/blob/master/CHANGELOG.md)
- [BTstack mailing list: AirPods disconnect right after SDP](https://groups.google.com/g/btstack-dev/c/Z3lS9prUU3E)
- [GrieferPig ESP32-S31 Linux docs: BTstack A2DP sink over /dev/s31-hci](https://grieferpig.github.io/esp32-s31-linux-docs/en/user-guides/networking.html)

## 9. E1 对照实验结果与新根因（2026-12-06 晚）

### 9.1 Bluedroid 对照

在 S31 上跑 ESP-IDF 官方 `a2dp_source` 示例（只把目标设备名改成 `AirPods Pro`），结果：

- 发现并连接 AirPods：`20:15:82:E2:9C:71`；
- 前两次 ACL 连接被耳机以 `0x0b`（Limited Resources，忙）拒绝，第三次成功；
- `a2dp connected` → `a2dp media start successfully`，耳机发出配对成功提示音；
- 示例源码里 `esp_a2d_source_connect()` 最终调用
  `BTA_AvOpen(..., BTA_SEC_AUTHENTICATE, ...)`，**只要求认证，不要求加密**；
- 也就是说：AirPods 接受“已认证、未加密”的 A2DP 链路。

### 9.2 BTstack 三次对照

| 路径 | 结果 |
| --- | --- |
| 只连 ACL，不认证，立即发 SDP | L2CAP 请求发出，控制器回 Number Of Completed Packets，耳机无 ACL 回应，10 s RTX timeout |
| 只连 ACL，不认证，等 3 s 再发 SDP | 同样超时；AirPods 约 10 s 后断开 |
| 认证后由 BTstack 自动发 `Set Connection Encryption` | Command Status `0x00`，**没有 Encryption Change**；约 1.8 s 后耳机主动断开（reason `0x13`） |

### 9.3 新结论

1. 控制器能完成 SSP/认证，也能收发 ACL；问题集中在 **Orca 的 `Set Connection Encryption` 不产生 Encryption Change**。
2. AirPods 在认证前不回应 SDP；认证是必需的。
3. 加密不是必需的；Bluedroid 只做 `BTA_SEC_AUTHENTICATE` 就能播放。
4. 因此 BTstack 侧需要：**认证，但不发加密命令**。

### 9.4 当前 workaround

BTstack 的 `hci.c` 在 `AUTHENTICATION_COMPLETE` 里会无条件置
`BONDING_SEND_ENCRYPTION_REQUEST`，随后 `hci_run()` 发加密命令。我们的应用层事件回调
发生在 `hci_emit_event()`、即 `hci_run()` 之前，所以可以在回调里：

```c
hci_connection_t *conn = hci_connection_for_handle(s_con_handle);
conn->bonding_flags &= ~((uint32_t)BONDING_SEND_ENCRYPTION_REQUEST);
```

这样链路保持“已认证、未加密”，BTstack 认为安全流程正常，SDP/AVDTP 继续。

这是对 Orca 预览控制器加密缺陷的定点绕过，依赖 BTstack 内部结构
（`hci_connection_t.bonding_flags`），升级 BTstack 时需要重新确认；正式版应优先向
Espressif 反馈，或在控制器修复后移除。

当前状态：该 workaround 已编译烧录，等待 AirPods 重新进入配对模式验证。

## 10. E2 后续：已确认的两个 Orca 控制器缺陷（2026-12-06 深夜）

### 10.1 Host_Buffer_Size 被拒绝，导致主机收不到任何 ACL

HCI 初始化时：

```text
CMD => 33 0C 07 00 04 78 08 00 03 00   (ACL 1024, SCO 120, ACL 8, SCO 3)
EVT <= 0E 04 05 33 0C 11               (status 0x11 Unsupported Feature/Parameter)
```

`Set_Controller_To_Host_Flow_Control(3)` 返回成功，但 `Host_Buffer_Size` 被拒绝。
控制器因此不向主机递交 ACL 数据，SDP 请求发出后永远收不到回包。

反汇编 `libbtdm_common.a` 的 `r_btdm_c2hfc_host_buffer_size` 后确认校验逻辑：

- `ACL_Data_Packet_Length >= 1021`；
- `SCO_Data_Packet_Length` 必须等于 `255`（特殊值）；
- ACL/SCO 数量不校验。

修复（`components/btstack_config/include/btstack_config.h`）：

```c
#define HCI_HOST_ACL_PACKET_LEN 1021
#define HCI_HOST_ACL_PACKET_NUM 4
#define HCI_HOST_SCO_PACKET_LEN 255
#define HCI_HOST_SCO_PACKET_NUM 0
```

修复后 `Host_Buffer_Size` 返回 `0x00`，SDP、AVDTP、AVRCP 全部正常。

### 10.2 Orca 实际完成了加密，但漏发 Encryption Change

`Set_Connection_Encryption` 返回 Command Status `0x00`，随后没有
`Encryption Change` 事件。用 `HCI_Read_Encryption_Key_Size` 探测：

```text
READ_ENCRYPTION_KEY_SIZE status=0x00 handle=0x0802 key_size=16
```

说明 **链路已经加密**，只是控制器没有上报事件。

BTstack 的安全等级计算要求 `AUTH_FLAG_CONNECTION_ENCRYPTED` 置位；否则：

1. AVDTP 的 L2CAP 通道（要求安全等级 2）会再次触发认证；
2. 耳机主动发起的非 SDP L2CAP 连接会被 BTstack 按 Security Mode 4
   直接以 `0x16`（local host terminated）断开。

修复：在收到 `Set_Connection_Encryption` 的 Command Status `0x00` 时立刻补：

```c
conn->authentication_flags |= AUTH_FLAG_CONNECTION_ENCRYPTED;
conn->encryption_key_size = 16;
conn->encryption_key_type = conn->link_key_type;
```

500 ms 后再用 `HCI_Read_Encryption_Key_Size` 复核。

### 10.3 A2DP 全链路已验证

修复 10.1/10.2 后日志确认：

```text
AVDTP signaling up, cid 0x0001
configured remote seid 2
A2DP: media channel up, MTU payload 1011 B
A2DP: stream started
```

AirPods 接受 SBC 配置并 START 成功，媒体包持续发出。

### 10.4 当前未解决问题：媒体包在发但耳机无声

- USB UAC2 以 48 kHz 立体声持续送 PCM；
- `status: connected=1 stream=1 vol=100`；
- `stats: tx_pkts` 约 26 包/秒，`push_drops` 持续增长；
- AirPods 无声音；
- 关闭 HCI dump/DEBUG 后包率从 16/s 提升到 26/s，但仍需确认 SBC/RTP
  封装和 PCM 路径。

下一步：并行检查 SBC/RTP 打包、slot/pump 丢样、原始包字节、
AirPods 对 SBC 的要求。

## 11. 已出声的可用配置（2026-12-07 凌晨）

### 11.1 最终根因清单

| # | 问题 | 修复 |
| --- | --- | --- |
| 1 | `Host_Buffer_Size` 返回 `0x11`，控制器不向主机送 ACL | `HCI_HOST_SCO_PACKET_LEN 255`、ACL 1021/4、SCO 0 |
| 2 | Orca 实际加密成功但不发 `Encryption Change` | 在加密命令 Command Status `0x00` 时补 `AUTH_FLAG_CONNECTION_ENCRYPTED`、key size 16、key type；500 ms 后用 `Read_Encryption_Key_Size` 复核 |
| 3 | 补丁太晚会触发 Security Mode 4 的 `0x16` 本地断开 | 补丁必须放在 Command Status 回调里，不能等 key-size 探测 |
| 4 | AVRCP 连接池只有 1，controller 分配失败（错误 86） | `MAX_NR_AVRCP_CONNECTIONS 2` |
| 5 | 未注册 AVRCP 全局回调，连接建立时调用 NULL 指针，Core 1 panic | `avrcp_register_packet_handler(&avrcp_controller_handler)` |
| 6 | 自动连接选中了现场另一副 Audio/Video 耳机（MCHOSE） | inquiry 结果优先匹配名称 `AirPods`；其它设备用 `pair <mac>` |
| 7 | AVRCP 未连接时 `vol` 只改本地变量 | AVRCP `CONNECTION_ESTABLISHED` 后立即推送当前音量 |
| 8 | AAC-LC 响一下就没 | `acc_num_simples/rtp_samples_per_frame = aacinf.frameLength`（1024）、timestamp 按实际 AU 数推进、初始 timestamp 非零；另外直连后必须停止 inquiry，否则 inquiry complete 会再发起第二条 ACL 把流打断 |
| 9 | 每次上电都重新扫描/配对 | 不再预删 key；连接成功后 `settings_saved_add()`，下次上电直接回连；只有 auth 0x05 才删 key 重配；建链后 `gap_inquiry_stop()`，已有连接时忽略 inquiry complete |
| 10 | reset 后第一次直连返回 12（Command Disallowed） | `HCI_STATE_WORKING` 里同时发 `Set_Min_Encryption_Key_Size` 和 `Create_Connection`，控制器命令信用只有一个；改为延迟 500 ms 再直连 |
| 11 | reset 后直连被耳机 `0x0b`（忙）拒绝，回退扫描又找不到不在配对模式的耳机 | 直连失败后每秒重试，最多 6 次，再回退 inquiry；只有命令被拒或 Connection Complete 失败才重排，成功立即停止 |
| 12 | reset 后“连上但无声” | 启动时把 `media_tracker.volume` 默认设为 100；AVRCP 连接后自动推给耳机 |

### 11.2 当前可工作状态

- Codec：AAC-LC 240 kbps CBR（SBC 作为基线回退）；
- A2DP：AVDTP signaling / SEP 发现 / SET_CONFIGURATION / OPEN / START 全部成功；
- AVRCP：controller 连接成功（cid=1），绝对音量 100 已下发；
- 音频：USB UAC2 → slot 池 → AAC → RTP → AirPods，持续出声；
- `status: connected=1 codec=2 vol=100 stream=1`；
- `stats: tx_pkts` 约 57 包/秒，`push_drops` 不再增长；
- 无 panic、无 ACL 断开。

### 11.3 待办

- 验证下次上电的 settings 直连（不再 inquiry/配对）；
- 清理调试打印（`AAC frameLength`、`AVRCP connect`、`set_bt_volume` 等）；
- 自动连接策略通用化（优先 settings MRU，而不是硬编码 AirPods 名称）；
- 44.1 kHz、AAC-ELD、音量同步、flush/PB（M6）。
