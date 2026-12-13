/**
 * @file btstack_config.h
 * @brief BTstack v1.8.3 — USBPods S31 V1（Classic-only）配置
 *
 * 只保留 A2DP Source / AVRCP / SDP / L2CAP 所需：
 * - 不启用 BLE、HFP、SCO、RFCOMM、BNEP、relay；
 * - 链路密钥与设备 DB 使用 BTstack TLV over NVS；
 * - ACL 缓冲与控制器 TX buffer 数一致（10），运行时以
 *   HCI_Read_Buffer_Size 上报值为准。
 */

#ifndef __USBPODS_BTSTACK_CONFIG_H__
#define __USBPODS_BTSTACK_CONFIG_H__

/* ---- 协议开关 ---- */
#define ENABLE_CLASSIC
/* #define ENABLE_BLE */

#define ENABLE_LOG_INFO
#define ENABLE_LOG_ERROR
/* 音频运行时不要开 DEBUG：115200 串口会被日志打满，
   BTstack run loop 被阻塞，SBC 泵只能跑到十几包每秒。
   HEXDUMP 必须保留（hci_dump_embedded_stdout.c 依赖它），
   不调用 hci_dump_init 就不会有输出。 */
/* #define ENABLE_LOG_DEBUG */
#define ENABLE_PRINTF_HEXDUMP

/* A2DP 媒体使用 basic L2CAP mode；AirPods 对 ERTM 信令不回，
   先关闭 ERTM（不影响 A2DP 媒体）。 */
/* #define ENABLE_L2CAP_ENHANCED_RETRANSMISSION_MODE */

/* ---- HCI / ACL / 流控 ---- */
#define ENABLE_HCI_CONTROLLER_TO_HOST_FLOW_CONTROL

#define HCI_OUTGOING_PRE_BUFFER_SIZE 4
#define HCI_ACL_PAYLOAD_SIZE (1024 + 4)
#define HCI_ACL_CHUNK_SIZE_ALIGNMENT 4

/* Orca 的 Read Buffer Size 报 acl_mtu=1021、acl_num=4、sco_num=0。
   Host_Buffer_Size 不能超过控制器自身能力，否则整条命令返回 0x11，
   控制器就不会把 ACL 数据交给主机。 */
#define HCI_HOST_ACL_PACKET_LEN 1021
#define HCI_HOST_ACL_PACKET_NUM 4
/* Orca 的 Host_Buffer_Size 校验：ACL length >= 1021 且
   SCO length 必须等于 255（反汇编 r_btdm_c2hfc_host_buffer_size 得到）。 */
#define HCI_HOST_SCO_PACKET_LEN 255
#define HCI_HOST_SCO_PACKET_NUM 0

/* CONFIG_BT_CTRL_BR_EDR_ACLU_TX_BUF_NB 已配到 10；不要再把控制器
   上报的 ACL credit 钳在 8，否则高包率 900/1000 少 10 ms 在途余量。 */
#define MAX_NR_CONTROLLER_ACL_BUFFERS 10
#define MAX_NR_CONTROLLER_SCO_PACKETS 3

/* ---- 连接 / 通道数 ---- */
/* 同时只连接一副耳机：A2DP/AVRCP 共用一条 ACL，HCI 连接池 1 即可。
   AVRCP 逻辑连接仍需要 2（target + controller），见下方。 */
#define MAX_NR_HCI_CONNECTIONS 1
#define MAX_NR_AVDTP_CONNECTIONS 1
/* 每个 codec 家族惰性创建一个本地 stream endpoint 且从不 finalize：
   SBC/AAC/AAC-ELD/LDAC/LHDC 共 5 个。池子只有 3 时，同一开机周期里
   切到第 4 种编码会拿到 NULL，随后解引用崩溃（assert 被编译掉）。
   留一个余量。 */
#define MAX_NR_AVDTP_STREAM_ENDPOINTS 6
/* AVRCP target + controller 各占一条连接：耳机可能主动连我们的
   target（例如音量/播放控制），controller 还要连它的 target。 */
#define MAX_NR_AVRCP_CONNECTIONS 2

#define MAX_NR_L2CAP_CHANNELS 6
#define MAX_NR_L2CAP_SERVICES 3
#define MAX_NR_SERVICE_RECORD_ITEMS 4

/* ---- 链路密钥 / 设备 DB（NVS TLV） ---- */
#define NVM_NUM_LINK_KEYS 8
#define MAX_NR_BTSTACK_LINK_KEY_DB_MEMORY_ENTRIES 8
#define NVM_NUM_DEVICE_DB_ENTRIES 8

/* ---- BLE 池尺寸（不启用 BLE，保留定义避免 btstack_memory.c 缺宏） ---- */
#define MAX_NR_GATT_CLIENTS 1
#define MAX_NR_WHITELIST_ENTRIES 16
#define MAX_NR_LE_DEVICE_DB_ENTRIES 16
#define MAX_NR_SM_LOOKUP_ENTRIES 3
#define MAX_ATT_DB_SIZE 512
#define MAX_NR_HID_HOST_CONNECTIONS 1
#define MAX_NR_HIDS_CLIENTS 1

/* ---- 时间/复位 ---- */
#define HAVE_EMBEDDED_TIME_MS
#define HCI_RESET_RESEND_TIMEOUT_MS 1000

#endif /* __USBPODS_BTSTACK_CONFIG_H__ */
