//
// Created by Sean on 8/7/23.
//

#ifndef PICOW_USB_BT_AUDIO_SSP_COUNTER_H
#define PICOW_USB_BT_AUDIO_SSP_COUNTER_H

#include <stdint.h>
#include <stdbool.h>

// Slot queue constants
#define AUDIO_SLOT_COUNT_SBC   16   // SBC: 128 samples/slot, 16*2.67ms = 43ms buffer
#define AUDIO_SLOT_COUNT_AAC   16   // AAC-LC: 1024 samples/slot, 16*21.3ms = 341ms buffer
#define AUDIO_SLOT_COUNT_ELD      6 // AAC-ELD: 480 samples/slot, 6*10ms = 60ms buffer
#define AUDIO_SLOT_COUNT_ELD_320  9 // 320 kbps: bigger AUs need TX-jitter headroom — 90ms
#define AUDIO_SLOT_COUNT_ELD_GAME 4 // gaming mode: latency first — 40ms
#define AUDIO_SLOT_COUNT_LDAC  64   // LDAC: 128 samples/slot, 64*1.33ms(96k) = 85ms buffer
#define AUDIO_SLOT_COUNT_MAX   64   // pool size = max of all above. 24 sized the
                                    // pool at 96 KB for a slot shape no codec
                                    // uses (AAC 16x1024 is the real max) —
                                    // trimmed 32 KB to fund the relay AAC
                                    // decoder's configure-time heap (its
                                    // config mallocs failing surfaces as
                                    // endless LATM "decode err 0x1001").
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
void a2dp_source_main_work(void);  /* deferred FDK encoder rebuild — main loop only */
void a2dp_source_selfheal_init(void);  /* arm the suspended-stream watchdog (init) */
void a2dp_source_on_aap_wake(void);    /* AAP ear/wake: resume a suspended stream */
void a2dp_source_apply_eld_rate(void); /* live ELD bitrate change (web setting) */
uint16_t a2dp_source_con_handle(void); /* headset ACL handle, 0 = none */
void a2dp_source_note_send(uint8_t rc);      /* count/report a failed media send */
const uint8_t *a2dp_source_peer_addr(void);  /* who is ACTUALLY connected (not the
                                                dial target from the slot) */
bool radio_is_absent(void);   /* no CYW43 on this board — no Bluetooth */
uint32_t a2dp_source_live_kbps(void);  /* on-air rate of the current codec, 0 = unknown */
void bt_link_tx_power(uint16_t con_handle, int8_t dbm); /* CYW43 vendor cap */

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

/** @brief TUI 报告的 USB 源最高格式；5 秒未刷新则失效 */
void a2dp_source_set_usb_cap(uint32_t rate, uint8_t bits);
bool a2dp_source_get_usb_cap(uint32_t *rate, uint8_t *bits);
uint8_t a2dp_source_current_bits(void);

/** @brief 诊断计数器 */
uint32_t a2dp_source_tx_packets(void);
uint32_t a2dp_source_push_drops(void);
uint32_t a2dp_source_send_failures(void);

/** @brief 扫描结果回调（在 BTstack 任务上下文调用） */
typedef void (*a2dp_source_scan_cb_t)(const uint8_t mac[6], const char *name,
                                      uint8_t cod_major);
void a2dp_source_set_scan_callback(a2dp_source_scan_cb_t callback);
void a2dp_source_read_rssi(void);   /* async: logs GAP_EVENT_RSSI_MEASUREMENT */
void a2dp_source_force_2dh5(void);  /* LDAC/high-rate media packet type */
void a2dp_source_force_3dh5(void);  /* LHDC 1000 on 192k */
void a2dp_source_console_pkt(uint16_t types);  /* console pkt，走 BT 主线程 */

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

#endif //PICOW_USB_BT_AUDIO_SSP_COUNTER_H
