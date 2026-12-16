/**
 * @file btstack_avdtp_source.h
 * @brief A2DP Source 公共接口：PCM slot 池、发送泵、AVDTP/AVRCP 和四槽位。
 */

#ifndef USBPODS_S31_BTSTACK_AVDTP_SOURCE_H
#define USBPODS_S31_BTSTACK_AVDTP_SOURCE_H

#include <stdint.h>
#include <stdbool.h>

// Slot queue constants
#define AUDIO_SLOT_COUNT_SBC   16   // SBC: 128 samples/slot, 16*2.67ms = 43ms buffer
#define AUDIO_SLOT_COUNT_AAC   4    // AAC-LC: 1024 samples/slot, 4*21.3ms = 85ms buffer
                                    // (16 slots = 341ms/64 KiB was an over-allocation bug)
#define AUDIO_SLOT_COUNT_ELD      6 // AAC-ELD: 480 samples/slot, 6*10ms = 60ms buffer
#define AUDIO_SLOT_COUNT_ELD_320  9 // legacy (unused): 320 kbps ELD headroom
#define AUDIO_SLOT_COUNT_ELD_GAME 4 // legacy (unused): gaming-mode latency
#define AUDIO_SLOT_COUNT_LDAC  64   // LDAC: 128 samples/slot, 64*1.33ms(96k) = 85ms buffer
#define AUDIO_SLOT_COUNT_MAX   64   // pool size = max of all above; the arena
                                    // capped by SLOT_ARENA_MAX_BYTES (64 KB) in a2dp_slots.c
#define AUDIO_SLOT_MAX_SAMPLES 1024
#define AUDIO_SLOT_MAX_INT16   (AUDIO_SLOT_MAX_SAMPLES * 2)  // stereo

void set_usb_sw_gain_pct(uint8_t pct);   /* swvol: software gain on USB PCM */

// Slot queue API (multicore-safe)
void audio_slot_queue_init(void);
void audio_slot_request_flush(bool live);  /* EP-close flush (USB context)   */
void audio_slot_live_close_grace(void);    /* live close: defer close 80 ms  */
void audio_slot_grace_cancel(void);        /* EP reopened inside the grace   */
void a2dp_source_queue_jitter(uint8_t ms);   /* AACP jitter, pushed post-START */
void audio_slot_queue_configure(uint16_t samples_per_slot);
void audio_slot_push_samples(const int16_t *src, uint16_t stereo_pair_count);

/* 两段式 push：begin 只在 slot spinlock 内拷贝/提交，finish 在调用方
   释放自己的串行锁后再触发 trace 与编码任务唤醒（供 ASRC 任务把
   “gen 校验 + 入槽”与 ISR flush 串行化）。 */
typedef struct {
    bool     committed;
    bool     dropped;
    uint32_t drop_before;
    uint16_t slot_count;
} audio_slot_push_result_t;

void audio_slot_push_samples_begin(const int16_t *src, uint16_t stereo_pair_count,
                                   audio_slot_push_result_t *result);
void audio_slot_push_samples_finish(const audio_slot_push_result_t *result);

/* HCI Flush Occurred events: incremented by the HCI event handler
   (HCI event counters), consumed by the source pump as the universal
   link-damage signal that arms the recovery kick. */
extern uint32_t usbpods_flush_occurred_count;
/* Enhanced Flush Complete (0x39) events — our manual jam-breakers; kept
   separate from flush_occurred so automatic-timer flushes are provable
   by event type alone. */
extern uint32_t usbpods_enhanced_flush_done_count;

bool check_is_streaming();

void set_bt_volume(int16_t);

uint8_t get_bt_volume();
uint8_t get_bt_volume_pct(void);
void set_bt_volume_pct(uint8_t percent);

bool get_bt_mute();

void set_usb_streaming(bool flag);

bool * get_is_bt_sink_volume_changed_ptr();

int btstack_main(int argc, const char * argv[]);

void avdtp_disconnect_and_scan(void);

void gap_start_scanning(void);

bool get_a2dp_connected_flag();

uint8_t get_cur_codec(void);     /* 0 none, 1 SBC, 2 AAC, 3 LDAC, 4 AAC-ELD, 5 LHDC */
int8_t  get_avrcp_battery(void); /* AVRCP enum 0-4, -1 = not reported */

void a2dp_source_reconnect();
void a2dp_source_main_work(void);  /* legacy no-op */
void a2dp_source_selfheal_init(void);  /* legacy no-op */
void a2dp_source_on_aap_wake(void);    /* AAP ear/wake: resume a suspended stream */
void a2dp_source_apply_eld_rate(void); /* legacy no-op (ELD is fixed 48k) */
uint16_t a2dp_source_con_handle(void); /* headset ACL handle, HCI_CON_HANDLE_INVALID = none */
void a2dp_source_note_send(uint8_t rc);      /* count/report a failed media send */
const uint8_t *a2dp_source_peer_addr(void);  /* who is ACTUALLY connected (not the
                                                dial target from the slot) */
bool radio_is_absent(void);   /* legacy CYW43 hook; always false on S31 */
uint32_t a2dp_source_live_kbps(void);  /* on-air rate of the current codec, 0 = unknown */
void bt_link_tx_power(uint16_t con_handle, int8_t dbm); /* legacy no-op on S31 */

void avdtp_source_establish_stream(void);

/** @brief 连接指定 MAC（控制台 pair 命令） */
void a2dp_source_connect_addr(const uint8_t mac[6]);

/** @brief 删除链路密钥与历史记录（控制台 forget 命令） */
void a2dp_source_forget_addr(const uint8_t mac[6]);

/** @brief 启用/禁用 AAC-LC（SBC 永远启用） */
void a2dp_source_set_aac_enabled(bool enabled);

/** @brief 启用/禁用 LDAC（下次连接生效；SBC 永远启用） */
void a2dp_source_set_ldac_enabled(bool enabled);
void a2dp_source_set_aaceld_enabled(bool enabled);
void a2dp_source_set_lhdc_enabled(bool enabled);
bool a2dp_source_set_lhdc_bitrate(uint16_t kbps);   /* 0=auto, 256/400/500/900/1000 */

/** @brief 设置 LDAC 码率 330/660/990；运行中的流由 pump tick 实时切换 */
void a2dp_source_set_ldac_quality(uint16_t kbps);

/** @brief 当前编码采样率（Hz） */
int a2dp_source_current_sample_rate(void);

uint8_t a2dp_source_current_bits(void);

/** @brief 诊断计数器 */
typedef struct {
    uint32_t nocp_packets;  /* Controller Number_Of_Completed_Packets 累计 ACL 包数 */
    uint32_t nocp_events;   /* NOCP 事件次数 */
    uint32_t can_send_events; /* AVDTP CAN_SEND_MEDIA_PACKET_NOW 事件次数 */
    uint32_t ring_drop_acl; /* VHCI RX 环丢弃 ACL 包数 */
    uint32_t ring_drop_event; /* VHCI RX 环丢弃事件数 */
} a2dp_source_tx_diag_t;

uint32_t a2dp_source_tx_packets(void);
uint32_t a2dp_source_push_drops(void);
void a2dp_source_get_tx_diag(a2dp_source_tx_diag_t *out);

/** @brief AFH Host Channel Classification（标准 HCI 0x0C3F，10 字节信道位图）。
 *  a2dp_source_console_afh_set 可在任务上下文调用：请求先占单槽再转发到
 *  BT 主线程发送；同一时刻只允许一个在途命令，重复请求返回 false。
 *  map 只在成功 Command Complete 后更新；失败/拒绝不会覆盖已生效 map。
 *  a2dp_source_get_afh_info 在临界区内快照最近 map/命令状态和远端 AFH 能力。 */
bool a2dp_source_console_afh_set(const uint8_t map[10]);
void a2dp_source_get_afh_info(uint8_t map[10], uint8_t *cmd_status, bool *sent,
                              uint8_t remote_features[8], bool *remote_valid);
/* 最近一次 USB PCM 距现在的毫秒数；无 PCM 时返回 UINT32_MAX。 */
uint32_t a2dp_source_usb_pcm_idle_ms(void);
uint32_t a2dp_source_send_failures(void);

/** @brief 扫描结果回调（在 BTstack 任务上下文调用） */
typedef void (*a2dp_source_scan_cb_t)(const uint8_t mac[6], const char *name,
                                      uint8_t cod_major);
void a2dp_source_set_scan_callback(a2dp_source_scan_cb_t callback);
void a2dp_source_read_rssi(void);   /* async: logs GAP_EVENT_RSSI_MEASUREMENT */
/* HCI Change_Connection_Packet_Type 的 EDR 位是禁止位（1=禁用）：
   set_3dh5_only -> 0x130E（BR DM1 占位 + 仅 3-DH5）；
   set_2dh5_only -> 0x230E（BR DM1 占位 + 仅 2-DH5）。
   每槽位可配置 LDAC/LHDC 包型 auto/2dh5/3dh5，显式选择覆盖默认自动规则。
   历史值 0x1000/0x2000 因 BR 位全 0 被控制器以 0x1A 拒绝。 */
void a2dp_source_set_2dh5_only(void);
void a2dp_source_set_3dh5_only(void);
/* 按当前 LHDC 采样率/码率选择上述包型（实时改码率后调用）。 */
void a2dp_source_force_packet_type(void);
bool a2dp_source_console_pkt(uint16_t types);  /* console pkt，仅接受已知安全掩码 */

/** @brief 机器可读事件回调（EVT STATE / EVT PAIR / EVT SCAN_END） */
typedef void (*a2dp_source_event_cb_t)(const char *line);
void a2dp_source_set_event_callback(a2dp_source_event_cb_t callback);

/** @brief 手动扫描：只上报 EVT SCAN，不自动连接/保存 */
void a2dp_source_scan_manual(void);

/** @brief 连接指定槽位（1..4）；已连接其他槽位时先断开 */
void a2dp_source_connect_slot(uint8_t slot);

/** @brief 把指定 MAC 配对到槽位（1..4），成功后保存槽位 */
void a2dp_source_pair_slot(uint8_t slot, const uint8_t mac[6]);

/** @brief 清空槽位并删除链路密钥 */
void a2dp_source_forget_slot(uint8_t slot);

/** @brief 用户主动断开：断开后不自动重连 */
void a2dp_source_user_disconnect(void);

void set_next_capablity_and_start_stream();

void start_led_blink();

bool get_allow_switch_slot();
void a2dp_source_switch_slot(uint8_t want);  /* handover: drop link, dial slot */
void avdtp_disconnect_keep_pairing(void);    /* user disconnect (web/console 'd') */
bool a2dp_user_dc_hold(void);  /* user disconnected — auto-redial suppressed */
void a2dp_user_dc_clear(void);
void a2dp_source_remote_bye(uint16_t handle, uint8_t reason); /* headset powered off */

void increase_vol_by_key();

void decrease_vol_by_key();

/* ---- console bridge (see console.c) -------------------------------------
   The UI lives in console.c; these are the only doors it needs into the
   A2DP source. a2dp_source_console_key() handles the advanced/debug tier
   (plus any modal it owns) and returns false for keys it does not own. */
bool a2dp_source_console_key(char cmd);
bool a2dp_source_is_playing(void);          /* stream up AND host feeding    */
bool a2dp_source_wedge_hold(void);          /* peer connects but never streams */
void a2dp_source_wedge_clear(void);         /* deliberate user connect intent  */
void a2dp_source_set_debug_mode(bool on);   /* protocol + AACP logging       */
void a2dp_source_console_disconnect(void);  /* drop the headset link         */

#endif /* USBPODS_S31_BTSTACK_AVDTP_SOURCE_H */
