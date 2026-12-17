/**
 * @file btstack_avdtp_source.c
 * @brief S31 A2DP Source 引擎
 *
 * 负责 PCM slot、发送泵、AVDTP 协商、codec registry、四槽位和 AVRCP。
 * Controller、BTstack、全部编码任务（SBC/AAC/AAC-ELD/LDAC/LHDC）与硬件 ASRC
 * 在 CPU1；USB、控制台、设置和 LED 在 CPU0。
 */

#include "btstack_config.h"
#include "service/log/usbpods_log.h"

#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "service/system/audio_trace.h"
#include "btstack.h"
#include "btstack_avdtp_source.h"
#include "a2dp_internal.h"
#include "hci.h"
#include "l2cap.h"
#include "classic/avdtp_source.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "esp_system.h"
#include "freertos/task.h"

#include "btstack_tlv.h"
#include "classic/btstack_link_key_db_tlv.h"
#include "hci_dump.h"
#include "hci_dump_embedded_stdout.h"

#include "a2dp_engine.h"
#include "codec/codec.h"
#include "codec/codec_fdk.h"
#include "codec/codec_pkt_pool.h"

#include "bsp/led_mode.h"
#include "device/usb/uac2.h"
#include "service/settings/bt_volume.h"
#include "service/settings/pair_slots.h"
#include "service/settings/settings.h"
#include "service/settings/tx_power.h"
#include "service/mode/bt_core_mode.h"
#include "usbpods_asrc.h"

/* ==================== 全局状态（a2dp_engine.h 约定） ==================== */

a2dp_media_sending_context_t media_tracker;
remote_sep_entry_t           remote_seps[AVDTP_MAX_SEP_NUM];
uint16_t                     num_remote_seps;
uint8_t                      selected_remote_sep_index;
a2dp_stream_context_t        sc;

uint16_t media_codec_config_len;
uint8_t  media_codec_config_data[AVDTP_MAX_MEDIA_CODEC_CONFIG_LEN];

_Atomic uint8_t cur_codec;
uint8_t  audio_timer_interval = 5;
uint16_t acc_num_simples      = 128;
uint16_t rtp_samples_per_frame = 128;

uint32_t      src_tx_pkts;
uint32_t      src_send_fails;
bool          src_proto_log;
static volatile uint32_t s_can_send_events;

/* AFH Host Channel Classification（标准 HCI 0x0C3F，10 字节信道位图）。
   耳机不需要特殊支持；本命令设置的是本地 Controller 的 host 分类，
   由 master 在 LMP 中下发 AFH 信道图。默认全信道允许，只有显式设置
   才改变控制器偏好。 */
static const hci_cmd_t s_hci_set_afh_host_classification = { 0x0C3FU, "HHHHH" };
static portMUX_TYPE s_afh_mux = portMUX_INITIALIZER_UNLOCKED;
static uint8_t s_afh_host_map[10] = {
    0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0x7FU
};
static uint8_t s_afh_inflight_map[10];
static uint8_t s_afh_req_map[10];
static bool s_afh_host_map_sent;
static bool s_afh_in_flight;
static bool s_afh_req_pending;
static uint8_t s_afh_cmd_status = 0xFFU;
static uint8_t s_remote_features[8];
static bool s_remote_features_valid;
static uint16_t s_remote_features_handle;

static void afh_note_command_status(uint8_t status, bool complete);
static void afh_clear_remote_features(void);

extern uint32_t hci_transport_esp32_vhci_get_nocp_packets(void);
extern uint32_t hci_transport_esp32_vhci_get_nocp_events(void);
extern uint32_t hci_transport_esp32_vhci_get_ring_drop_acl(void);
extern uint32_t hci_transport_esp32_vhci_get_ring_drop_event(void);

uint32_t src_full_bitrate;
uint8_t  src_vbr_mode;
bool     finish_setup_aac;
uint8_t  aac_audio_timer_interval = 5;

uint32_t usbpods_flush_occurred_count;
uint32_t usbpods_enhanced_flush_done_count;

#ifdef HAVE_AAC_FDK
HANDLE_AACENCODER handleAAC;
AACENC_InfoStruct aacinf;
static SemaphoreHandle_t s_fdk_lock;

void codec_fdk_lock_init(void)
{
    if (s_fdk_lock == NULL)
    {
        s_fdk_lock = xSemaphoreCreateMutex();
    }
}

void codec_fdk_lock(void)
{
    if (s_fdk_lock != NULL)
    {
        (void)xSemaphoreTake(s_fdk_lock, portMAX_DELAY);
    }
}

void codec_fdk_unlock(void)
{
    if (s_fdk_lock != NULL)
    {
        (void)xSemaphoreGive(s_fdk_lock);
    }
}
#endif

/* ==================== 本地状态 ==================== */

static _Atomic int       s_current_sample_rate = 48000;
static _Atomic bool      s_usb_streaming;
static _Atomic uint32_t  s_last_usb_pcm_ms;      /* 任意 USB PCM 活动（wake poll） */
static _Atomic uint32_t  s_last_usb_pcm_ok_ms;   /* 真正进入 slot 的 PCM（静音判定） */
_Atomic bool             s_streaming;
static volatile bool     s_connected;
static volatile bool     s_avrcp_volume_changed;
static volatile bool     s_muted;
static uint16_t          s_con_handle = HCI_CON_HANDLE_INVALID;
static bd_addr_t         s_peer_addr;
static uint8_t           s_remote_caps;   /* PAIR_CAPS_* seen on this link */

static void save_remote_caps(void)
{
    if (s_remote_caps == 0U)
    {
        return;
    }
    const int slot = pair_slots_find_by_mac(s_peer_addr);
    if (slot > 0)
    {
        pair_slots_caps_set((uint8_t)slot, s_remote_caps);
    }
}

/* 每副耳机独立保存编码开关/码率/TX。建立 ACL 前把目标槽位的配置
   加载到全局 codec 选择与控制器 TX 默认值，后续 codec 协商直接使用。 */
static void apply_slot_audio_cfg(const uint8_t mac[6])
{
    const int slot = pair_slots_find_by_mac(mac);
    if (slot <= 0)
    {
        return;
    }
    pair_slot_audio_t cfg;
    if (!pair_slots_audio_get((uint8_t)slot, &cfg))
    {
        return;
    }
    bool changed = false;
    settings_lock();
    if (settings()->codec_dis != cfg.codec_dis ||
        settings()->ldac_quality != cfg.ldac_quality ||
        settings()->lhdc_rate != cfg.lhdc_rate)
    {
        settings()->codec_dis    = cfg.codec_dis;
        settings()->ldac_quality = cfg.ldac_quality;
        settings()->lhdc_rate    = cfg.lhdc_rate;
        changed = true;
    }
    settings_unlock();
    if (changed)
    {
        settings_mark_dirty();
    }
    if (cfg.tx_mode == 0U)
    {
        tx_power_set_auto();
    }
    else
    {
        (void)tx_power_set_dbm(cfg.tx_dbm);
    }
    ULOG_LITE("slot %d audio cfg: codec_dis=0x%02x ldac=%u pkt=%u lhdc=%u pkt=%u tx=%s%d\n",
           slot, cfg.codec_dis, cfg.ldac_quality, cfg.ldac_pkt,
           cfg.lhdc_rate, cfg.lhdc_pkt,
           cfg.tx_mode == 0U ? "auto" : "", cfg.tx_mode == 0U ? 0 : cfg.tx_dbm);
}
static bd_addr_t         s_scan_peer;
static bool              s_scan_peer_valid;
static uint8_t           s_caps_index;
static uint8_t           s_avrcp_retries;
static bool              s_avrcp_pending;
static uint32_t          s_last_avrcp_op_ms;
static uint32_t          s_avrcp_release_win_ms;
static uint16_t          s_avrcp_release_count;

static btstack_packet_callback_registration_t s_hci_cb;
static a2dp_source_scan_cb_t                  s_scan_cb;
static btstack_timer_source_t                 s_avdtp_retry_timer;
static btstack_timer_source_t                 s_rescan_timer;
static btstack_timer_source_t                 s_acl_settle_timer;
static btstack_timer_source_t                 s_enc_probe_timer;
static btstack_timer_source_t                 s_wake_timer;
static btstack_timer_source_t                 s_avrcp_retry_timer;
static btstack_timer_source_t                 s_avrcp_delay_timer;
static btstack_timer_source_t                 s_boot_timer;
static bd_addr_t                              s_boot_peer;
static bool                                   s_boot_retry_active;
static uint8_t                                s_boot_retries;
static void boot_connect_handler(btstack_timer_source_t *ts);
static uint32_t                               s_last_start_attempt_ms;
static volatile bool                          s_stream_start_pending;
static uint8_t                                s_rejected_codec_mask;  /* 本次连接中被对端拒绝的编码 */
static uint8_t                                s_open_retries;
static uint8_t                                s_start_reject_retries;
static btstack_timer_source_t                 s_open_retry_timer;
static btstack_timer_source_t                 s_start_retry_timer;
static btstack_timer_source_t                 s_media_reopen_timer;
static btstack_timer_source_t                 s_media_open_timer;
static volatile bool                          s_media_open_pending;
static uint8_t                                s_media_open_failures;
static bool                                   s_pkt_type_forced;
static bool                                   s_auth_done;
static bool                                   s_avdtp_retry_sent;
static bool                                   s_security_pending;
static bool                                   s_bonding;
static bool                                   s_pending_avdtp_after_bonding;
static uint8_t                                s_sdp_retries;

/* ---- 4 槽位配对/切换 ---- */
static bool                   s_manual_scan;
/* BTstack 配置为单 HCI 连接池（MAX_NR_HCI_CONNECTIONS=1）。HCI Create
   Connection 已提交、尚未收到 Connection Complete 时，连接对象占用该池；
   此时再发新的 Create Connection 对另一地址会返回 0x56
   (BTSTACK_MEMORY_ALLOC_FAILED)。slot_connect_handler 等待该标志清除。 */
static bool                   s_connect_pending;
static uint8_t                s_pending_slot;          /* 1..4, 0 = none */
static uint8_t                s_pair_slot;             /* 1..4, 0 = none */
static uint8_t                s_pair_mac[6];
static char                   s_pair_name[PAIR_SLOT_NAME_LEN];
static bool                   s_user_disconnect;
static bool                   s_pair_wait_disconnect;
static uint8_t                s_slot_reconnect_attempts;
static uint8_t                s_slot_wait_retries;
static btstack_timer_source_t s_slot_timer;
static btstack_timer_source_t s_pair_timer;
static btstack_timer_source_t s_pair_retry_timer;
static btstack_timer_source_t s_rate_resync_timer;
static btstack_timer_source_t s_usb_stop_timer;
static btstack_timer_source_t s_pkt_type_timer;
static void pkt_type_timer_handler(btstack_timer_source_t *ts);
static bool                   s_rate_resync_active;
static void slot_connect_handler(btstack_timer_source_t *ts);
static void pair_connect_handler(btstack_timer_source_t *ts);
static void pair_retry_handler(btstack_timer_source_t *ts);
static void pair_timeout_handler(btstack_timer_source_t *ts);
static void rate_resync_handler(btstack_timer_source_t *ts);
static void start_retry_handler(btstack_timer_source_t *ts);

/* 取消所有属于当前链路的一次性定时器/标志。新链路建立、旧链路释放
   或主动断开时调用，避免旧媒体 reopen/rate resync/USB stop 等回调在
   新连接上误触发。槽位/配对/开机重连定时器不在此列。 */
static void cancel_link_timers(void)
{
    btstack_run_loop_remove_timer(&s_media_reopen_timer);
    btstack_run_loop_remove_timer(&s_rate_resync_timer);
    btstack_run_loop_remove_timer(&s_usb_stop_timer);
    btstack_run_loop_remove_timer(&s_avdtp_retry_timer);
    btstack_run_loop_remove_timer(&s_avrcp_retry_timer);
    btstack_run_loop_remove_timer(&s_avrcp_delay_timer);
    btstack_run_loop_remove_timer(&s_enc_probe_timer);
    btstack_run_loop_remove_timer(&s_open_retry_timer);
    btstack_run_loop_remove_timer(&s_start_retry_timer);
    btstack_run_loop_remove_timer(&s_media_open_timer);
    btstack_run_loop_remove_timer(&s_pkt_type_timer);
    btstack_run_loop_remove_timer(&s_acl_settle_timer);
    s_rate_resync_active = false;
    s_media_open_pending = false;
    s_avdtp_retry_sent   = false;
    s_avrcp_pending      = false;
}

/* 主动断链/重拨/切槽前立即停泵并清空预编码包和 PCM slot，防止 tear
   down 期间 USB 继续生产、编码器填满包队列、slot 池持续丢样。 */
static void audio_link_quiesce(const char *reason)
{
    const bool was_streaming = s_streaming;
    cancel_link_timers();
    audio_pump_stop();
    usbpods_asrc_flush();
    if (was_streaming)
    {
        ULOG_LITE("A2DP: quiesce (%s)\n", reason);
    }
    const codec_ops_t *ops = codec_by_id(cur_codec);
    if (ops != NULL && ops->flush != NULL)
    {
        ops->flush();
    }
    audio_slot_request_flush(false);
    s_stream_start_pending = false;
}

static uint8_t s_start_cmd_retries;

/* 统一发起 AVDTP START：记录返回值并处理立即错误。失败时不留下
   s_stream_start_pending=true 卡住后续 wake 重试（旧逻辑会等 3 s 超时
   再加 2 s 冷却）。 */
static int request_stream_start(const char *why)
{
    const uint32_t now = btstack_run_loop_get_time_ms();
    if (!s_connected || s_streaming || media_tracker.avdtp_cid == 0U ||
        media_tracker.local_seid == 0U)
    {
        s_last_start_attempt_ms = now;
        return -1;
    }
    if (s_stream_start_pending)
    {
        return 0;   /* START 请求已在途，避免重复发起 */
    }
    s_last_start_attempt_ms = now;
    const int rc = avdtp_source_start_stream(media_tracker.avdtp_cid,
                                             media_tracker.local_seid);
    audio_trace_add(AUDIO_TRACE_AVDTP_START, cur_codec,
                    (uint32_t)(rc & 0xFFFF), (uint32_t)(now & 0xFFFF));
    if (rc == 0)
    {
        s_stream_start_pending = true;
        s_start_cmd_retries = 0U;
        btstack_run_loop_remove_timer(&s_start_retry_timer);
    }
    else
    {
        s_stream_start_pending = false;
        ULOG_LITE("A2DP: start request failed rc=%d (%s)\n", rc, why);
        if (s_start_cmd_retries < 5U)
        {
            ++s_start_cmd_retries;
            btstack_run_loop_remove_timer(&s_start_retry_timer);
            btstack_run_loop_set_timer_handler(&s_start_retry_timer,
                                               start_retry_handler);
            btstack_run_loop_set_timer(&s_start_retry_timer, 300);
            btstack_run_loop_add_timer(&s_start_retry_timer);
        }
    }
    return rc;
}

static const char *codec_label(uint8_t id)
{
    switch (id)
    {
        case CODEC_ID_SBC:    return "SBC";
        case CODEC_ID_AAC:    return "AAC";
        case CODEC_ID_LDAC:   return "LDAC";
        case CODEC_ID_LHDC:   return "LHDC";
        case CODEC_ID_AACELD: return "AAC-ELD";
        default:              return "none";
    }
}

void emit_state(const char *state)
{
    /* 防御：仍有 ACL/编码状态时不能对外报 idle（旧路径可能在切槽/forget
       等竞态里误报，导致 WebUI/TUI 显示“空闲 槽位 N 编码”）。 */
    if (strcmp(state, "idle") == 0 && s_con_handle != HCI_CON_HANDLE_INVALID)
    {
        ULOG_LITE("emit_state: suppress idle while handle 0x%04x active\n",
                  (unsigned)s_con_handle);
        state = s_streaming ? "connected" : "connecting";
    }
    char mac[18];
    if (s_con_handle != HCI_CON_HANDLE_INVALID)
    {
        snprintf(mac, sizeof(mac), "%02X:%02X:%02X:%02X:%02X:%02X",
                 s_peer_addr[0], s_peer_addr[1], s_peer_addr[2],
                 s_peer_addr[3], s_peer_addr[4], s_peer_addr[5]);
    }
    else
    {
        mac[0] = '\0';
    }
    emit_event("EVT STATE state=%s slot=%u mac=%s codec=%s vol=%u",
               state, (unsigned)pair_slots_cur(), mac,
               codec_label(s_con_handle != HCI_CON_HANDLE_INVALID ? cur_codec : 0U),
               (unsigned)media_tracker.volume);
}

/* dedicated bonding 内部会调用 gap_drop_link_key_for_bd_addr()，把我们的
   link key 删掉；但耳机侧的 key 删不掉，随后认证必然 0x05。这里包一层
   只读 link key DB：delete 变 no-op，显式 forget 才直接调 TLV 删除。 */
static const btstack_link_key_db_t *s_tlv_link_key_db;
static btstack_link_key_db_t        s_link_key_db_wrap;

static void link_key_db_delete_noop(bd_addr_t addr)
{
    (void)addr;
}

/* 临时诊断：打印控制器要走的 link key 类型，判断是否走的 Secure Connections
   （P-256）路径。type 取值见 link_key_type_t。 */
static int link_key_db_get_logged(bd_addr_t addr, link_key_t link_key, link_key_type_t *type)
{
    int found = 0;
    if (s_tlv_link_key_db != NULL && s_tlv_link_key_db->get_link_key != NULL)
    {
        found = s_tlv_link_key_db->get_link_key(addr, link_key, type);
    }
    return found;
}

static uint8_t s_sdp_a2dp_buf[150];
static uint8_t s_sdp_avrcp_tg_buf[150];
static uint8_t s_sdp_avrcp_ct_buf[150];

/* USB UAC2 RX -> slot 池。16-bit 编码（SBC/AAC/AAC-ELD）把任意主机 rate
   在 ISR 里线性插值重采样到 codec rate；24-bit 主机 PCM 先截成 S16。
   24-bit 编码（LDAC/LHDC）要求主机 rate 与 codec 一致，不匹配时由
   usbpods_usb_format_changed 触发链路重连对齐。 */
static int16_t  s_rs_prev[2];
static bool     s_rs_have_prev;
static uint32_t s_rs_phase;       /* Q16，当前输出在 prev..cur 内的位置 */
static uint32_t s_rs_step;        /* Q16，每个输出前进的输入帧数 */
static uint32_t s_rs_in_rate;
static uint32_t s_rs_out_rate;
static bool     s_hw_asrc_active;

static void usb_rs_reset(uint32_t in_rate, uint32_t out_rate)
{
    s_rs_prev[0] = 0;
    s_rs_prev[1] = 0;
    s_rs_have_prev = false;
    s_rs_phase = 0U;
    s_rs_in_rate = in_rate;
    s_rs_out_rate = out_rate;
    /* 64 位计算：96k/88.2k 的 (rate << 16) 会超过 32 位。 */
    s_rs_step = (uint32_t)(((uint64_t)in_rate << 16) / out_rate);
    if (s_rs_step == 0U)
    {
        s_rs_step = 0x10000U;
    }
}

static void usb_push_s16_resampled(const int16_t *pcm, size_t frames,
                                   uint32_t usb_rate)
{
    const uint32_t out_rate = (uint32_t)s_current_sample_rate;
    if (out_rate == 0U || usb_rate == 0U || usb_rate == out_rate)
    {
        if (s_hw_asrc_active)
        {
            usbpods_asrc_flush();
            s_hw_asrc_active = false;
        }
        audio_slot_push_samples(pcm, (uint16_t)(frames > 0xFFFFU ? 0xFFFFU : frames));
        return;
    }
    /* S31 ASRC 硬件：只支持 8/16/24/32/44.1/48k、16-bit、双声道。
       44.1/48k 及 16/32k 的组合走硬件；88.2/96k 仍由下方线性插值兜底。 */
    if (usbpods_asrc_supported(usb_rate, out_rate))
    {
        if (!s_hw_asrc_active)
        {
            usbpods_asrc_flush();
            s_hw_asrc_active = true;
        }
        usbpods_asrc_push_s16(pcm, frames, usb_rate, out_rate);
        return;
    }
    if (s_hw_asrc_active)
    {
        usbpods_asrc_flush();
        s_hw_asrc_active = false;
    }
    if (s_rs_in_rate != usb_rate || s_rs_out_rate != out_rate)
    {
        usb_rs_reset(usb_rate, out_rate);
    }

    /* 128 对（512 B）为一块，保持 USB ISR 栈占用较小；插值用 64 位
       中间量，避免 |ul|*phase 在 32 位有符号运算中溢出。 */
    int16_t out[128U * 2U];
    size_t pos = 0U;
    for (size_t i = 0U; i < frames; ++i)
    {
        const int16_t cur_l = pcm[2U * i];
        const int16_t cur_r = pcm[2U * i + 1U];
        if (!s_rs_have_prev)
        {
            s_rs_prev[0] = cur_l;
            s_rs_prev[1] = cur_r;
            s_rs_have_prev = true;
            continue;
        }
        while (s_rs_phase < 0x10000U)
        {
            const int32_t ul = (int32_t)cur_l - (int32_t)s_rs_prev[0];
            const int32_t ur = (int32_t)cur_r - (int32_t)s_rs_prev[1];
            const int64_t l = (int64_t)s_rs_prev[0] +
                              (((int64_t)ul * (int64_t)s_rs_phase) >> 16);
            const int64_t r = (int64_t)s_rs_prev[1] +
                              (((int64_t)ur * (int64_t)s_rs_phase) >> 16);
            out[2U * pos]     = (int16_t)l;
            out[2U * pos + 1U] = (int16_t)r;
            ++pos;
            s_rs_phase += s_rs_step;
            if (pos >= 128U)
            {
                audio_slot_push_samples(out, (uint16_t)pos);
                pos = 0U;
            }
        }
        s_rs_phase -= 0x10000U;
        s_rs_prev[0] = cur_l;
        s_rs_prev[1] = cur_r;
    }
    if (pos > 0U)
    {
        audio_slot_push_samples(out, (uint16_t)pos);
    }
}

/* 24-bit codec slot（LDAC/LHDC）遇到 16-bit USB alt：把 S16 左对齐扩展成
   S24（低 8 位补 0），并逐块推入 24-bit slot。这样主机忽略 USBREQ 或
   用户选错 alt 时也不会完全无声；采样率不一致仍由 format_changed 重连。 */
static void usb_push_s16_to_s24_slots(const int16_t *pcm, size_t frames)
{
    uint8_t tmp[32U * 6U];
    size_t i = 0U;
    while (i < frames)
    {
        const size_t n = (frames - i < 32U) ? (frames - i) : 32U;
        for (size_t k = 0U; k < n; ++k)
        {
            const int16_t l = pcm[2U * (i + k)];
            const int16_t r = pcm[2U * (i + k) + 1U];
            tmp[6U * k + 0U] = 0U;
            tmp[6U * k + 1U] = (uint8_t)((uint16_t)l & 0xFFU);
            tmp[6U * k + 2U] = (uint8_t)((uint16_t)l >> 8);
            tmp[6U * k + 3U] = 0U;
            tmp[6U * k + 4U] = (uint8_t)((uint16_t)r & 0xFFU);
            tmp[6U * k + 5U] = (uint8_t)((uint16_t)r >> 8);
        }
        audio_slot_push_samples_s24(tmp, (uint16_t)n);
        i += n;
    }
}

uint32_t a2dp_source_usb_pcm_idle_ms(void)
{
    const uint32_t last = s_last_usb_pcm_ok_ms;
    if (last == 0U)
    {
        return UINT32_MAX;
    }
    return btstack_run_loop_get_time_ms() - last;
}

void usbpods_usb_pcm_rx(const int16_t *pcm, size_t frames)
{
    if (pcm == NULL || frames == 0U || cur_codec == CODEC_ID_NONE)
    {
        return;
    }
    /* 先更新时间戳供 usb_wake_poll 判断“主机正在送 PCM”；A2DP 尚未
       STREAMING（含 SUSPEND 期间）时不再向 slot 池生产数据，避免无意义
       拷贝、丢样计数和编码任务唤醒。 */
    const uint32_t now_ms = btstack_run_loop_get_time_ms();
    s_last_usb_pcm_ms = now_ms;
    if (!atomic_load(&s_streaming) || usb_audio_is_muted())
    {
        return;
    }

    uint32_t usb_rate = 0U;
    uint8_t  usb_bits = 0U;
    usb_audio_get_format(&usb_rate, &usb_bits, NULL);
    if (usb_bits >= 24U)
    {
        return;   /* 24-bit 由 s24 回调处理 */
    }
    if (audio_slot_is_24bit())
    {
        if (usb_rate == (uint32_t)s_current_sample_rate)
        {
            usb_push_s16_to_s24_slots(pcm, frames);
            s_last_usb_pcm_ok_ms = now_ms;
        }
        return;
    }
    usb_push_s16_resampled(pcm, frames, usb_rate);
    s_last_usb_pcm_ok_ms = now_ms;
}

void usbpods_usb_pcm_rx_s24(const uint8_t *pcm, size_t frames)
{
    if (pcm == NULL || frames == 0U || cur_codec == CODEC_ID_NONE)
    {
        return;
    }
    /* 同 s16 路径：仅在 A2DP 真正 streaming 时生产 slot。 */
    const uint32_t now_ms = btstack_run_loop_get_time_ms();
    s_last_usb_pcm_ms = now_ms;
    if (!atomic_load(&s_streaming) || usb_audio_is_muted())
    {
        return;
    }

    uint32_t usb_rate = 0U;
    uint8_t  usb_bits = 0U;
    usb_audio_get_format(&usb_rate, &usb_bits, NULL);
    if (usb_bits != 24U)
    {
        return;
    }
    if (audio_slot_is_24bit())
    {
        if (usb_rate == (uint32_t)s_current_sample_rate)
        {
            audio_slot_push_samples_s24(pcm, (uint16_t)(frames > 0xFFFFU ? 0xFFFFU : frames));
            s_last_usb_pcm_ok_ms = now_ms;
        }
        return;
    }

    /* 16-bit codec：24-bit 截成 S16，再按 codec rate 重采样。 */
    int16_t conv[64U * 2U];
    size_t i = 0U;
    while (i < frames)
    {
        const size_t n = (frames - i < 64U) ? (frames - i) : 64U;
        for (size_t k = 0U; k < n; ++k)
        {
            const uint8_t *q = &pcm[6U * (i + k)];
            conv[2U * k]     = (int16_t)((uint16_t)q[1] | ((uint16_t)q[2] << 8));
            conv[2U * k + 1U] = (int16_t)((uint16_t)q[4] | ((uint16_t)q[5] << 8));
        }
        usb_push_s16_resampled(conv, n, usb_rate);
        i += n;
    }
    s_last_usb_pcm_ok_ms = now_ms;
}

void a2dp_source_queue_jitter(uint8_t ms)
{
    (void)ms;
}

/* ==================== FDK-AAC 编码（AAC-LC） ==================== */

#ifdef HAVE_AAC_FDK

void codec_fdk_release(void)
{
    codec_fdk_lock();
    if (handleAAC != NULL)
    {
        aacEncClose(&handleAAC);
        handleAAC = NULL;
    }
    codec_fdk_unlock();
}

int codec_fdk_fill(a2dp_media_sending_context_t *context)
{
    codec_fdk_lock();
    if (handleAAC == NULL || aacinf.inputChannels == 0 ||
        context->codec_ready_to_send != 0U)
    {
        codec_fdk_unlock();
        return 0;
    }

    const unsigned samples_per_au = acc_num_simples;
    const unsigned required_samples = samples_per_au * (unsigned)aacinf.inputChannels;

    if (context->samples_ready < samples_per_au)
    {
        codec_fdk_unlock();
        return 0;
    }
    const int max_payload =
        (context->max_media_payload_size > 0 &&
         context->max_media_payload_size <= (int)sizeof(context->codec_storage))
            ? context->max_media_payload_size
            : (int)sizeof(context->codec_storage);
    const int storage_used = (int)context->codec_storage_count;
    const int max_au = (aacinf.maxOutBufBytes > 0)
                           ? (int)aacinf.maxOutBufBytes
                           : (max_payload / 2);
    /* 保守按编码器最大 AU 预留空间，避免把多个 AU 追加到超过媒体 payload。 */
    if (max_au <= 0 || max_au > max_payload ||
        storage_used < 0 || max_payload - storage_used < max_au)
    {
        codec_fdk_unlock();
        return 0;
    }

    uint8_t slot_idx;
    if (!audio_slot_pop(&slot_idx))
    {
        codec_fdk_unlock();
        return 0;
    }

    AACENC_BufDesc in_buf  = {0};
    AACENC_BufDesc out_buf = {0};
    AACENC_InArgs  in_args = {0};
    AACENC_OutArgs out_args = {0};

    int    in_identifier  = IN_AUDIO_DATA;
    int    in_size        = (int)(required_samples * sizeof(int16_t));
    int    in_elem_size   = 2;
    int    out_identifier = OUT_BITSTREAM_DATA;
    int    out_size       = max_payload - (int)context->codec_storage_count;
    int    out_elem_size  = 1;
    void  *in_ptr         = audio_slot_data(slot_idx);
    void  *out_ptr        = &context->codec_storage[context->codec_storage_count];

    in_buf.numBufs           = 1;
    in_buf.bufs              = &in_ptr;
    in_buf.bufferIdentifiers = &in_identifier;
    in_buf.bufSizes          = &in_size;
    in_buf.bufElSizes        = &in_elem_size;

    out_buf.numBufs           = 1;
    out_buf.bufs              = &out_ptr;
    out_buf.bufferIdentifiers = &out_identifier;
    out_buf.bufSizes          = &out_size;
    out_buf.bufElSizes        = &out_elem_size;

    in_args.numInSamples = (INT)required_samples;

    const AACENC_ERROR err = aacEncEncode(handleAAC, &in_buf, &out_buf, &in_args, &out_args);
    audio_slot_release(slot_idx);
    codec_fdk_unlock();

    if (err != AACENC_OK || out_args.numOutBytes <= 0 ||
        out_args.numOutBytes > out_size)
    {
        ULOG_LITE("AAC: aacEncEncode failed %d / out %d\n",
                  (int)err, (int)out_args.numOutBytes);
        return 0;
    }

    context->codec_storage_count += (uint16_t)out_args.numOutBytes;
    context->codec_num_frames++;
    context->samples_ready -= samples_per_au;
    return (int)samples_per_au;
}

#endif /* HAVE_AAC_FDK */

/* ==================== 采样率 / 音量 ==================== */

void configure_sample_rate(int sampling_frequency)
{
    s_current_sample_rate = sampling_frequency;
    sc.sampling_frequency = (uint32_t)sampling_frequency;
}

int get_current_sample_rate(void)
{
    return s_current_sample_rate;
}


void set_current_sample_rate(int hz)
{
    s_current_sample_rate = hz;
    sc.sampling_frequency = (uint32_t)hz;
}

void set_usb_sw_gain_pct(uint8_t pct)
{
    (void)pct;
}

void set_bt_volume(int16_t val)
{
    if (!bt_on_main_thread()) { (void)bt_post_volume(val); return; }
    uint8_t volume = (val < 0) ? 0U : (val > 127 ? 127U : (uint8_t)val);
    media_tracker.volume = volume;
    usb_audio_set_host_volume(volume);
    if (media_tracker.avrcp_cid != 0U)
    {
        avrcp_controller_set_absolute_volume(media_tracker.avrcp_cid, volume);
    }
}

uint8_t get_bt_volume(void)
{
    return media_tracker.volume;
}

uint8_t get_bt_volume_pct(void)
{
    return (uint8_t)(((uint16_t)media_tracker.volume * 100U + 63U) / 127U);
}

void set_bt_volume_pct(uint8_t percent)
{
    if (percent > 100U) percent = 100U;
    set_bt_volume((int16_t)(((uint16_t)percent * 127U + 50U) / 100U));
}

bool get_bt_mute(void)
{
    return s_muted;
}

bool *get_is_bt_sink_volume_changed_ptr(void)
{
    return (bool *)&s_avrcp_volume_changed;
}

void set_usb_streaming(bool flag)
{
    s_usb_streaming = flag;
    if (!flag)
    {
        audio_slot_request_flush(false);
    }
}

bool check_is_streaming(void)
{
    return s_streaming;
}

bool get_a2dp_connected_flag(void)
{
    return s_connected;
}

uint8_t get_cur_codec(void)
{
    return cur_codec;
}

int8_t get_avrcp_battery(void)
{
    return -1;
}

uint16_t a2dp_source_con_handle(void)
{
    return s_con_handle;
}

const uint8_t *a2dp_source_peer_addr(void)
{
    return s_peer_addr;
}


uint32_t a2dp_source_live_kbps(void)
{
    if (cur_codec == CODEC_ID_SBC)
    {
        return 328U; /* 48 kHz joint stereo 的典型值，仅诊断用 */
    }
    return 0U;
}

bool radio_is_absent(void)
{
    return false;
}

void bt_link_tx_power(uint16_t con_handle, int8_t dbm)
{
    (void)con_handle;
    (void)dbm;
}

uint32_t get_vendor_id(const uint8_t *codec_info)
{
    /* A2DP vendor ID: 4 bytes little-endian (Sony LDAC = 0x0000012D). */
    return (uint32_t)codec_info[0] |
           ((uint32_t)codec_info[1] << 8) |
           ((uint32_t)codec_info[2] << 16) |
           ((uint32_t)codec_info[3] << 24);
}

uint16_t get_codec_id(const uint8_t *codec_info)
{
    /* Codec ID follows the 4-byte vendor ID, little-endian (LDAC = 0x00AA). */
    return (uint16_t)((uint16_t)codec_info[4] | ((uint16_t)codec_info[5] << 8));
}

/* ==================== SBC 选择 ==================== */

static int find_remote_seid(uint8_t seid)
{
    for (uint16_t i = 0U; i < num_remote_seps; ++i)
    {
        if (remote_seps[i].sep.seid == seid)
        {
            return (int)i;
        }
    }
    return -1;
}

void set_next_capablity_and_start_stream(void)
{
    /* The shared codec packet pool is exclusive.  This function is also
       used for media reopen and SET_CONFIGURATION-reject fallback, where
       the old encoder task may still be alive and still own the pool.
       Release it before selecting a different codec; release() is
       idempotent and also clears any partial configuration. */
    const uint8_t prev_codec = cur_codec;
    if (prev_codec != CODEC_ID_NONE)
    {
        const codec_ops_t *old_ops = codec_by_id(prev_codec);
        if (old_ops != NULL && old_ops->release != NULL)
        {
            old_ops->release();
        }
        cur_codec = CODEC_ID_NONE;
    }

    for (int i = 0; codec_registry[i] != NULL; ++i)
    {
        const codec_ops_t *ops = codec_registry[i];

        if (!codec_enabled(ops->id))
        {
            continue;
        }
        if (s_rejected_codec_mask & (uint8_t)(1U << ops->id))
        {
            continue;   /* 本次连接中已被对端拒绝 */
        }
        if (ops->available != NULL && !ops->available())
        {
            continue;
        }

        cur_codec = ops->id;
        if (ops->configure != NULL && ops->configure() == 0U)
        {
            return;
        }

        /* configure() failed.  Release any partial state before trying the
           next codec so the pool cannot stay owned by a failed attempt. */
        const codec_ops_t *failed_ops = codec_by_id(ops->id);
        if (failed_ops != NULL && failed_ops->release != NULL)
        {
            failed_ops->release();
        }
        cur_codec = CODEC_ID_NONE;
    }

    cur_codec = CODEC_ID_NONE;
    codec_pkt_pool_reclaim_orphan();
    ULOG_LITE("A2DP: no usable codec for this peer\n");
    emit_event("EVT A2DP no-codec");
}

void avdtp_source_establish_stream(void)
{
    if (s_peer_addr[0] != 0U)
    {
        avdtp_source_connect(s_peer_addr, &media_tracker.avdtp_cid);
    }
}

void a2dp_source_connect_addr(const uint8_t mac[6])
{
    if (!bt_on_main_thread()) { (void)bt_post_mac(BT_CMD_CONNECT_ADDR, mac); return; }
    if (s_con_handle != HCI_CON_HANDLE_INVALID)
    {
        /* 仍有活动 ACL：不能覆盖 s_peer_addr/media_tracker，否则旧链路
           的断开/重连事件会串到新目标上。先显式断开再重拨。 */
        ULOG_LITE("connect_addr ignored: ACL 0x%04x active\n", s_con_handle);
        return;
    }
    if (s_connect_pending)
    {
        /* 已有 Create Connection 在途：等 Connection Complete 释放
           唯一连接池后再发，否则 BTstack 返回 0x56。 */
        ULOG_LITE("create_connection already pending — defer\n");
        return;
    }
    memcpy(s_peer_addr, mac, sizeof(bd_addr_t));
    memcpy(s_scan_peer, mac, sizeof(bd_addr_t));
    s_scan_peer_valid = true;
    gap_inquiry_stop();
    s_bonding                     = false;
    s_pending_avdtp_after_bonding = false;
    s_security_pending            = false;
    s_auth_done                   = false;
    s_avdtp_retry_sent            = false;
    s_sdp_retries                 = 0U;
    s_start_reject_retries        = 0U;
    media_tracker.avdtp_cid       = 0U;
    apply_slot_audio_cfg(s_peer_addr);
    /* allow_role_switch=0：S31 保持 master，避免耳机成为 master 后
       用较慢的轮询限制 5-slot ACL 发送。 */
    const int st = hci_send_cmd(&hci_create_connection, s_peer_addr,
                                hci_usable_acl_packet_types(), 1, 0, 0, 0);
    if (st == 0)
    {
        s_connect_pending = true;
    }
    else
    {
        if (s_boot_retry_active && s_boot_retries < 6U)
        {
            ULOG_LITE("create_connection rejected (%d), retry in 1 s\n", st);
            btstack_run_loop_remove_timer(&s_boot_timer);
            btstack_run_loop_set_timer_handler(&s_boot_timer, boot_connect_handler);
            btstack_run_loop_set_timer(&s_boot_timer, 1000);
            btstack_run_loop_add_timer(&s_boot_timer);
        }
        else if (s_boot_retry_active)
        {
            /* 第 6 次仍被拒：再进一次 boot handler，让它耗尽后 IDLE。 */
            btstack_run_loop_remove_timer(&s_boot_timer);
            btstack_run_loop_set_timer_handler(&s_boot_timer, boot_connect_handler);
            btstack_run_loop_set_timer(&s_boot_timer, 1000);
            btstack_run_loop_add_timer(&s_boot_timer);
        }
        else if (s_pending_slot != 0U)
        {
            ULOG_LITE("create_connection rejected (%d), retry slot in 1 s\n", st);
            btstack_run_loop_remove_timer(&s_slot_timer);
            btstack_run_loop_set_timer_handler(&s_slot_timer, slot_connect_handler);
            btstack_run_loop_set_timer(&s_slot_timer, 1000);
            btstack_run_loop_add_timer(&s_slot_timer);
        }
        else
        {
            ULOG_LITE("create_connection rejected (%d), idle\n", st);
            if (s_con_handle == HCI_CON_HANDLE_INVALID)
            {
                emit_state("idle");
            }
        }
    }
}

void a2dp_source_forget_addr(const uint8_t mac[6])
{
    if (!bt_on_main_thread()) { (void)bt_post_mac(BT_CMD_FORGET_ADDR, mac); return; }
    settings_saved_forget(mac);
    gap_drop_link_key_for_bd_addr((uint8_t *)mac);
    if (s_tlv_link_key_db != NULL && s_tlv_link_key_db->delete_link_key != NULL)
    {
        s_tlv_link_key_db->delete_link_key((uint8_t *)mac);
    }
    settings_mark_dirty();
    ULOG_LITE("A2DP: forgot %s\n", bd_addr_to_str((uint8_t *)mac));
}

static void set_codec_enabled(uint8_t id, bool enabled)
{
    settings_lock();
    if (enabled)
    {
        settings()->codec_dis &= (uint8_t)~(1U << id);
    }
    else
    {
        settings()->codec_dis |= (uint8_t)(1U << id);
    }
    settings_mark_dirty();
    settings_unlock();
}

void a2dp_source_set_aac_enabled(bool enabled)    { set_codec_enabled(CODEC_ID_AAC, enabled); }
void a2dp_source_set_ldac_enabled(bool enabled)   { set_codec_enabled(CODEC_ID_LDAC, enabled); }
void a2dp_source_set_aaceld_enabled(bool enabled) { set_codec_enabled(CODEC_ID_AACELD, enabled); }
void a2dp_source_set_lhdc_enabled(bool enabled)   { set_codec_enabled(CODEC_ID_LHDC, enabled); }

bool a2dp_source_set_lhdc_bitrate(uint16_t kbps)
{
    uint8_t rate;
    switch (kbps)
    {
        case 0:    rate = 0U; break; /* auto -> 900 */
        case 256:  rate = 1U; break;
        case 400:  rate = 2U; break;
        case 500:  rate = 3U; break;
        case 900:  rate = 4U; break;
        case 1000: rate = 5U; break;
        default:   return false;
    }
    settings_lock();
    settings()->lhdc_rate = rate;
    settings_mark_dirty();
    settings_unlock();
    codec_lhdc_request_rate(rate == 0U ? 4U : rate);   /* apply live on the next encoder tick */
    return true;
}

void a2dp_source_set_ldac_quality(uint16_t kbps)
{
    uint8_t q;
    switch (kbps)
    {
        case 0:   q = 4U; break;   /* AUTO / ABR */
        case 330: q = 1U; break;   /* LDACBT_EQMID_MQ */
        case 990: q = 3U; break;   /* LDACBT_EQMID_HQ */
        default:  q = 2U; break;   /* LDACBT_EQMID_SQ = 660 */
    }
    settings_lock();
    settings()->ldac_quality = q;
    settings_mark_dirty();
    settings_unlock();
#ifdef HAVE_LDAC
    codec_ldac_request_quality(q);
#endif
}

int a2dp_source_current_sample_rate(void)
{
    return get_current_sample_rate();
}

uint8_t a2dp_source_current_bits(void)
{
    if (cur_codec == CODEC_ID_NONE)
    {
        return 0U;
    }
    return audio_slot_is_24bit() ? 24U : 16U;
}

uint32_t a2dp_source_tx_packets(void)
{
    return src_tx_pkts;
}

void a2dp_source_get_tx_diag(a2dp_source_tx_diag_t *out)
{
    if (out == NULL)
    {
        return;
    }
    out->nocp_packets = hci_transport_esp32_vhci_get_nocp_packets();
    out->nocp_events = hci_transport_esp32_vhci_get_nocp_events();
    out->can_send_events = s_can_send_events;
    out->ring_drop_acl = hci_transport_esp32_vhci_get_ring_drop_acl();
    out->ring_drop_event = hci_transport_esp32_vhci_get_ring_drop_event();
}


void a2dp_source_set_scan_callback(a2dp_source_scan_cb_t callback)
{
    s_scan_cb = callback;
}

/* ==================== 发送泵 ==================== */

void start_led_blink(void)
{
    led_set_mode(LED_PLAYING);
}

static void boot_connect_handler(btstack_timer_source_t *ts)
{
    (void)ts;
    if (!s_boot_retry_active || s_con_handle != HCI_CON_HANDLE_INVALID || s_connect_pending)
    {
        return;
    }
    if (s_boot_retries >= 6U)
    {
        /* 用户要求：开机只自动连上次槽位；失败就停，不擅自连别的耳机。 */
        ULOG_LITE("boot direct connect exhausted, idle\n");
        s_boot_retry_active = false;
        s_pending_slot      = 0U;
        emit_state("idle");
        return;
    }
    s_boot_retries++;
    /* 不在这里无条件重排：Create_Connection 被接受时要等
       Connection Complete；失败分支会重新调度。命令被拒时由
       a2dp_source_connect_addr 里补一次重试。 */
    a2dp_source_connect_addr(s_boot_peer);
}

static void avrcp_retry_handler(btstack_timer_source_t *ts)
{
    if (!s_connected || s_avrcp_retries >= 6U)
    {
        return;
    }
    if (media_tracker.avrcp_cid != 0U || s_avrcp_pending)
    {
        /* 上一次连接仍在协商：继续观察，等 CONNECTION_ESTABLISHED/失败事件。
           不能在这里直接 return，否则协商失败后永远不会再重试。 */
        btstack_run_loop_set_timer(ts, 1500);
        btstack_run_loop_add_timer(ts);
        return;
    }
    s_avrcp_retries++;
    uint16_t cid = 0U;
    const int st = avrcp_connect(s_peer_addr, &cid);
    (void)st;
    media_tracker.avrcp_cid = cid;
    s_avrcp_pending = (cid != 0U);
    btstack_run_loop_set_timer(ts, 1500);
    btstack_run_loop_add_timer(ts);
}

/* HCI 包型参数中 BR 位是“允许位”，EDR 位是“禁止位”（NO_2_DHx 等）：
   合法掩码必须至少保留一个 BR 位（这里只保留 DM1 作为占位，媒体包远大于
   17B 不会走它）。0x230E 仅允许 2-DH5；0x130E 仅允许 3-DH5。
   每槽位可选 auto/2-DH5/3-DH5（pair_slot_audio_t::ldac_pkt/lhdc_pkt），
   显式选择优先；auto 沿用原有按编码/码率自动选择规则。 */
static bool active_slot_audio_cfg(pair_slot_audio_t *out)
{
    int slot = pair_slots_find_by_mac(s_peer_addr);
    if (slot <= 0)
    {
        slot = (int)pair_slots_cur();
    }
    return slot > 0 && pair_slots_audio_get((uint8_t)slot, out);
}

static uint8_t active_pkt_pref(bool lhdc)
{
    pair_slot_audio_t cfg;
    if (!active_slot_audio_cfg(&cfg))
    {
        return PAIR_PKT_AUTO;
    }
    return lhdc ? cfg.lhdc_pkt : cfg.ldac_pkt;
}

static bool lhdc_use_2dh5_only(void)
{
    const uint8_t pref = active_pkt_pref(true);
    if (pref == PAIR_PKT_2DH5)
    {
        return true;
    }
    if (pref == PAIR_PKT_3DH5)
    {
        return false;
    }
    /* auto 规则：>=900 走 2-DH5（44.1k/1000 的单包约 684 B 超过 2-DH5
       的 679 B ACL 上限，仍走 3-DH5；48k/96k/1000 走 2-DH5）。 */
    const int kbps = codec_lhdc_live_kbps();
    if (kbps < 900) {
        return false;
    }
    if (kbps >= 1000 && get_current_sample_rate() <= 44100) {
        return false;
    }
    return true;
}

static bool ldac_use_2dh5_only(void)
{
    /* auto 保持既有 LDAC 行为（3-DH5）；显式选择可切到 2-DH5。 */
    return active_pkt_pref(false) == PAIR_PKT_2DH5;
}

static void apply_current_codec_packet_type(void)
{
    if (cur_codec == CODEC_ID_LDAC)
    {
        if (ldac_use_2dh5_only()) {
            a2dp_source_set_2dh5_only();
        } else {
            a2dp_source_set_3dh5_only();
        }
    }
#ifdef HAVE_LHDC
    else if (cur_codec == CODEC_ID_LHDC)
    {
        if (lhdc_use_2dh5_only()) {
            a2dp_source_set_2dh5_only();
        } else {
            a2dp_source_set_3dh5_only();
        }
    }
#endif
}

/* 码率/槽位包型配置变化后重新选择当前编码的包型；编码任务/BTstack
   上下文都可调用，内部会通过 bt_post_simple 回到主线程。 */
void a2dp_source_force_packet_type(void)
{
    if (cur_codec == CODEC_ID_LDAC)
    {
        uint32_t kbps = 0U;
        switch (settings()->ldac_quality)
        {
            case 1: kbps = 330U; break;
            case 3: kbps = 990U; break;
            case 4: kbps = 0U; break;
            default: kbps = 660U; break;
        }
        audio_trace_add(AUDIO_TRACE_PKT_TYPE, 0x0001U, kbps,
                        (uint32_t)get_current_sample_rate());
        apply_current_codec_packet_type();
    }
#ifdef HAVE_LHDC
    else if (cur_codec == CODEC_ID_LHDC)
    {
        audio_trace_add(AUDIO_TRACE_PKT_TYPE, 0x0001U,
                        (uint32_t)codec_lhdc_live_kbps(),
                        (uint32_t)get_current_sample_rate());
        apply_current_codec_packet_type();
    }
#endif
}

static void avrcp_connect_start(void)
{
    s_avrcp_retries = 1U;
    uint16_t cid = 0U;
    const int st = avrcp_connect(s_peer_addr, &cid);
    /* 已连接时 BTstack 返回 DISALLOWED 且不写 cid；不要用 0 覆盖已建立
       的 AVRCP cid，否则 set_bt_volume() 会停止转发主机音量。 */
    if (cid != 0U) {
        media_tracker.avrcp_cid = cid;
    }
    s_avrcp_pending = (cid != 0U);
    (void)st;
    btstack_run_loop_remove_timer(&s_avrcp_retry_timer);
    btstack_run_loop_set_timer_handler(&s_avrcp_retry_timer, avrcp_retry_handler);
    btstack_run_loop_set_timer(&s_avrcp_retry_timer, 1500);
    btstack_run_loop_add_timer(&s_avrcp_retry_timer);
}

/* AVRCP 连接也走 ACL 控制通道。START 后立刻连 AVRCP 会和首批媒体
   包抢控制器有限的 ACL buffer，放大启动期丢样；延迟 1 秒，等媒体流
   先跑起来再连。只影响音量/电量显示的时序，不影响音频格式或码率。 */
static void avrcp_delay_handler(btstack_timer_source_t *ts)
{
    (void)ts;
    if (!s_connected || media_tracker.avdtp_cid == 0U ||
        media_tracker.avrcp_cid != 0U)
    {
        return;   /* 这 1 秒内 AVRCP 可能已由对端建立，不要重复连接 */
    }
    s_avrcp_retries = 0U;
    avrcp_connect_start();
}

/* AirPods 在没有媒体数据时会主动 SUSPEND。PC 开始向 USB 声卡播放后，
   这里把 A2DP 流重新拉起来。每 200 ms 检查一次，2 秒冷却避免刷请求。 */
static void usb_wake_poll_handler(btstack_timer_source_t *ts)
{
    const uint32_t now = btstack_run_loop_get_time_ms();
    if (s_stream_start_pending && (now - s_last_start_attempt_ms) > 3000U)
    {
        /* START 请求没有等到 ACCEPT/REJECT：超时后允许重试 */
        s_stream_start_pending = false;
    }
    if (usb_audio_is_streaming() && s_connected && !s_streaming &&
        s_last_usb_pcm_ms != 0U &&
        (uint32_t)(now - s_last_usb_pcm_ms) < 500U &&
        !s_stream_start_pending && media_tracker.avdtp_cid != 0U &&
        media_tracker.local_seid != 0U &&
        (s_last_start_attempt_ms == 0U || (now - s_last_start_attempt_ms) > 2000U))
    {
        ULOG_LITE("A2DP: wake poll -> start stream\n");
        emit_event("EVT A2DP wake-start");
        (void)request_stream_start("wake");
    }
    btstack_run_loop_set_timer(ts, 200);
    btstack_run_loop_add_timer(ts);
}

/* media OPEN 失败后重试。BTstack 在 L2CAP media 失败时把 stream endpoint
   置回 IDLE，但 connection->configuration_state 仍是 LOCAL_CONFIGURED，
   同一条 AVDTP 连接上重新 SET_CONFIGURATION 会被 COMMAND_DISALLOWED
   拒绝。可靠的做法是断开 ACL，让 disconnect handler 按当前槽位重拨，
   重建 AVDTP 信令后再完整协商一次。 */
static void open_retry_handler(btstack_timer_source_t *ts)
{
    (void)ts;
    if (!s_connected || s_con_handle == HCI_CON_HANDLE_INVALID)
    {
        return;
    }
    ULOG_LITE("A2DP: media open failed, redial link (%u/3)\n",
              (unsigned)s_open_retries);
    emit_event("EVT A2DP link-retry %u", (unsigned)s_open_retries);
    const uint8_t slot = pair_slots_cur();
    if (slot != 0U)
    {
        s_pending_slot = slot;
    }
    s_user_disconnect = false;
    audio_link_quiesce("open-retry");
    gap_disconnect(s_con_handle);
}

/* START 被明确拒绝后，等耳机把 sink 空出来再试。只在主机确实在送
   PCM 时重试，避免空闲时反复打扰耳机。 */
static void start_retry_handler(btstack_timer_source_t *ts)
{
    (void)ts;
    if (!s_connected || s_streaming || s_stream_start_pending ||
        media_tracker.avdtp_cid == 0U || media_tracker.local_seid == 0U ||
        !usb_audio_is_streaming())
    {
        return;
    }
    ULOG_LITE("A2DP: retry start (%u/3)\n", (unsigned)s_start_reject_retries);
    emit_event("EVT A2DP start-retry %u", (unsigned)s_start_reject_retries);
    (void)request_stream_start("retry");
}

/* 媒体通道被对端 CLOSE/ABORT 后，BTstack 会先把 configuration_state 置回
   IDLE 再发 released 事件；延迟 300 ms 重新走一次 SET_CONFIGURATION，
   不要在同一条连接上直接重发（会被 COMMAND_DISALLOWED 拒绝）。 */
static void media_reopen_handler(btstack_timer_source_t *ts)
{
    (void)ts;
    if (!s_connected || s_streaming || media_tracker.avdtp_cid == 0U)
    {
        return;
    }
    ULOG_LITE("A2DP: media released -> renegotiate codec\n");
    emit_event("EVT A2DP media-reopen");
    set_next_capablity_and_start_stream();
}

/* 断开 ACL，让 disconnect handler 按当前槽位重拨。 */
static void redial_current_slot(void)
{
    const uint8_t slot = pair_slots_cur();
    if (slot != 0U)
    {
        s_pending_slot = slot;
    }
    s_user_disconnect = false;
    if (s_con_handle != HCI_CON_HANDLE_INVALID)
    {
        audio_link_quiesce("redial");
        gap_disconnect(s_con_handle);
    }
}

/* 配置被接受后，codec 的 on_configuration 可能在编码器初始化失败时直接
   返回，不调用 avdtp_source_open_stream()；此时既没有 media-up，也没有
   open-fail 事件。3 s 看门狗兜底：重拨一次，最多 2 次，避免静默无声。 */
static void media_open_watchdog_handler(btstack_timer_source_t *ts);

static void arm_media_open_watchdog(void)
{
    s_media_open_pending = true;
    btstack_run_loop_remove_timer(&s_media_open_timer);
    btstack_run_loop_set_timer_handler(&s_media_open_timer,
                                       media_open_watchdog_handler);
    btstack_run_loop_set_timer(&s_media_open_timer, 3000);
    btstack_run_loop_add_timer(&s_media_open_timer);
}

static void media_open_watchdog_handler(btstack_timer_source_t *ts)
{
    (void)ts;
    if (!s_media_open_pending)
    {
        return;
    }
    s_media_open_pending = false;
    if (!s_connected || s_streaming)
    {
        return;
    }
    ULOG_LITE("A2DP: configured but media never opened\n");
    emit_event("EVT A2DP open-timeout");
    if (s_media_open_failures < 2U)
    {
        ++s_media_open_failures;
        redial_current_slot();
    }
    else
    {
        emit_event("EVT A2DP open-timeout-final");
    }
}

/* ==================== AVDTP 事件 ==================== */

static void media_codec_capability(const uint8_t *packet, uint16_t size)
{
    const uint8_t seid  = avdtp_subevent_signaling_media_codec_sbc_capability_get_remote_seid(packet);
    const int     index = find_remote_seid(seid);
    ULOG_LITE("AVDTP SBC capability: seid=%u\n", (unsigned)seid);

    if (index < 0)
    {
        return;
    }

    uint16_t copy = size;
    if (copy > sizeof(remote_seps[index].media_codec_event))
    {
        copy = sizeof(remote_seps[index].media_codec_event);
    }
    memcpy(remote_seps[index].media_codec_event, packet, copy);
    remote_seps[index].sep.capabilities.media_codec.media_codec_type = AVDTP_CODEC_SBC;
    remote_seps[index].have_media_codec_apabilities = true;

    codec_sbc_on_capability(packet);
}

static void rescan_timer_handler(btstack_timer_source_t *ts)
{
    (void)ts;
    ULOG_LITE("connection failed, idle\n");
    emit_state("idle");
}

/* Orca 发完 Set_Connection_Encryption 后不一定上报 Encryption Change。
   500 ms 后直接读加密密钥长度，确认链路是否真的进入加密。 */
static void enc_probe_handler(btstack_timer_source_t *ts)
{
    (void)ts;
    hci_send_cmd(&hci_read_encryption_key_size, s_con_handle);
}

/* ACL 建立后先等一会儿再发 SDP。对照 Bluedroid：AirPods 在配对模式下
   刚接受 ACL 时可能还没准备好处理 L2CAP/SDP，过早的 SDP 请求会被忽略。 */
static void acl_settle_handler(btstack_timer_source_t *ts)
{
    (void)ts;
    media_tracker.avdtp_cid = 0U;
    s_avdtp_retry_sent      = false;
    const int st = avdtp_source_connect(s_peer_addr, &media_tracker.avdtp_cid);
    (void)st;
}

static void avdtp_retry_handler(btstack_timer_source_t *ts)
{
    (void)ts;

    /* 初始连接在 L2CAP 失败时已被 BTstack finalize；不要再用旧 cid
       调 avdtp_source_disconnect，否则会走到 W4_L2CAP_DISCONNECTED 分支
       并干扰新连接。直接重发。 */
    media_tracker.avdtp_cid = 0U;
    s_avdtp_retry_sent      = true;
    s_pending_avdtp_after_bonding = false;

    const int st = avdtp_source_connect(s_peer_addr, &media_tracker.avdtp_cid);
    (void)st;
}

static void a2dp_event_handler(uint8_t packet_type, uint16_t channel, uint8_t *packet, uint16_t size)
{
    (void)channel;

    if (packet_type != HCI_EVENT_PACKET)
    {
        return;
    }

    /* AVDTP 子事件在 packet[2]；hci_event_packet_get_type() 返回的是
       HCI_EVENT_AVDTP_META，不能直接拿它匹配 AVDTP_SUBEVENT_*。 */
    if (hci_event_packet_get_type(packet) != HCI_EVENT_AVDTP_META)
    {
        return;
    }

    switch (packet[2])
    {
        case AVDTP_SUBEVENT_SIGNALING_CONNECTION_ESTABLISHED:
        {
            const uint8_t cs = avdtp_subevent_signaling_connection_established_get_status(packet);
            if (cs != 0U)
            {
                if (s_bonding || s_pending_avdtp_after_bonding ||
                    s_security_pending || (s_auth_done && !s_avdtp_retry_sent))
                {
                    /* 认证请求已发出（可能还没收到 auth complete）。
                       初始 AVDTP 是认证前发的，失败是预期结果；不要
                       在这里断开 ACL，否则会把正在进行的认证打断。 */
                    ULOG_LITE("AVDTP initial failure %u, security pending\n", cs);
                    break;
                }

                /* AirPods 可能刚接受 ACL、还没准备好 SDP。保持 ACL，
                   在同一链路上隔 3 秒重试，最多 3 次。 */
                if (s_sdp_retries < 3U && s_con_handle != HCI_CON_HANDLE_INVALID)
                {
                    s_sdp_retries++;
                    ULOG_LITE("AVDTP failed: status %u, retry %u/3 on same ACL\n",
                           cs, s_sdp_retries);
                    media_tracker.avdtp_cid = 0U;
                    s_avdtp_retry_sent      = false;
                    btstack_run_loop_remove_timer(&s_acl_settle_timer);
                    btstack_run_loop_set_timer_handler(&s_acl_settle_timer,
                                                       acl_settle_handler);
                    btstack_run_loop_set_timer(&s_acl_settle_timer, 3000);
                    btstack_run_loop_add_timer(&s_acl_settle_timer);
                    break;
                }

                ULOG_LITE("AVDTP signaling failed: status %u, retrying scan\n", cs);
                if (s_con_handle != HCI_CON_HANDLE_INVALID)
                {
                    audio_link_quiesce("signaling-connect-fail");
                    gap_disconnect(s_con_handle);
                }
                gap_inquiry_start(10);
                break;
            }

            s_auth_done        = false;
            s_avdtp_retry_sent = false;
            s_security_pending = false;
            s_sdp_retries      = 0U;

            media_tracker.avdtp_cid = avdtp_subevent_signaling_connection_established_get_avdtp_cid(packet);
            s_con_handle = avdtp_subevent_signaling_connection_established_get_con_handle(packet);
            num_remote_seps         = 0U;
            selected_remote_sep_index = 0U;
            s_caps_index            = 0U;
            s_remote_caps           = 0U;
            s_pkt_type_forced       = false;
            s_connected             = true;
            /* 新链路：清掉上一副耳机留下的拒绝记录和重试计数。
               s_open_retries 不在这里清零：媒体 OPEN 连续失败后的
               重连计数要跨 AVDTP 连接保留，避免无限重拨。 */
            s_rejected_codec_mask   = 0U;
            s_start_reject_retries  = 0U;
            s_start_cmd_retries     = 0U;
            cancel_link_timers();
            s_start_reject_retries  = 0U;
#ifdef HAVE_LDAC
            /* 新链路：清掉上一副耳机留下的 LDAC capability 标记。 */
            codec_ldac_note_capability(false, 0U);
#endif
#ifdef HAVE_LHDC
            codec_lhdc_note_capability(false, NULL, 0U);
#endif
#ifdef HAVE_AACELD
            codec_aaceld_note_capability(false);
#endif
            avdtp_source_discover_stream_endpoints(media_tracker.avdtp_cid);
            ULOG_LITE("AVDTP signaling up, cid 0x%04x\n", media_tracker.avdtp_cid);

            /* 配对成功点：ACL/认证/AVDTP 都通了才写槽位，避免留下坏槽位。 */
            if (s_pair_slot != 0U)
            {
                (void)pair_slots_set(s_pair_slot, s_peer_addr, s_pair_name);
                settings_saved_add(s_peer_addr, s_pair_name);
                pair_slots_mark_used(s_pair_slot);
                settings_lock();
                settings()->cur_slot = s_pair_slot;
                settings_mark_dirty();
                settings_unlock();
                emit_event("EVT PAIR %u ok", (unsigned)s_pair_slot);
                s_pair_slot          = 0U;
                s_pair_wait_disconnect = false;
                btstack_run_loop_remove_timer(&s_pair_timer);
            }
            else
            {
                const int slot = pair_slots_find_by_mac(s_peer_addr);
                if (slot > 0)
                {
                    pair_slots_mark_used((uint8_t)slot);
                    settings_lock();
                    if (settings()->cur_slot != (uint8_t)slot)
                    {
                        settings()->cur_slot = (uint8_t)slot;
                        settings_mark_dirty();
                    }
                    settings_unlock();
                }
            }
            s_pending_slot             = 0U;
            s_slot_reconnect_attempts  = 0U;
            break;
        }

        case AVDTP_SUBEVENT_SIGNALING_SEP_FOUND:
        {
            if (num_remote_seps >= AVDTP_MAX_SEP_NUM)
            {
                break;
            }
            remote_sep_entry_t *entry = &remote_seps[num_remote_seps];
            /* 清掉上一副耳机留下的 vendor/codec ID，否则旧 Apple/LDAC
               匹配可能在同一索引上复活。 */
            memset(entry, 0, sizeof(*entry));
            avdtp_sep_t *sep = &entry->sep;
            sep->seid       = avdtp_subevent_signaling_sep_found_get_remote_seid(packet);
            sep->in_use     = avdtp_subevent_signaling_sep_found_get_in_use(packet);
            sep->media_type = avdtp_subevent_signaling_sep_found_get_media_type(packet);
            sep->type       = avdtp_subevent_signaling_sep_found_get_sep_type(packet);

            ULOG_LITE("AVDTP SEP: seid=%u type=%u in_use=%u media=%u\n",
                   (unsigned)sep->seid, (unsigned)sep->type,
                   (unsigned)sep->in_use, (unsigned)sep->media_type);
            if (sep->type == AVDTP_SINK)
            {
                remote_seps[num_remote_seps].have_media_codec_apabilities = false;
                ++num_remote_seps;
            }
            break;
        }

        case AVDTP_SUBEVENT_SIGNALING_SEP_DICOVERY_DONE:
            if (num_remote_seps > 0U)
            {
                s_caps_index = 0U;
                avdtp_source_get_all_capabilities(media_tracker.avdtp_cid,
                                                  remote_seps[0].sep.seid);
            }
            else
            {
                ULOG_LITE("AVDTP: no SINK endpoint found\n");
            }
            break;

        case AVDTP_SUBEVENT_SIGNALING_CAPABILITIES_DONE:
            ++s_caps_index;
            if (s_caps_index < num_remote_seps)
            {
                avdtp_source_get_all_capabilities(media_tracker.avdtp_cid,
                                                  remote_seps[s_caps_index].sep.seid);
            }
            else
            {
                save_remote_caps();
                set_next_capablity_and_start_stream();
            }
            break;

        case AVDTP_SUBEVENT_SIGNALING_MEDIA_CODEC_SBC_CAPABILITY:
            s_remote_caps |= PAIR_CAPS_SBC;
            media_codec_capability(packet, size);
            break;

        case AVDTP_SUBEVENT_SIGNALING_MEDIA_CODEC_SBC_CONFIGURATION:
            arm_media_open_watchdog();
            codec_sbc_on_configuration(packet);
            break;

#ifdef HAVE_AAC_FDK
        case AVDTP_SUBEVENT_SIGNALING_MEDIA_CODEC_MPEG_AAC_CAPABILITY:
        {
            const uint8_t seid = avdtp_subevent_signaling_media_codec_mpeg_aac_capability_get_remote_seid(packet);
            const int     index = find_remote_seid(seid);
            ULOG_LITE("AVDTP AAC capability: seid=%u\n", (unsigned)seid);
            if (index >= 0)
            {
                uint16_t copy = size;
                if (copy > sizeof(remote_seps[index].media_codec_event))
                {
                    copy = sizeof(remote_seps[index].media_codec_event);
                }
                memcpy(remote_seps[index].media_codec_event, packet, copy);
                remote_seps[index].sep.capabilities.media_codec.media_codec_type =
                    AVDTP_CODEC_MPEG_2_4_AAC;
                remote_seps[index].have_media_codec_apabilities = true;
                s_remote_caps |= PAIR_CAPS_AAC;
                codec_aac_on_capability(packet);
            }
            break;
        }

        case AVDTP_SUBEVENT_SIGNALING_MEDIA_CODEC_MPEG_AAC_CONFIGURATION:
            arm_media_open_watchdog();
            codec_aac_on_configuration(packet);
            break;
#endif

        case AVDTP_SUBEVENT_SIGNALING_MEDIA_CODEC_OTHER_CAPABILITY:
        {
            const uint8_t seid  = avdtp_subevent_signaling_media_codec_other_capability_get_remote_seid(packet);
            const int     index = find_remote_seid(seid);
            if (index < 0)
            {
                break;
            }

            uint16_t copy = size;
            if (copy > sizeof(remote_seps[index].media_codec_event))
            {
                copy = sizeof(remote_seps[index].media_codec_event);
            }
            memcpy(remote_seps[index].media_codec_event, packet, copy);
            remote_seps[index].sep.capabilities.media_codec.media_codec_type = AVDTP_CODEC_NON_A2DP;
            remote_seps[index].have_media_codec_apabilities = true;

            const uint8_t *info = avdtp_subevent_signaling_media_codec_other_capability_get_media_codec_information(packet);
            const uint16_t len  = avdtp_subevent_signaling_media_codec_other_capability_get_media_codec_information_len(packet);
            ULOG_LITE("AVDTP OTHER capability: seid=%u len=%u\n", (unsigned)seid, (unsigned)len);
            if (len >= 6U)
            {
                const uint32_t vendor = get_vendor_id(info);
                const uint16_t codec  = get_codec_id(info);
                remote_seps[index].vendor_id = vendor;
                remote_seps[index].codec_id  = codec;
#ifdef HAVE_LDAC
                if (codec_ldac_matches(vendor, codec))
                {
                    s_remote_caps |= PAIR_CAPS_LDAC;
                    codec_ldac_note_capability(true, (len >= 7U) ? info[6] : 0U);
                    ULOG_LITE("LDAC capability: remote seid %u, info %u bytes\n",
                           (unsigned)seid, (unsigned)len);
                    break;
                }
#endif
#ifdef HAVE_LHDC
                if (codec_lhdc_matches(vendor, codec))
                {
                    if (len >= 11U)
                    {
                        s_remote_caps |= PAIR_CAPS_LHDC;
                        codec_lhdc_note_capability(true, info, seid);
                        ULOG_LITE("LHDC capability: remote seid %u, info %u bytes\n",
                               (unsigned)seid, (unsigned)len);
                    }
                    else
                    {
                        ULOG_LITE("LHDC capability too short (%u bytes) — ignored\n",
                               (unsigned)len);
                    }
                    break;
                }
#endif
#ifdef HAVE_AACELD
                if (codec_aaceld_matches(vendor, codec))
                {
                    s_remote_caps |= PAIR_CAPS_AACELD;
                    codec_aaceld_note_capability(true);
                    ULOG_LITE("AAC-ELD capability: remote seid %u, info %u bytes\n",
                           (unsigned)seid, (unsigned)len);
                    break;
                }
#endif
                ULOG_LITE("A2DP: OTHER capability vendor=0x%08lx codec=0x%04x (ignored)\n",
                       (unsigned long)vendor, (unsigned)codec);
            }
            break;
        }

        case AVDTP_SUBEVENT_SIGNALING_MEDIA_CODEC_MPEG_AUDIO_CONFIGURATION:
        case AVDTP_SUBEVENT_SIGNALING_MEDIA_CODEC_ATRAC_CONFIGURATION:
            ULOG_LITE("A2DP: unknown codec configuration ignored\n");
            break;

        case AVDTP_SUBEVENT_SIGNALING_MEDIA_CODEC_OTHER_CONFIGURATION:
        {
            const uint8_t *info = a2dp_subevent_signaling_media_codec_other_configuration_get_media_codec_information(packet);
            const uint16_t len  = a2dp_subevent_signaling_media_codec_other_configuration_get_media_codec_information_len(packet);
            if (len >= 6U)
            {
                const uint32_t vendor = get_vendor_id(info);
                const uint16_t codec  = get_codec_id(info);
#ifdef HAVE_LDAC
                if (codec_ldac_matches(vendor, codec))
                {
                    if (len < 8U)
                    {
                        ULOG_ERR("LDAC configuration too short (%u bytes)\n", (unsigned)len);
                        break;
                    }
                    arm_media_open_watchdog();
                    codec_ldac_on_configuration(packet);
                    break;
                }
#endif
#ifdef HAVE_LHDC
                if (codec_lhdc_matches(vendor, codec))
                {
                    arm_media_open_watchdog();
                    codec_lhdc_on_configuration(packet);
                    break;
                }
#endif
#ifdef HAVE_AACELD
                if (codec_aaceld_matches(vendor, codec))
                {
                    arm_media_open_watchdog();
                    codec_aaceld_on_configuration(packet);
                    break;
                }
#endif
                ULOG_LITE("A2DP: OTHER configuration ignored (vendor 0x%08lx codec 0x%04x)\n",
                       (unsigned long)vendor, (unsigned)codec);
            }
            break;
        }

        case AVDTP_SUBEVENT_STREAMING_CONNECTION_ESTABLISHED:
        {
            const uint8_t status = avdtp_subevent_streaming_connection_established_get_status(packet);
            s_media_open_pending = false;
            btstack_run_loop_remove_timer(&s_media_open_timer);
            if (status != 0U)
            {
                ULOG_LITE("A2DP: media connection failed (%u)\n", status);
                emit_event("EVT A2DP open-fail %u", (unsigned)status);
                if (s_connected && s_open_retries < 3U)
                {
                    ++s_open_retries;
                    btstack_run_loop_remove_timer(&s_open_retry_timer);
                    btstack_run_loop_set_timer_handler(&s_open_retry_timer,
                                                       open_retry_handler);
                    btstack_run_loop_set_timer(&s_open_retry_timer, 500);
                    btstack_run_loop_add_timer(&s_open_retry_timer);
                }
                break;
            }

            s_open_retries = 0U;
            s_media_open_failures = 0U;
            btstack_run_loop_remove_timer(&s_open_retry_timer);
            s_start_reject_retries = 0U;

            media_tracker.local_seid  = avdtp_subevent_streaming_connection_established_get_local_seid(packet);
            media_tracker.remote_seid = avdtp_subevent_streaming_connection_established_get_remote_seid(packet);

            {
                const int m = avdtp_max_media_payload_size(media_tracker.avdtp_cid,
                                                           media_tracker.local_seid);
                /* 只有当 m 明显不可信（<=0 或 >1024）时才退回 0x290。
                   以前是 m < 0x290 就强制 656，若耳机协商的 MTU 更小，
                   编码任务会按 656 打包，发送永远 MEMORY_CAPACITY。 */
                media_tracker.max_media_payload_size =
                    (m >= 64 && m <= 1024) ? m : 0x290;
            }
            /* media MTU 现在才真正可知：丢掉按保守值预编码的包，按实际
               payload 重新打包，避免第一包过大卡死发送队列。 */
            if (cur_codec == CODEC_ID_SBC)
            {
                codec_sbc_on_media_open();
            }
#ifdef HAVE_AACELD
            else if (cur_codec == CODEC_ID_AACELD)
            {
                codec_aaceld_on_media_open();
            }
#endif
#ifdef HAVE_LDAC
            /* 媒体 MTU 已知：LDAC 重新计算打包预算。 */
            codec_ldac_on_media_open();
#endif
#ifdef HAVE_LHDC
            if (cur_codec == CODEC_ID_LHDC)
            {
                codec_lhdc_on_media_open();
            }
#endif
#ifdef HAVE_AAC_FDK
            if (cur_codec == CODEC_ID_AAC)
            {
                codec_aac_on_media_open();
            }
#endif

            ULOG_LITE("A2DP: media channel up, starting stream\n");
            emit_event("EVT A2DP media-up %s", codec_label(cur_codec));
            (void)request_stream_start("media-up");

            s_avrcp_retries = 0U;
            btstack_run_loop_remove_timer(&s_avrcp_delay_timer);
            btstack_run_loop_set_timer_handler(&s_avrcp_delay_timer,
                                               avrcp_delay_handler);
            btstack_run_loop_set_timer(&s_avrcp_delay_timer, 1000);
            btstack_run_loop_add_timer(&s_avrcp_delay_timer);
            break;
        }

        case AVDTP_SUBEVENT_SIGNALING_ACCEPT:
        {
            const uint8_t signal = avdtp_subevent_signaling_accept_get_signal_identifier(packet);
            if (signal == AVDTP_SI_START)
            {
                ULOG_LITE("A2DP: stream started\n");
                emit_event("EVT A2DP start-ok %s", codec_label(cur_codec));
                audio_trace_add(AUDIO_TRACE_AVDTP_START_OK, cur_codec, 0U, 0U);
                s_stream_start_pending = false;
                s_start_reject_retries = 0U;
                s_start_cmd_retries    = 0U;
                s_media_open_pending   = false;
                s_media_open_failures  = 0U;
                btstack_run_loop_remove_timer(&s_start_retry_timer);
                btstack_run_loop_remove_timer(&s_media_open_timer);
#ifdef HAVE_AACELD
                if (cur_codec == CODEC_ID_AACELD)
                {
                    /* 每次 START 都从新的毫秒时间线开始（AirPods 实测行为）。 */
                    codec_aaceld_reset_rtp_clock();
                }
#endif
                /* 必须在 START 被接受后改包型；在 media-up 时发会被
                   控制器的 start 流程覆盖。MOONDROP LHDC 1000 最终用
                   0x230E（仅 2-DH5）稳定；WF LDAC 990 用 0x130E（仅 3-DH5）。 */
                apply_current_codec_packet_type();
                /* 首包后再延迟 700 ms 补一次；控制器会在 START 流程里
                   重置包型，立即设置有时不生效。 */
                btstack_run_loop_remove_timer(&s_pkt_type_timer);
                btstack_run_loop_set_timer_handler(&s_pkt_type_timer,
                                                   pkt_type_timer_handler);
                btstack_run_loop_set_timer(&s_pkt_type_timer, 700);
                btstack_run_loop_add_timer(&s_pkt_type_timer);
                audio_pump_start();
                start_led_blink();
                emit_state("connected");
            }
            else if (signal == AVDTP_SI_SUSPEND)
            {
                ULOG_LITE("A2DP: stream suspended\n");
                emit_event("EVT A2DP suspend");
                audio_trace_add(AUDIO_TRACE_AVDTP_SUSPEND, cur_codec, 0U, 0U);
                audio_pump_stop();
            }
            break;
        }

        case AVDTP_SUBEVENT_SIGNALING_REJECT:
        {
            const uint8_t signal = avdtp_subevent_signaling_reject_get_signal_identifier(packet);
            if (signal == AVDTP_SI_START)
            {
                ULOG_LITE("A2DP: start rejected\n");
                emit_event("EVT A2DP start-reject");
                s_stream_start_pending = false;
                if (s_connected && usb_audio_is_streaming())
                {
                    if (s_start_reject_retries < 3U)
                    {
                        ++s_start_reject_retries;
                        btstack_run_loop_remove_timer(&s_start_retry_timer);
                        btstack_run_loop_set_timer_handler(&s_start_retry_timer,
                                                           start_retry_handler);
                        btstack_run_loop_set_timer(&s_start_retry_timer, 500);
                        btstack_run_loop_add_timer(&s_start_retry_timer);
                    }
                    else
                    {
                        emit_event("EVT A2DP start-reject-final");
                        redial_current_slot();
                    }
                }
            }
            else if (signal == AVDTP_SI_SUSPEND)
            {
                /* 对端拒绝了 SUSPEND：BTstack 仍是 STREAMING，但我们已停泵。
                   恢复泵，避免之后的 START 被状态机忽略。 */
                emit_event("EVT A2DP suspend-reject");
                if (usb_audio_is_streaming())
                {
                    s_last_start_attempt_ms = 0U;
                    audio_pump_start();
                }
            }
            else if (signal == AVDTP_SI_SET_CONFIGURATION)
            {
                const uint8_t rejected = cur_codec;
                ULOG_LITE("A2DP: SET_CONFIGURATION rejected for codec %u\n",
                          (unsigned)rejected);
                emit_event("EVT A2DP cfg-reject %s", codec_label(rejected));
                /* 本次连接内不再尝试这个编码，直接回退到下一个；
                   以前只有 AAC-ELD 有回退，AAC/SBC 被拒后就永久无声。 */
                if (rejected != CODEC_ID_NONE)
                {
                    s_rejected_codec_mask |= (uint8_t)(1U << rejected);
                }
#ifdef HAVE_AACELD
                if (rejected == CODEC_ID_AACELD)
                {
                    codec_aaceld_note_capability(false);
                }
#endif
                set_next_capablity_and_start_stream();
            }
            break;
        }

        case AVDTP_SUBEVENT_SIGNALING_GENERAL_REJECT:
            /* BTstack 在 General Reject 后可能仍处于 LOCAL_CONFIGURED；
               同一条连接上重配会被拒绝，断开重拨最稳。 */
            ULOG_LITE("A2DP: general reject\n");
            emit_event("EVT A2DP general-reject");
            s_media_open_pending = false;
            btstack_run_loop_remove_timer(&s_media_open_timer);
            if (s_connected && s_con_handle != HCI_CON_HANDLE_INVALID)
            {
                redial_current_slot();
            }
            break;

        case AVDTP_SUBEVENT_STREAMING_CAN_SEND_MEDIA_PACKET_NOW:
        {
            ++s_can_send_events;
            if (!s_streaming || media_tracker.avdtp_cid == 0U ||
                media_tracker.local_seid == 0U)
            {
                break;
            }
            const codec_ops_t *ops = codec_by_id(cur_codec);
            if (ops != NULL && ops->send != NULL && media_tracker.codec_ready_to_send != 0U)
            {
                ops->send();

                /* 包型必须在真正开始发包后设置；START 时的设置会被
                   控制器启动流程覆盖。首包发送后补一次即可。 */
                if (!s_pkt_type_forced)
                {
                    s_pkt_type_forced = true;
                    apply_current_codec_packet_type();
                }

                /* LDAC 96k/990 / LHDC 96k：发送完成后立刻补编码下一包，
                   避免只靠 1 ms 定时器、被 HCI 事件挤掉后周期性少发。 */
                if ((cur_codec == CODEC_ID_LDAC || cur_codec == CODEC_ID_LHDC) &&
                    ops->fill != NULL &&
                    media_tracker.codec_ready_to_send == 0U)
                {
                    (void)ops->fill(&media_tracker);
                    if (media_tracker.codec_storage_count > 0U)
                    {
                        media_tracker.codec_ready_to_send = 1U;
                        const uint8_t rc =
                            a2dp_source_stream_endpoint_request_can_send_now(
                                media_tracker.avdtp_cid, media_tracker.local_seid);
                        if (rc != 0U)
                        {
                            media_tracker.codec_ready_to_send = 0U;
                            audio_trace_add(AUDIO_TRACE_SEND_FAIL,
                                            (uint16_t)(0x40U | cur_codec), rc, 0U);
                        }
                    }
                }
            }
            break;
        }

        case AVDTP_SUBEVENT_STREAMING_CONNECTION_RELEASED:
        {
            /* 对端 CLOSE/ABORT 或媒体 L2CAP 断开。BTstack 在发事件后
               会把 configuration_state 置回 IDLE，所以延迟 300 ms
               重新协商；不能在这里立即 set_configuration。 */
            ULOG_LITE("A2DP: media connection released\n");
            emit_event("EVT A2DP media-released");
            audio_trace_add(AUDIO_TRACE_AVDTP_RELEASE, cur_codec, 0U, 0U);
            audio_link_quiesce("media-released");
            btstack_run_loop_remove_timer(&s_media_reopen_timer);
            btstack_run_loop_set_timer_handler(&s_media_reopen_timer,
                                               media_reopen_handler);
            btstack_run_loop_set_timer(&s_media_reopen_timer, 300);
            btstack_run_loop_add_timer(&s_media_reopen_timer);
            break;
        }

        case AVDTP_SUBEVENT_SIGNALING_CONNECTION_RELEASED:
        {
            ULOG_LITE("A2DP: signaling connection released\n");
            emit_event("EVT A2DP signaling-released");
            audio_trace_add(AUDIO_TRACE_AVDTP_RELEASE, 0xFFU, 0U, 0U);
            audio_link_quiesce("signaling-released");
            {
                const codec_ops_t *ops = codec_by_id(cur_codec);
                if (ops != NULL && ops->release != NULL)
                {
                    ops->release();
                }
                cur_codec = CODEC_ID_NONE;
            }
            codec_pkt_pool_reclaim_orphan();
            usb_audio_clear_request();
            s_stream_start_pending = false;
            s_connected            = false;
            media_tracker.avdtp_cid = 0U;
            media_tracker.avrcp_cid = 0U;
            btstack_run_loop_remove_timer(&s_media_reopen_timer);
            /* 不在这里重拨：ACL 断开紧随其后，由 DISCONNECTION_COMPLETE
               的“耳机主动断开”路径按尝试次数重连；在这里抢跑会绕过
               3 次上限，耳机没开时无限重拨。 */
            break;
        }

        default:
            break;
    }
}

/* ==================== HCI / 扫描 / 连接 ==================== */

static bool mac_is_saved(const uint8_t mac[6])
{
    for (int i = 0; i < SETTINGS_SAVED_N; ++i)
    {
        if (memcmp(settings()->saved[i].mac, mac, 6) == 0)
        {
            return true;
        }
    }
    return false;
}

static bool have_saved_peer(void)
{
    for (int i = 0; i < SETTINGS_SAVED_N; ++i)
    {
        const uint8_t *m = settings()->saved[i].mac;
        bool zero = true, ff = true;
        for (int k = 0; k < 6; ++k)
        {
            if (m[k] != 0x00) zero = false;
            if (m[k] != 0xFF) ff = false;
        }
        if (!zero && !ff) return true;
    }
    return false;
}

static void hci_event_handler(uint8_t packet_type, uint16_t channel, uint8_t *packet, uint16_t size)
{
    (void)channel;
    (void)size;

    if (packet_type != HCI_EVENT_PACKET)
    {
        return;
    }

    switch (hci_event_packet_get_type(packet))
    {
        case BTSTACK_EVENT_STATE:
            if (btstack_event_state_get_state(packet) == HCI_STATE_WORKING)
            {
                bd_addr_t local;
                gap_local_bd_addr(local);
                ULOG_LITE("BTstack ready at %s\n", bd_addr_to_str(local));
                tx_power_apply();
                /* Orca 未在 supported commands 中置位该命令，BTstack 初始化
                   阶段不会发；这里显式补发一次。 */
                hci_send_cmd(&hci_set_min_encryption_key_size, 16);
                gap_set_local_name("USBPods S31");
                gap_ssp_set_enable(1);
                gap_ssp_set_io_capability(SSP_IO_CAPABILITY_NO_INPUT_NO_OUTPUT);
                gap_ssp_set_auto_accept(1);
                s_scan_peer_valid = false;
                /* 优先直连 settings 里保存的耳机（MRU）。不要在
                   HCI_STATE_WORKING 里立刻发 Create_Connection：同一
                   时刻还有 Set_Min_Encryption_Key_Size，控制器命令信用
                   只有一个，create 会返回 12 (Command Disallowed)。
                   延迟 500 ms 再发；失败则回退扫描。 */
                bool have_saved = false;
                const uint8_t boot_slot = pair_slots_cur();
                pair_slot_t    boot_ps;

                if (boot_slot != 0U && pair_slots_get(boot_slot, &boot_ps))
                {
                    memcpy(s_boot_peer, boot_ps.mac, sizeof(s_boot_peer));
                    ULOG_LITE("direct reconnect to slot %u \"%s\" in 500 ms\n",
                           (unsigned)boot_slot, boot_ps.name);
                    have_saved = true;
                }
                else
                {
                    for (int i = 0; i < SETTINGS_SAVED_N; ++i)
                    {
                        const uint8_t *m = settings()->saved[i].mac;
                        bool zero = true, ff = true;
                        for (int k = 0; k < 6; ++k)
                        {
                            if (m[k] != 0x00) zero = false;
                            if (m[k] != 0xFF) ff = false;
                        }
                        if (!zero && !ff)
                        {
                            memcpy(s_boot_peer, m, sizeof(s_boot_peer));
                            ULOG_LITE("direct reconnect to saved \"%s\" in 500 ms\n",
                                   settings()->saved[i].name);
                            have_saved = true;
                            break;
                        }
                    }
                }
                if (have_saved)
                {
                    s_boot_retry_active = true;
                    s_boot_retries = 0U;
                    btstack_run_loop_remove_timer(&s_boot_timer);
                    btstack_run_loop_set_timer_handler(&s_boot_timer, boot_connect_handler);
                    btstack_run_loop_set_timer(&s_boot_timer, 500);
                    btstack_run_loop_add_timer(&s_boot_timer);
                }
                else
                {
                    gap_inquiry_start(10);
                }
            }
            break;

        case GAP_EVENT_INQUIRY_RESULT:
        {
            bd_addr_t addr;
            gap_event_inquiry_result_get_bd_addr(packet, addr);

            /* 控制器偶尔上报全零地址，过滤掉避免污染扫描列表。 */
            if ((addr[0] | addr[1] | addr[2] | addr[3] | addr[4] | addr[5]) == 0U)
            {
                break;
            }

            const uint32_t cod = gap_event_inquiry_result_get_class_of_device(packet);
            const uint8_t  major = (uint8_t)((cod >> 8) & 0x1FU);

            char name[32] = {0};
            if (gap_event_inquiry_result_get_name_available(packet))
            {
                int len = gap_event_inquiry_result_get_name_len(packet);
                const uint8_t *name_ptr = gap_event_inquiry_result_get_name(packet);
                if (name_ptr != NULL && len > 0)
                {
                    if (len > (int)sizeof(name) - 1)
                    {
                        len = (int)sizeof(name) - 1;
                    }
                    memcpy(name, name_ptr, (size_t)len);
                    name[len] = '\0';
                }
            }

            scan_name_add(addr, name);

            if (s_scan_cb != NULL)
            {
                s_scan_cb(addr, name, major);
            }

            /* 通用自动选择：优先已保存(MRU)的设备；没有任何保存记录时
               才选第一个带名字的 Audio/Video 设备做首次配对。这样不会
               在已有配对设备时误选现场其它耳机。手动扫描模式只上报，
               由主机 UI 选择后再配对。 */
            if (!s_manual_scan && !s_scan_peer_valid && major == 0x04U &&
                name[0] != '\0' &&
                (mac_is_saved(addr) || !have_saved_peer()))
            {
                memcpy(s_scan_peer, addr, sizeof(bd_addr_t));
                s_scan_peer_valid = true;
                if (!mac_is_saved(addr))
                {
                    settings_saved_add(addr, name);
                }
            }
            break;
        }

        case GAP_EVENT_INQUIRY_COMPLETE:
            if (s_manual_scan)
            {
                s_manual_scan = false;
                emit_event("EVT SCAN_END");
                break;
            }
            if (s_con_handle != HCI_CON_HANDLE_INVALID)
            {
                /* 已经连上了（例如刚手动 pair）：不要再为同一只耳机
                   发起第二条 ACL，否则会把正在播放的流打断。 */
                ULOG_LITE("already connected, ignoring inquiry complete\n");
                break;
            }
            if (s_scan_peer_valid)
            {
                memcpy(s_peer_addr, s_scan_peer, sizeof(bd_addr_t));
                /* 不主动认证/加密，直接建 SDP/AVDTP。
                   Bluedroid 对照实验证明 AirPods 接受未加密链路上的
                   A2DP 连接。 */
                s_bonding                     = false;
                s_pending_avdtp_after_bonding = false;
                s_security_pending            = false;
                s_auth_done                   = false;
                s_avdtp_retry_sent            = false;
                s_sdp_retries                 = 0U;
                media_tracker.avdtp_cid       = 0U;
                /* 不预删 key：正常情况下直接用已保存的 key 认证。
                   只有认证失败 0x05（耳机侧已删除）时才由
                   AUTHENTICATION_COMPLETE 分支删除并重走 SSP。 */
                apply_slot_audio_cfg(s_peer_addr);
                const int st = hci_send_cmd(&hci_create_connection, s_peer_addr,
                                            hci_usable_acl_packet_types(), 1, 0, 0, 0);
                if (st == 0)
                {
                    s_connect_pending = true;
                }
                else
                {
                    ULOG_LITE("inquiry create_connection rejected (%d)\n", st);
                }
            }
            else
            {
                /* 用户自主选择：扫描结束没有目标就停止，不反复扫描。 */
                ULOG_LITE("no audio device\n");
                emit_event("EVT SCAN_END");
            }
            break;

        case GAP_EVENT_DEDICATED_BONDING_COMPLETED:
            ULOG_LITE("dedicated bonding complete, waiting ACL teardown\n");
            /* dedicated bonding 完成后会主动断开 ACL；必须等断开事件，
               再在新的 ACL 上发起 AVDTP，否则 AVDTP 建在将死的链路上。 */
            s_bonding                     = false;
            s_pending_avdtp_after_bonding = true;
            break;

        case HCI_EVENT_CONNECTION_COMPLETE:
        {
            s_connect_pending = false;
            const uint8_t status = hci_event_connection_complete_get_status(packet);
            if (status != 0U)
            {
                if (s_boot_retry_active && s_boot_retries < 6U)
                {
                    ULOG_LITE("boot ACL failed 0x%02x, retry %u in 1 s\n",
                           status, s_boot_retries + 1U);
                    btstack_run_loop_set_timer_handler(&s_boot_timer, boot_connect_handler);
                    btstack_run_loop_set_timer(&s_boot_timer, 1000);
                    btstack_run_loop_add_timer(&s_boot_timer);
                    break;
                }
                if (s_boot_retry_active)
                {
                    /* 最后一次 boot 尝试也失败：再进 boot handler，耗尽后 IDLE，
                       不自动扫描别的耳机。 */
                    btstack_run_loop_remove_timer(&s_boot_timer);
                    btstack_run_loop_set_timer_handler(&s_boot_timer, boot_connect_handler);
                    btstack_run_loop_set_timer(&s_boot_timer, 1000);
                    btstack_run_loop_add_timer(&s_boot_timer);
                    break;
                }
                if (s_pending_slot != 0U && s_slot_reconnect_attempts < 3U)
                {
                    ++s_slot_reconnect_attempts;
                    ULOG_LITE("slot %u connect failed 0x%02x, retry %u/3\n",
                           (unsigned)s_pending_slot, status,
                           (unsigned)s_slot_reconnect_attempts);
                    btstack_run_loop_remove_timer(&s_slot_timer);
                    btstack_run_loop_set_timer_handler(&s_slot_timer, slot_connect_handler);
                    btstack_run_loop_set_timer(&s_slot_timer, 1000);
                    btstack_run_loop_add_timer(&s_slot_timer);
                    break;
                }
                if (s_pending_slot != 0U)
                {
                    /* 槽位/配对连接重试耗尽：停下，等用户操作。 */
                    ULOG_LITE("slot connect failed, giving up\n");
                    if (s_pair_slot != 0U)
                    {
                        emit_event("EVT PAIR %u err", (unsigned)s_pair_slot);
                        s_pair_slot = 0U;
                        btstack_run_loop_remove_timer(&s_pair_timer);
                    }
                    s_pending_slot            = 0U;
                    s_slot_reconnect_attempts = 0U;
                    emit_state("idle");
                    break;
                }
                s_pending_slot            = 0U;
                s_slot_reconnect_attempts = 0U;
                ULOG_LITE("ACL connect failed: 0x%02x, idle\n", status);
                emit_state("idle");
                break;
            }
            s_boot_retry_active      = false;
            s_slot_reconnect_attempts = 0U;

            bd_addr_t addr;
            hci_event_connection_complete_get_bd_addr(packet, addr);
            const uint16_t new_handle =
                hci_event_connection_complete_get_connection_handle(packet);
            const int new_slot = pair_slots_find_by_mac(addr);
            const bool pairing_active = (s_pair_slot != 0U);
            const bool pair_match =
                pairing_active && (memcmp(addr, s_pair_mac, 6U) == 0);
            const bool wanted =
                pair_match ||
                (!pairing_active && !s_user_disconnect &&
                 (s_pending_slot != 0U
                      ? (new_slot == (int)s_pending_slot)
                      : (new_slot > 0 &&
                         (s_con_handle == HCI_CON_HANDLE_INVALID ||
                          new_slot == (int)pair_slots_cur()))));

            /* 只允许当前目标耳机在线。其它耳机开盖主动连上来、或旧目标
               在用户切槽后才连上时，拒绝它，避免它把槽位配置搅乱。
               拒绝后 DISCONNECTION_COMPLETE 会按 s_pending_slot 重拨。 */
            if (!wanted)
            {
                ULOG_LITE("reject unsolicited ACL from %s (slot %d, cur %u)\n",
                       bd_addr_to_str(addr), new_slot, (unsigned)pair_slots_cur());
                btstack_run_loop_remove_timer(&s_slot_timer);
                if (pairing_active)
                {
                    /* 配对目标仍等待：拒绝这个非目标 ACL，等断开完成后
                       按 pair_connect_handler 重拨 s_pair_mac。 */
                    s_pair_wait_disconnect = true;
                    btstack_run_loop_remove_timer(&s_pair_retry_timer);
                    if (s_con_handle != HCI_CON_HANDLE_INVALID && s_con_handle != new_handle)
                    {
                        gap_disconnect(s_con_handle);
                    }
                }
                gap_disconnect(new_handle);
                break;
            }
            /* 目标已连上：取消等待中的槽位/开机定时器和旧链路残留一次性
               定时器，避免误断开或污染新连接。 */
            btstack_run_loop_remove_timer(&s_slot_timer);
            btstack_run_loop_remove_timer(&s_boot_timer);
            s_boot_retry_active = false;
            cancel_link_timers();
            if (s_con_handle != HCI_CON_HANDLE_INVALID && s_con_handle != new_handle)
            {
                ULOG_LITE("ACL switch: drop old 0x%04x, accept 0x%04x\n",
                       s_con_handle, new_handle);
                /* 旧链路的 DISCONNECTION_COMPLETE 稍后到达时会被
                   s_con_handle 已更新成新句柄的“过期事件”保护忽略，
                   所以必须在这里释放旧编码：否则它的编码任务会继续
                   跑在共享 PCM slot/FDK 句柄上，和新链路的编码打架。 */
                audio_link_quiesce("acl-switch");
                {
                    const codec_ops_t *ops = codec_by_id(cur_codec);
                    if (ops != NULL && ops->release != NULL)
                    {
                        ops->release();
                    }
                    cur_codec = CODEC_ID_NONE;
                }
                codec_pkt_pool_reclaim_orphan();
                usb_audio_clear_request();
                audio_slot_request_flush(false);
                s_connected            = false;
                media_tracker.avdtp_cid = 0U;
                media_tracker.avrcp_cid = 0U;
                gap_disconnect(s_con_handle);
            }

            memcpy(s_peer_addr, addr, sizeof(bd_addr_t));
            taskENTER_CRITICAL(&s_afh_mux);
            s_remote_features_valid = false;
            s_remote_features_handle = 0U;
            memset(s_remote_features, 0, sizeof(s_remote_features));
            taskEXIT_CRITICAL(&s_afh_mux);
            /* 耳机主动发起 ACL（开盖直连）也必须加载它自己槽位的编码/TX，
               否则会沿用上一副耳机的配置。 */
            apply_slot_audio_cfg(s_peer_addr);
            s_con_handle = new_handle;
            ULOG_LITE("ACL connected: %s handle 0x%04x\n",
                   bd_addr_to_str(s_peer_addr), s_con_handle);
            gap_inquiry_stop();
            /* 记住最后连接的设备，下次上电直接回连，不再扫描配对。 */
            settings_saved_add(s_peer_addr, "");
            /* 不在这里删 key：耳机断线重连时会用现有 key 直接认证；
               只有扫描配对流程（inquiry complete）才删旧 key 强制重配。 */
            s_auth_done        = false;
            s_security_pending = true;
            s_sdp_retries      = 0U;
            /* 先认证（AirPods 需要配对），但不要加密：Orca 的
               Set Connection Encryption 只回 Command Status，不产生
               Encryption Change，随后 AirPods 会主动断开。认证完成的
               未加密链路足够跑 A2DP（Bluedroid 对照实验已证明）。 */
            gap_request_security_level(s_con_handle, LEVEL_2);
            /* 兜底：如果对端不触发认证，5 秒后仍然直接发 SDP。 */
            btstack_run_loop_remove_timer(&s_acl_settle_timer);
            btstack_run_loop_set_timer_handler(&s_acl_settle_timer, acl_settle_handler);
            btstack_run_loop_set_timer(&s_acl_settle_timer, 5000);
            btstack_run_loop_add_timer(&s_acl_settle_timer);
            break;
        }

        case HCI_EVENT_PIN_CODE_REQUEST:
        {
            bd_addr_t addr;
            hci_event_pin_code_request_get_bd_addr(packet, addr);
            gap_pin_code_response(addr, "0000");
            break;
        }

        case HCI_EVENT_IO_CAPABILITY_REQUEST:
        {
            bd_addr_t addr;
            hci_event_io_capability_request_get_bd_addr(packet, addr);
            break;
        }

        case HCI_EVENT_LINK_KEY_REQUEST:
            break;

        case HCI_EVENT_LINK_KEY_NOTIFICATION:
            break;

        case HCI_EVENT_COMMAND_STATUS:
        {
            const uint16_t opcode = hci_event_command_status_get_command_opcode(packet);
            if (opcode == HCI_OPCODE_HCI_CREATE_CONNECTION)
            {
                /* 控制器可能用 Command Status error 直接拒绝 Create
                   Connection；BTstack 的 hci_handle_connection_failed()
                   只释放连接对象，不产生 Connection Complete，因此必须
                   在这里清掉 s_connect_pending 并重试，否则单连接池守卫
                   会永久卡住。 */
                const uint8_t status = hci_event_command_status_get_status(packet);
                if (status != 0U)
                {
                    s_connect_pending = false;
                    ULOG_LITE("create_connection rejected by Command Status 0x%02x\n",
                              status);
                    if (s_boot_retry_active)
                    {
                        btstack_run_loop_remove_timer(&s_boot_timer);
                        btstack_run_loop_set_timer_handler(&s_boot_timer, boot_connect_handler);
                        btstack_run_loop_set_timer(&s_boot_timer, 1000);
                        btstack_run_loop_add_timer(&s_boot_timer);
                    }
                    else if (s_pending_slot != 0U && s_slot_reconnect_attempts < 3U)
                    {
                        ++s_slot_reconnect_attempts;
                        ULOG_LITE("slot %u connect failed 0x%02x, retry %u/3\n",
                                  (unsigned)s_pending_slot, status,
                                  (unsigned)s_slot_reconnect_attempts);
                        btstack_run_loop_remove_timer(&s_slot_timer);
                        btstack_run_loop_set_timer_handler(&s_slot_timer, slot_connect_handler);
                        btstack_run_loop_set_timer(&s_slot_timer, 1000);
                        btstack_run_loop_add_timer(&s_slot_timer);
                    }
                    else if (s_pending_slot != 0U)
                    {
                        ULOG_LITE("slot connect failed, giving up\n");
                        if (s_pair_slot != 0U)
                        {
                            emit_event("EVT PAIR %u err", (unsigned)s_pair_slot);
                            s_pair_slot = 0U;
                            btstack_run_loop_remove_timer(&s_pair_timer);
                        }
                        s_pending_slot = 0U;
                        s_slot_reconnect_attempts = 0U;
                        emit_state("idle");
                    }
                    else
                    {
                        emit_state("idle");
                    }
                }
            }
            else if (opcode == HCI_OPCODE_HCI_CHANGE_CONNECTION_PACKET_TYPE)
            {
                audio_trace_add(AUDIO_TRACE_PKT_TYPE, 0x0002U,
                                hci_event_command_status_get_status(packet), 0U);
            }
            else if (opcode == 0x0C3FU)
            {
                const uint8_t st = hci_event_command_status_get_status(packet);
                afh_note_command_status(st, false);
                ULOG_LITE("afh host classification status: 0x%02x\n", (unsigned)st);
            }
            else if (opcode == HCI_OPCODE_HCI_SET_CONNECTION_ENCRYPTION)
            {
                const uint8_t status = hci_event_command_status_get_status(packet);
                if (status == 0U)
                {
                    /* Orca 不发 Encryption Change。必须在耳机发起非 SDP
                       L2CAP 之前把 BTstack 的“已加密”状态补上，否则
                       l2cap 会按 Security Mode 4 以 0x16 断开链路。 */
                    hci_connection_t *conn = hci_connection_for_handle(s_con_handle);
                    if (conn != NULL)
                    {
                        conn->authentication_flags |= AUTH_FLAG_CONNECTION_ENCRYPTED;
                        conn->encryption_key_size = 16;
                        conn->encryption_key_type = conn->link_key_type;
                    }
                    btstack_run_loop_remove_timer(&s_enc_probe_timer);
                    btstack_run_loop_set_timer_handler(&s_enc_probe_timer, enc_probe_handler);
                    btstack_run_loop_set_timer(&s_enc_probe_timer, 500);
                    btstack_run_loop_add_timer(&s_enc_probe_timer);
                }
            }
            break;
        }

        case HCI_EVENT_COMMAND_COMPLETE:
        {
            const uint16_t opcode = hci_event_command_complete_get_command_opcode(packet);
            if (opcode == HCI_OPCODE_HCI_READ_ENCRYPTION_KEY_SIZE)
            {
                const uint8_t *r = hci_event_command_complete_get_return_parameters(packet);
                const uint8_t status = r[0];
                const uint8_t key_size = r[3];
                if (status == 0U && key_size >= 16U)
                {
                    hci_connection_t *conn = hci_connection_for_handle(s_con_handle);
                    if (conn != NULL)
                    {
                        conn->authentication_flags |= AUTH_FLAG_CONNECTION_ENCRYPTED;
                        conn->encryption_key_size = key_size;
                        conn->encryption_key_type = conn->link_key_type;
                    }
                    btstack_run_loop_remove_timer(&s_avdtp_retry_timer);
                    btstack_run_loop_set_timer_handler(&s_avdtp_retry_timer, avdtp_retry_handler);
                    btstack_run_loop_set_timer(&s_avdtp_retry_timer, 500);
                    btstack_run_loop_add_timer(&s_avdtp_retry_timer);
                }
            }
            else if (opcode == HCI_OPCODE_HCI_CHANGE_CONNECTION_PACKET_TYPE)
            {
                const uint8_t *r = hci_event_command_complete_get_return_parameters(packet);
                ULOG_LITE("packet type set: status=%u\n", (unsigned)r[0]);
            }
            else if (opcode == 0x0C3FU)
            {
                const uint8_t *r = hci_event_command_complete_get_return_parameters(packet);
                afh_note_command_status(r[0], true);
                ULOG_LITE("afh host classification: status=0x%02x\n",
                          (unsigned)r[0]);
            }
            break;
        }

        case HCI_EVENT_READ_REMOTE_SUPPORTED_FEATURES_COMPLETE:
        {
            const uint16_t feat_handle = little_endian_read_16(packet, 3);
            if (size >= 13U && packet[2] == 0U &&
                s_con_handle != HCI_CON_HANDLE_INVALID && feat_handle == s_con_handle)
            {
                uint8_t cap = 0U, cls = 0U;
                taskENTER_CRITICAL(&s_afh_mux);
                memcpy(s_remote_features, &packet[5], sizeof(s_remote_features));
                s_remote_features_handle = feat_handle;
                s_remote_features_valid = true;
                cap = (s_remote_features[4] & 0x08U) ? 1U : 0U;
                cls = (s_remote_features[4] & 0x10U) ? 1U : 0U;
                taskEXIT_CRITICAL(&s_afh_mux);
                /* byte4 bit3/bit4: AFH capable/classification (slave role). */
                ULOG_LITE("remote AFH: cap=%u class=%u\n", cap, cls);
            }
            break;
        }

        case HCI_EVENT_SIMPLE_PAIRING_COMPLETE:
            break;

        case HCI_EVENT_AUTHENTICATION_COMPLETE:
        {
            const uint8_t auth_status = hci_event_authentication_complete_get_status(packet);
            s_security_pending = false;
            if (auth_status == 0U)
            {
                s_auth_done = true;
                /* Host_Buffer_Size 修好之后，重新走 BTstack 标准流程：
                   认证完成 -> BTstack 自动发 Set Connection Encryption ->
                   等 Encryption Change -> 再发 AVDTP。AirPods 在未加密
                   链路上会对 AVDTP 回 Authentication Failure。 */
                btstack_run_loop_remove_timer(&s_acl_settle_timer);
            }
            else
            {
                /* 耳机进入配对模式后可能已经删掉它那侧的 link key，我们
                   还在用 NVS 里的旧 key，认证必然 0x05。删掉旧 key 后重连，
                   让控制器重新走 SSP 配对。 */
                ULOG_LITE("auth failed 0x%02x, dropping stale link key and reconnecting\n",
                       auth_status);
                btstack_run_loop_remove_timer(&s_acl_settle_timer);
                if (s_tlv_link_key_db != NULL &&
                    s_tlv_link_key_db->delete_link_key != NULL)
                {
                    s_tlv_link_key_db->delete_link_key(s_peer_addr);
                }
                if (s_con_handle != HCI_CON_HANDLE_INVALID)
                {
                    audio_link_quiesce("auth-fail");
                    gap_disconnect(s_con_handle);
                }
                else
                {
                    s_scan_peer_valid = false;
                    gap_inquiry_start(10);
                }
            }
            break;
        }

        case HCI_EVENT_USER_CONFIRMATION_REQUEST:
            break;

        case HCI_EVENT_ENCRYPTION_CHANGE:
        {
            const uint8_t enc_status = hci_event_encryption_change_get_status(packet);
            const uint8_t enc_enabled = hci_event_encryption_change_get_encryption_enabled(packet);
            s_security_pending = false;
            if (!s_bonding && enc_status == 0U && enc_enabled != 0U)
            {
                btstack_run_loop_remove_timer(&s_acl_settle_timer);
                btstack_run_loop_remove_timer(&s_avdtp_retry_timer);
                btstack_run_loop_set_timer_handler(&s_avdtp_retry_timer, avdtp_retry_handler);
                btstack_run_loop_set_timer(&s_avdtp_retry_timer, 500);
                btstack_run_loop_add_timer(&s_avdtp_retry_timer);
            }
            break;
        }

        case GAP_EVENT_RSSI_MEASUREMENT:
            ULOG_LITE("RSSI: handle=0x%04x rssi=%d dBm\n",
                   gap_event_rssi_measurement_get_con_handle(packet),
                   (int)gap_event_rssi_measurement_get_rssi(packet));
            break;

        case HCI_EVENT_CONNECTION_PACKET_TYPE_CHANGED:
            audio_trace_add(AUDIO_TRACE_PKT_TYPE, 0x0003U,
                            hci_event_connection_packet_type_changed_get_packet_types(packet),
                            hci_event_connection_packet_type_changed_get_status(packet));
            ULOG_LITE("packet type: handle=0x%04x types=0x%04x status=%u\n",
                   hci_event_connection_packet_type_changed_get_handle(packet),
                   hci_event_connection_packet_type_changed_get_packet_types(packet),
                   hci_event_connection_packet_type_changed_get_status(packet));
            break;

        case HCI_EVENT_DISCONNECTION_COMPLETE:
        {
            const uint16_t disc_handle =
                hci_event_disconnection_complete_get_connection_handle(packet);
            ULOG_LITE("ACL disconnected: handle 0x%04x reason 0x%02x (current 0x%04x)\n",
                   disc_handle,
                   hci_event_disconnection_complete_get_reason(packet),
                   s_con_handle);
            /* 切换耳机时旧链路可能晚于新链路完成断开；不能让它清掉
               新耳机的 A2DP/编码状态。 */
            if (s_con_handle != HCI_CON_HANDLE_INVALID && disc_handle != s_con_handle)
            {
                ULOG_LITE("ignore stale ACL disconnect 0x%04x\n", disc_handle);
                break;
            }
            cancel_link_timers();
            s_rejected_codec_mask  = 0U;
            s_start_reject_retries = 0U;
            s_start_cmd_retries    = 0U;
            audio_link_quiesce("acl-disconnect");
            {
                const codec_ops_t *ops = codec_by_id(cur_codec);
                if (ops != NULL && ops->release != NULL)
                {
                    ops->release();
                }
                cur_codec = CODEC_ID_NONE;
                codec_pkt_pool_reclaim_orphan();
                usb_audio_clear_request();
            }
            s_connected = false;
            s_con_handle = HCI_CON_HANDLE_INVALID;
            afh_clear_remote_features();
            btstack_run_loop_remove_timer(&s_avrcp_delay_timer);
            s_auth_done = false;
            s_avdtp_retry_sent = false;
            s_security_pending = false;
            s_sdp_retries = 0U;
            s_stream_start_pending = false;
            s_pkt_type_forced = false;
            media_tracker.avdtp_cid = 0U;
            media_tracker.avrcp_cid = 0U;
            audio_slot_request_flush(false);
            audio_slot_queue_release();

            if (s_bonding)
            {
                /* dedicated bonding 在完成前被对端断开（加密未成立）：
                   清掉状态并重新扫描，避免引擎卡死。 */
                ULOG_LITE("bonding ACL lost before completion, rescanning\n");
                s_bonding                     = false;
                s_pending_avdtp_after_bonding = false;
                s_security_pending            = false;
                btstack_run_loop_set_timer_handler(&s_rescan_timer, rescan_timer_handler);
                btstack_run_loop_set_timer(&s_rescan_timer, 1000);
                btstack_run_loop_add_timer(&s_rescan_timer);
                break;
            }

            if (s_pending_avdtp_after_bonding)
            {
                /* bonding 的 ACL 已断开：现在用新 key 建 AVDTP。
                   延迟 500 ms，等控制器清完旧链路。 */
                s_pending_avdtp_after_bonding = false;
                s_security_pending            = false;
                s_auth_done                   = false;
                s_avdtp_retry_sent            = false;
                btstack_run_loop_remove_timer(&s_avdtp_retry_timer);
                btstack_run_loop_set_timer_handler(&s_avdtp_retry_timer, avdtp_retry_handler);
                btstack_run_loop_set_timer(&s_avdtp_retry_timer, 500);
                btstack_run_loop_add_timer(&s_avdtp_retry_timer);
                break;
            }

            /* 配对流程主动断开旧耳机：断开后继续连目标 MAC。 */
            if (s_pair_slot != 0U)
            {
                if (s_pair_wait_disconnect)
                {
                    s_pair_wait_disconnect = false;
                    btstack_run_loop_remove_timer(&s_slot_timer);
                    btstack_run_loop_set_timer_handler(&s_slot_timer, pair_connect_handler);
                    btstack_run_loop_set_timer(&s_slot_timer, 500);
                    btstack_run_loop_add_timer(&s_slot_timer);
                    break;
                }
                emit_event("EVT PAIR %u err", (unsigned)s_pair_slot);
                s_pair_slot = 0U;
                btstack_run_loop_remove_timer(&s_pair_timer);
            }

            /* 槽位切换：目标已记录在 s_pending_slot，断开后 500 ms 连接。 */
            if (s_pending_slot != 0U)
            {
                ULOG_LITE("slot switch: link down, dial slot %u in 500 ms\n",
                       (unsigned)s_pending_slot);
                btstack_run_loop_remove_timer(&s_slot_timer);
                btstack_run_loop_set_timer_handler(&s_slot_timer, slot_connect_handler);
                btstack_run_loop_set_timer(&s_slot_timer, 500);
                btstack_run_loop_add_timer(&s_slot_timer);
                emit_state("connecting");
                break;
            }

            /* 用户主动断开：不重连。 */
            if (s_user_disconnect)
            {
                s_user_disconnect         = false;
                s_slot_reconnect_attempts = 0U;
                emit_state("idle");
                break;
            }

            /* 耳机主动断开：重连当前槽位，最多 3 次。 */
            {
                const uint8_t cur = pair_slots_cur();
                pair_slot_t   ps;
                if (s_slot_reconnect_attempts < 3U && cur != 0U &&
                    pair_slots_get(cur, &ps))
                {
                    ++s_slot_reconnect_attempts;
                    s_pending_slot = cur;
                    ULOG_LITE("headset lost, reconnect slot %u (%u/3)\n",
                           (unsigned)cur, (unsigned)s_slot_reconnect_attempts);
                    btstack_run_loop_remove_timer(&s_slot_timer);
                    btstack_run_loop_set_timer_handler(&s_slot_timer, slot_connect_handler);
                    btstack_run_loop_set_timer(&s_slot_timer, 1000);
                    btstack_run_loop_add_timer(&s_slot_timer);
                    emit_state("connecting");
                    break;
                }
            }
            s_slot_reconnect_attempts = 0U;

            /* 不要立刻重拨：耳机可能还在配对态，立即重连会反复 L2CAP 超时。
               重新扫描，等下一轮 inquiry 再拨。 */
            s_scan_peer_valid = false;
            emit_state("idle");
            break;
        }

        default:
            break;
    }
}

/* ==================== AVRCP ==================== */

static void avrcp_target_handler(uint8_t packet_type, uint16_t channel, uint8_t *packet, uint16_t size)
{
    (void)channel;
    (void)size;

    if (packet_type != HCI_EVENT_PACKET || hci_event_packet_get_type(packet) != HCI_EVENT_AVRCP_META)
    {
        return;
    }

    if (packet[2] != AVRCP_SUBEVENT_OPERATION)
    {
        return;
    }

    const uint8_t avrcp_op =
        avrcp_subevent_operation_get_operation_id(packet);
    const uint8_t avrcp_pressed =
        avrcp_subevent_operation_get_button_pressed(packet);

    /* BTstack 对一次按键会发 press 和 release 两个 OPERATION。
       HID 媒体键只需要 press；release 只用于检测耳机 controller 的
       异常 release 风暴（实测会 ~200 次/秒刷 p=0，导致后续 press
       发不出来）。300 ms 内超过 20 个 release 即重置 AVRCP。 */
    if (avrcp_pressed == 0U)
    {
        const uint32_t rel_now = btstack_run_loop_get_time_ms();
        if (s_avrcp_release_win_ms == 0U ||
            (rel_now - s_avrcp_release_win_ms) > 300U)
        {
            s_avrcp_release_win_ms = rel_now;
            s_avrcp_release_count = 0U;
        }
        if (++s_avrcp_release_count >= 20U)
        {
            /* 只记录，不断开：断开期间耳机后续 press 会被丢掉，用户表现
               为“按几次才生效一次”。真正的风暴触发条件是 A2DP SUSPEND，
               已在 USB stream stop 路径避免。 */
            emit_event("EVT AVRCP release storm (%u)",
                       (unsigned)s_avrcp_release_count);
            s_avrcp_release_count = 0U;
            s_avrcp_release_win_ms = 0U;
        }
        return;
    }

    emit_event("EVT AVRCP op %u p=1", (unsigned)avrcp_op);

    const uint32_t now = btstack_run_loop_get_time_ms();
    if (s_last_avrcp_op_ms != 0U && (now - s_last_avrcp_op_ms) < 250U)
    {
        return;
    }
    s_last_avrcp_op_ms = now;

    switch (avrcp_op)
    {
        case AVRCP_OPERATION_ID_PLAY:
        case AVRCP_OPERATION_ID_PAUSE:
            usb_hid_consumer(0x00CD);
            break;
        case AVRCP_OPERATION_ID_STOP:
            usb_hid_consumer(0x00B7);
            break;
        case AVRCP_OPERATION_ID_FORWARD:
            usb_hid_consumer(0x00B5);
            break;
        case AVRCP_OPERATION_ID_BACKWARD:
            usb_hid_consumer(0x00B6);
            break;
        default:
            break;
    }
}

static void avrcp_controller_handler(uint8_t packet_type, uint16_t channel, uint8_t *packet, uint16_t size)
{
    (void)channel;
    (void)size;

    if (packet_type != HCI_EVENT_PACKET || hci_event_packet_get_type(packet) != HCI_EVENT_AVRCP_META)
    {
        return;
    }

    if (packet[2] == AVRCP_SUBEVENT_CONNECTION_ESTABLISHED)
    {
        const uint8_t st = avrcp_subevent_connection_established_get_status(packet);
        const uint16_t cid = avrcp_subevent_connection_established_get_avrcp_cid(packet);
        if (st == 0U)
        {
            media_tracker.avrcp_cid = cid;
            s_avrcp_retries = 0U;
            s_avrcp_pending = false;
            btstack_run_loop_remove_timer(&s_avrcp_retry_timer);
            set_bt_volume(media_tracker.volume);
            (void)avrcp_controller_enable_notification(
                cid, AVRCP_NOTIFICATION_EVENT_VOLUME_CHANGED);
        }
        else
        {
            media_tracker.avrcp_cid = 0U;
            s_avrcp_pending = false;
            if (s_connected && s_avrcp_retries < 6U)
            {
                btstack_run_loop_remove_timer(&s_avrcp_retry_timer);
                btstack_run_loop_set_timer_handler(&s_avrcp_retry_timer,
                                                   avrcp_retry_handler);
                btstack_run_loop_set_timer(&s_avrcp_retry_timer, 1500);
                btstack_run_loop_add_timer(&s_avrcp_retry_timer);
            }
        }
    }
    else if (packet[2] == AVRCP_SUBEVENT_CONNECTION_RELEASED)
    {
        media_tracker.avrcp_cid = 0U;
        s_avrcp_pending = false;
        if (s_connected && s_avrcp_retries < 6U)
        {
            btstack_run_loop_remove_timer(&s_avrcp_retry_timer);
            btstack_run_loop_set_timer_handler(&s_avrcp_retry_timer,
                                               avrcp_retry_handler);
            btstack_run_loop_set_timer(&s_avrcp_retry_timer, 1500);
            btstack_run_loop_add_timer(&s_avrcp_retry_timer);
        }
    }
    else if (packet[2] == AVRCP_SUBEVENT_NOTIFICATION_VOLUME_CHANGED)
    {
        media_tracker.volume = avrcp_subevent_notification_volume_changed_get_absolute_volume(packet);
        s_avrcp_volume_changed = true;
        bt_volume_save(media_tracker.volume);
        usb_audio_set_host_volume(media_tracker.volume);
        emit_event("EVT VOL %u", (unsigned)get_bt_volume_pct());
    }
}

/* ==================== 对外 API ==================== */

void a2dp_source_main_work(void)
{
}

void a2dp_source_selfheal_init(void)
{
}

void a2dp_source_on_aap_wake(void)
{
    if (s_connected && !s_streaming)
    {
        (void)request_stream_start("aap-wake");
    }
}

void a2dp_source_apply_eld_rate(void)
{
}

static void afh_note_command_status(uint8_t status, bool complete)
{
    taskENTER_CRITICAL(&s_afh_mux);
    s_afh_cmd_status = status;
    /* 只有成功 Command Complete 才提交当前 host map；Command Status 错误
       或失败结果不覆盖已生效的 map，并释放 in-flight 以便下次重试。 */
    if (complete || status != 0U)
    {
        if (s_afh_in_flight)
        {
            if (complete && status == 0U)
            {
                memcpy(s_afh_host_map, s_afh_inflight_map,
                       sizeof(s_afh_host_map));
                s_afh_host_map_sent = true;
            }
            s_afh_in_flight = false;
        }
    }
    taskEXIT_CRITICAL(&s_afh_mux);
}

static void afh_clear_remote_features(void)
{
    taskENTER_CRITICAL(&s_afh_mux);
    s_remote_features_valid = false;
    s_remote_features_handle = 0U;
    memset(s_remote_features, 0, sizeof(s_remote_features));
    taskEXIT_CRITICAL(&s_afh_mux);
}

/* 在 BT 主线程发起 0x0C3F；同一时刻只允许一个命令在途，避免后一条
   命令覆盖前一条的完成状态。 */
static bool afh_start_command(const uint8_t map[10])
{
    if (map == NULL || !bt_on_main_thread())
    {
        return false;
    }
    bool busy = false;
    taskENTER_CRITICAL(&s_afh_mux);
    busy = s_afh_in_flight;
    taskEXIT_CRITICAL(&s_afh_mux);
    if (busy)
    {
        return false;
    }

    const uint16_t w0 = (uint16_t)(map[0] | ((uint16_t)map[1] << 8));
    const uint16_t w1 = (uint16_t)(map[2] | ((uint16_t)map[3] << 8));
    const uint16_t w2 = (uint16_t)(map[4] | ((uint16_t)map[5] << 8));
    const uint16_t w3 = (uint16_t)(map[6] | ((uint16_t)map[7] << 8));
    const uint16_t w4 = (uint16_t)(map[8] | ((uint16_t)map[9] << 8));
    const int rc = hci_send_cmd(&s_hci_set_afh_host_classification,
                                w0, w1, w2, w3, w4);
    taskENTER_CRITICAL(&s_afh_mux);
    if (rc == 0)
    {
        memcpy(s_afh_inflight_map, map, sizeof(s_afh_inflight_map));
        s_afh_in_flight = true;
        s_afh_cmd_status = 0xFEU; /* pending Command Complete */
    }
    else
    {
        s_afh_cmd_status = (uint8_t)rc;
    }
    taskEXIT_CRITICAL(&s_afh_mux);
    if (rc == 0)
    {
        ULOG_LITE("afh host classification sent\n");
    }
    else
    {
        ULOG_LITE("afh host classification rejected rc=%d\n", rc);
    }
    return rc == 0;
}

/* BT 主线程 drain：取出控制台排队的一次 AFH 请求并发送。 */
void a2dp_source_apply_afh_pending(void)
{
    uint8_t map[10];
    bool have = false;
    taskENTER_CRITICAL(&s_afh_mux);
    if (s_afh_req_pending)
    {
        memcpy(map, s_afh_req_map, sizeof(map));
        s_afh_req_pending = false;
        have = true;
    }
    taskEXIT_CRITICAL(&s_afh_mux);
    if (have)
    {
        (void)afh_start_command(map);
    }
}

/* 控制台任务调用：先占住单请求槽，避免同一串口突发里的第二条命令
   被静默丢弃并返回虚假的 OK。 */
bool a2dp_source_console_afh_set(const uint8_t map[10])
{
    if (map == NULL)
    {
        return false;
    }
    if (bt_on_main_thread())
    {
        return afh_start_command(map);
    }
    bool queued = false;
    taskENTER_CRITICAL(&s_afh_mux);
    if (!s_afh_req_pending && !s_afh_in_flight)
    {
        memcpy(s_afh_req_map, map, sizeof(s_afh_req_map));
        s_afh_req_pending = true;
        queued = true;
    }
    taskEXIT_CRITICAL(&s_afh_mux);
    if (!queued)
    {
        return false;
    }
    if (!bt_post_simple(BT_CMD_AFH_SET))
    {
        taskENTER_CRITICAL(&s_afh_mux);
        if (s_afh_req_pending)
        {
            s_afh_req_pending = false;
        }
        taskEXIT_CRITICAL(&s_afh_mux);
        return false;
    }
    return true;
}

void a2dp_source_get_afh_info(uint8_t map[10], uint8_t *cmd_status, bool *sent,
                              uint8_t remote_features[8], bool *remote_valid)
{
    taskENTER_CRITICAL(&s_afh_mux);
    if (map != NULL)
    {
        memcpy(map, s_afh_host_map, sizeof(s_afh_host_map));
    }
    if (cmd_status != NULL)
    {
        *cmd_status = s_afh_cmd_status;
    }
    if (sent != NULL)
    {
        *sent = s_afh_host_map_sent;
    }
    if (remote_valid != NULL)
    {
        *remote_valid = s_remote_features_valid;
    }
    if (remote_features != NULL)
    {
        if (s_remote_features_valid)
        {
            memcpy(remote_features, s_remote_features, sizeof(s_remote_features));
        }
        else
        {
            memset(remote_features, 0, 8U);
        }
    }
    taskEXIT_CRITICAL(&s_afh_mux);
}

/* Debug helper for bug-reproduction branch, runs on the BTstack main thread. */
void a2dp_source_repro_btstack(void)
{
    if (!bt_on_main_thread()) {
        (void)bt_post_simple(BT_CMD_REPRO_BTSTACK);
        return;
    }
    ULOG_LITE("BTSTACK_REPRO begin: packet_buffer_reserved=%d\n",
              hci_is_packet_buffer_reserved() ? 1 : 0);
    if (hci_is_packet_buffer_reserved()) {
        ULOG_LITE("BTSTACK_REPRO skipped: packet buffer already reserved\n");
        return;
    }
    l2cap_reserve_packet_buffer();
    const uint8_t rc_l2cap = l2cap_send_prepared(0xFFFFU, 4U);
    const bool reserved_after = hci_is_packet_buffer_reserved();
    ULOG_LITE("BTSTACK_REPRO l2cap_send_prepared(invalid_cid=0xffff) rc=0x%02x reserved_after=%d %s\n",
              (unsigned)rc_l2cap, reserved_after ? 1 : 0,
              reserved_after ? "BUG: packet buffer leaked" : "OK: packet buffer released");
    if (reserved_after) {
        hci_release_packet_buffer();
        ULOG_LITE("BTSTACK_REPRO cleaned leaked reservation for continued test\n");
    }
    uint8_t payload[4] = {0};
    const uint8_t rc_avdtp = avdtp_source_stream_send_media_payload_rtp(
        0U, 0xFFU, 0U, 0U, payload, sizeof(payload));
    ULOG_LITE("BTSTACK_REPRO avdtp_send(missing_seid=0xff) rc=0x%02x %s\n",
              (unsigned)rc_avdtp, rc_avdtp == 0 ? "BUG: returned success" : "OK: returned error");
    const uint8_t rc_req = avdtp_source_stream_endpoint_request_can_send_now(0U, 0xFFU);
    ULOG_LITE("BTSTACK_REPRO request_can_send(missing_seid=0xff) rc=0x%02x %s\n",
              (unsigned)rc_req, rc_req == 0 ? "BUG: returned success" : "OK: returned error");
}

void a2dp_source_note_send(uint8_t rc)
{
    if (rc == 0U)
    {
        ++src_tx_pkts;
    }
    else
    {
        ++src_send_fails;
        static uint32_t s_last_fail_trace_ms;
        const uint32_t now_ms = btstack_run_loop_get_time_ms();
        if (now_ms - s_last_fail_trace_ms >= 200U)
        {
            s_last_fail_trace_ms = now_ms;
            audio_trace_add(AUDIO_TRACE_SEND_FAIL, (uint16_t)cur_codec,
                            rc, src_send_fails);
        }
    }
}

uint32_t a2dp_source_send_failures(void)
{
    return src_send_fails;
}

void gap_start_scanning(void)
{
    s_scan_peer_valid = false;
    gap_inquiry_start(10);
}

void avdtp_disconnect_and_scan(void)
{
    if (s_con_handle != HCI_CON_HANDLE_INVALID)
    {
        audio_link_quiesce("disconnect-scan");
        gap_disconnect(s_con_handle);
    }
    gap_start_scanning();
}

void a2dp_source_reconnect(void)
{
    if (s_scan_peer_valid)
    {
        avdtp_source_connect(s_scan_peer, &media_tracker.avdtp_cid);
    }
    else
    {
        gap_start_scanning();
    }
}

bool get_allow_switch_slot(void)
{
    return true;
}

void a2dp_source_switch_slot(uint8_t want)
{
    settings_lock();
    settings()->cur_slot = want;
    settings_mark_dirty();
    settings_unlock();
    avdtp_disconnect_and_scan();
}

void avdtp_disconnect_keep_pairing(void)
{
    if (s_con_handle != HCI_CON_HANDLE_INVALID)
    {
        audio_link_quiesce("disconnect");
        gap_disconnect(s_con_handle);
    }
}

bool a2dp_user_dc_hold(void)
{
    return false;
}

void a2dp_user_dc_clear(void)
{
}

void a2dp_source_remote_bye(uint16_t handle, uint8_t reason)
{
    (void)handle;
    (void)reason;
}


void increase_vol_by_key(void)
{
    set_bt_volume((int16_t)((media_tracker.volume < 127U) ? media_tracker.volume + 1U : 127U));
}

void decrease_vol_by_key(void)
{
    set_bt_volume((int16_t)((media_tracker.volume > 0U) ? media_tracker.volume - 1U : 0U));
}

bool a2dp_source_console_key(char cmd)
{
    (void)cmd;
    return false;
}

bool a2dp_source_is_playing(void)
{
    return s_streaming && usb_audio_is_streaming();
}

bool a2dp_source_wedge_hold(void)
{
    return false;
}

void a2dp_source_wedge_clear(void)
{
}

void a2dp_source_set_debug_mode(bool on)
{
    src_proto_log = on;
}

void a2dp_source_console_disconnect(void)
{
    if (!bt_on_main_thread()) { (void)bt_post_simple(BT_CMD_CONSOLE_DISCONNECT); return; }
    avdtp_disconnect_keep_pairing();
}

/* ==================== 4 槽位：连接 / 配对 / 切换 ==================== */


void a2dp_source_scan_manual(void)
{
    if (!bt_on_main_thread()) { (void)bt_post_simple(BT_CMD_SCAN); return; }
    /* 用户主动扫描优先于开机重连/槽位切换。 */
    s_boot_retry_active = false;
    s_boot_retries      = 0U;
    s_pending_slot      = 0U;
    s_pair_slot         = 0U;
    s_pair_wait_disconnect = false;
    btstack_run_loop_remove_timer(&s_boot_timer);
    btstack_run_loop_remove_timer(&s_slot_timer);
    btstack_run_loop_remove_timer(&s_pair_timer);
    btstack_run_loop_remove_timer(&s_pair_retry_timer);

    s_manual_scan     = true;
    s_scan_peer_valid = false;
    gap_inquiry_start(10);
    emit_event("EVT SCAN_BEGIN");
}

static void slot_connect_handler(btstack_timer_source_t *ts)
{
    (void)ts;
    const uint8_t slot = s_pending_slot;
    if (slot == 0U)
    {
        return;
    }

    if (s_con_handle != HCI_CON_HANDLE_INVALID)
    {
        if (s_slot_wait_retries < 6U)
        {
            ++s_slot_wait_retries;
            audio_link_quiesce("slot-connect");
            gap_disconnect(s_con_handle);
            btstack_run_loop_set_timer_handler(&s_slot_timer, slot_connect_handler);
            btstack_run_loop_set_timer(&s_slot_timer, 500);
            btstack_run_loop_add_timer(&s_slot_timer);
        }
        else
        {
            s_slot_wait_retries = 0U;
            s_pending_slot      = 0U;
            if (s_con_handle == HCI_CON_HANDLE_INVALID)
            {
                emit_state("idle");
            }
        }
        return;
    }
    s_slot_wait_retries = 0U;

    if (s_connect_pending)
    {
        /* 旧目标的 HCI Create Connection 还在途（单连接池），等它的
           Connection Complete 释放池后再按最新 s_pending_slot 重拨。 */
        btstack_run_loop_remove_timer(&s_slot_timer);
        btstack_run_loop_set_timer_handler(&s_slot_timer, slot_connect_handler);
        btstack_run_loop_set_timer(&s_slot_timer, 500);
        btstack_run_loop_add_timer(&s_slot_timer);
        return;
    }

    pair_slot_t ps;
    if (!pair_slots_get(slot, &ps))
    {
        s_pending_slot = 0U;
        emit_state("idle");
        return;
    }

    ULOG_LITE("slot %u: connecting to %s\n", (unsigned)slot, ps.name);
    s_user_disconnect = false;
    a2dp_source_connect_addr(ps.mac);
}

static void pair_connect_handler(btstack_timer_source_t *ts)
{
    (void)ts;
    if (s_pair_slot == 0U)
    {
        return;
    }
    a2dp_source_connect_addr(s_pair_mac);
}

static void pair_retry_handler(btstack_timer_source_t *ts)
{
    (void)ts;
    if (s_pair_slot == 0U || s_pair_wait_disconnect)
    {
        return;
    }
    if (s_con_handle != HCI_CON_HANDLE_INVALID)
    {
        /* 已有 ACL：若是目标耳机则等配对流程继续；否则断开非目标 ACL，
           待 DISCONNECTION_COMPLETE 重拨目标。 */
        if (memcmp(s_peer_addr, s_pair_mac, 6U) != 0)
        {
            s_pair_wait_disconnect = true;
            gap_disconnect(s_con_handle);
        }
        return;
    }
    if (s_connect_pending)
    {
        btstack_run_loop_remove_timer(&s_pair_retry_timer);
        btstack_run_loop_set_timer_handler(&s_pair_retry_timer, pair_retry_handler);
        btstack_run_loop_set_timer(&s_pair_retry_timer, 200);
        btstack_run_loop_add_timer(&s_pair_retry_timer);
        return;
    }
    a2dp_source_connect_addr(s_pair_mac);
}

static void pair_timeout_handler(btstack_timer_source_t *ts)
{
    (void)ts;
    if (s_pair_slot != 0U)
    {
        emit_event("EVT PAIR %u err", (unsigned)s_pair_slot);
        s_pair_slot            = 0U;
        s_pair_wait_disconnect = false;
        btstack_run_loop_remove_timer(&s_pair_retry_timer);
    }
}

void a2dp_source_connect_slot(uint8_t slot)
{
    if (!bt_on_main_thread()) { (void)bt_post_slot(BT_CMD_CONNECT_SLOT, slot); return; }
    if (slot < 1U || slot > PAIR_SLOT_COUNT)
    {
        return;
    }

    pair_slot_t ps;
    if (!pair_slots_get(slot, &ps))
    {
        if (s_con_handle == HCI_CON_HANDLE_INVALID)
        {
            emit_state("idle");
        }
        return;
    }

    /* 只有 A2DP 真正 connected 且已选中编码时才提前返回。只有残留
       ACL handle 或 AVDTP 信令已建立但从未配置成功时必须继续断开/重拨，
       否则 connect 命令会假成功，AirPods 永远回不来。 */
    if (s_con_handle != HCI_CON_HANDLE_INVALID && s_connected && pair_slots_cur() == slot &&
        cur_codec != CODEC_ID_NONE)
    {
        emit_state("connected");
        return;
    }

    s_user_disconnect         = false;
    s_pair_slot               = 0U;
    s_pair_wait_disconnect    = false;
    s_slot_reconnect_attempts = 0U;
    s_slot_wait_retries       = 0U;
    s_open_retries            = 0U;
    s_media_open_failures     = 0U;
    s_pending_slot            = slot;
    s_boot_retry_active       = false;
    s_boot_retries            = 0U;
    btstack_run_loop_remove_timer(&s_boot_timer);
    btstack_run_loop_remove_timer(&s_pair_timer);
    audio_link_quiesce("connect-slot");

    if (s_con_handle != HCI_CON_HANDLE_INVALID)
    {
        emit_state("disconnecting");
        gap_disconnect(s_con_handle);
        btstack_run_loop_remove_timer(&s_slot_timer);
        btstack_run_loop_set_timer_handler(&s_slot_timer, slot_connect_handler);
        btstack_run_loop_set_timer(&s_slot_timer, 3000);
        btstack_run_loop_add_timer(&s_slot_timer);
    }
    else
    {
        if (s_connect_pending)
        {
            /* 旧槽位的 HCI Create Connection 还在 page：请求控制器取消，
               Connection Complete(error) 会释放单连接池并按最新的
               s_pending_slot 重拨，避免等满 page timeout。 */
            (void)hci_send_cmd(&hci_create_connection_cancel, s_peer_addr);
        }
        emit_state("connecting");
        btstack_run_loop_remove_timer(&s_slot_timer);
        btstack_run_loop_set_timer_handler(&s_slot_timer, slot_connect_handler);
        btstack_run_loop_set_timer(&s_slot_timer, 500);
        btstack_run_loop_add_timer(&s_slot_timer);
    }
}

void a2dp_source_pair_slot(uint8_t slot, const uint8_t mac[6])
{
    if (!bt_on_main_thread()) { bt_cmd_t c = { .op = (uint8_t)BT_CMD_PAIR_SLOT, .slot = slot }; memcpy(c.mac, mac, 6U); (void)bt_cmd_post(&c); return; }
    if (slot < 1U || slot > PAIR_SLOT_COUNT || mac == NULL)
    {
        return;
    }

    const char *name = scan_name_lookup(mac);
    s_pair_slot      = slot;
    memcpy(s_pair_mac, mac, 6U);
    snprintf(s_pair_name, sizeof(s_pair_name), "%s", name);

    s_manual_scan             = false;
    s_pending_slot            = 0U;
    s_user_disconnect         = false;
    s_slot_reconnect_attempts = 0U;
    s_slot_wait_retries       = 0U;
    s_open_retries            = 0U;
    s_media_open_failures     = 0U;
    s_pair_wait_disconnect    = false;
    s_boot_retry_active       = false;
    s_boot_retries            = 0U;
    btstack_run_loop_remove_timer(&s_boot_timer);

    audio_link_quiesce("pair-slot");
    btstack_run_loop_remove_timer(&s_pair_retry_timer);
    btstack_run_loop_remove_timer(&s_pair_timer);
    btstack_run_loop_set_timer_handler(&s_pair_timer, pair_timeout_handler);
    btstack_run_loop_set_timer(&s_pair_timer, 15000);
    btstack_run_loop_add_timer(&s_pair_timer);
    emit_event("EVT PAIR %u connecting", (unsigned)slot);

    if (s_con_handle != HCI_CON_HANDLE_INVALID)
    {
        /* 先断开旧耳机，断开事件里再连目标 MAC。 */
        s_pair_wait_disconnect = true;
        gap_disconnect(s_con_handle);
        return;
    }
    if (s_connect_pending)
    {
        (void)hci_send_cmd(&hci_create_connection_cancel, s_peer_addr);
        /* 旧目标的 Create Connection 仍在途，a2dp_source_connect_addr()
           会因 s_connect_pending 直接返回；改为轮询等待旧尝试结束
           （Connection Complete / Command Status 清标志）后再拨目标 MAC。 */
        btstack_run_loop_remove_timer(&s_pair_retry_timer);
        btstack_run_loop_set_timer_handler(&s_pair_retry_timer, pair_retry_handler);
        btstack_run_loop_set_timer(&s_pair_retry_timer, 200);
        btstack_run_loop_add_timer(&s_pair_retry_timer);
        return;
    }
    a2dp_source_connect_addr(mac);
}

void a2dp_source_forget_slot(uint8_t slot)
{
    if (!bt_on_main_thread()) { (void)bt_post_slot(BT_CMD_FORGET_SLOT, slot); return; }
    pair_slot_t ps;
    if (!pair_slots_get(slot, &ps))
    {
        return;
    }

    if (s_con_handle != HCI_CON_HANDLE_INVALID && memcmp(s_peer_addr, ps.mac, 6U) == 0)
    {
        s_user_disconnect = true;
        audio_link_quiesce("forget-slot");
        gap_disconnect(s_con_handle);
    }
    (void)pair_slots_clear(slot);
    a2dp_source_forget_addr(ps.mac);

    if (s_pair_slot == slot)
    {
        s_pair_slot = 0U;
        btstack_run_loop_remove_timer(&s_pair_timer);
    }
    if (s_con_handle == HCI_CON_HANDLE_INVALID)
    {
        emit_state("idle");
    }
}

static void rate_resync_handler(btstack_timer_source_t *ts)
{
    (void)ts;
    if (!s_rate_resync_active)
    {
        return;
    }
    s_rate_resync_active = false;
    if (s_con_handle == HCI_CON_HANDLE_INVALID ||
        (cur_codec != CODEC_ID_LDAC && cur_codec != CODEC_ID_LHDC))
    {
        return;
    }
    const uint8_t slot = pair_slots_cur();
    if (slot == 0U)
    {
        return;
    }

    ULOG_LITE("USB rate change: reconnect slot %u for A2DP alignment\n", (unsigned)slot);
    s_pending_slot            = slot;
    s_user_disconnect         = false;
    s_slot_reconnect_attempts = 0U;

    btstack_run_loop_remove_timer(&s_slot_timer);
    btstack_run_loop_set_timer_handler(&s_slot_timer, slot_connect_handler);
    btstack_run_loop_set_timer(&s_slot_timer, 3000);
    btstack_run_loop_add_timer(&s_slot_timer);

    audio_link_quiesce("rate-resync");
    gap_disconnect(s_con_handle);
}

static void usb_stream_stop_handler(btstack_timer_source_t *ts)
{
    (void)ts;
    s_last_usb_pcm_ms      = 0U;
    s_last_usb_pcm_ok_ms   = 0U;
    s_stream_start_pending = false;
    usbpods_asrc_flush();
    audio_slot_request_flush(false);

    /* 主机暂停/关闭 alt 时保留 A2DP 流，只清空 PCM。部分耳机
       （WF-1000XM4 实测）在 AVDTP SUSPEND 后会持续发 AVRCP release
       风暴，导致后续按键失效。主机重新打开 alt 时继续用原流。 */
}

void a2dp_usb_stream_stop(void)
{
    /* 主机切换 alt 时可能瞬时关闭再打开。延迟 300 ms，避免每次
       alt close 都把 A2DP 流 suspend，造成连续断音。 */
    audio_trace_add(AUDIO_TRACE_USB_STOP, (uint16_t)(s_streaming ? 1U : 0U), 0U, 0U);
    ULOG_LITE("USB stream stop: streaming=%d\n", s_streaming ? 1 : 0);
    btstack_run_loop_remove_timer(&s_usb_stop_timer);
    btstack_run_loop_set_timer_handler(&s_usb_stop_timer, usb_stream_stop_handler);
    btstack_run_loop_set_timer(&s_usb_stop_timer, 300);
    btstack_run_loop_add_timer(&s_usb_stop_timer);
}

void usbpods_usb_stream_stop(void)
{
    if (!bt_on_main_thread())
    {
        (void)bt_post_simple(BT_CMD_USB_STREAM_STOP);
        return;
    }
    a2dp_usb_stream_stop();
}

void a2dp_usb_stream_start(void)
{
    audio_trace_add(AUDIO_TRACE_USB_START,
                    (uint16_t)((s_connected ? 1U : 0U) |
                               (s_streaming ? 2U : 0U) |
                               ((media_tracker.avdtp_cid != 0U) ? 4U : 0U)),
                    0U, 0U);
    btstack_run_loop_remove_timer(&s_usb_stop_timer);
    ULOG_LITE("USB stream start: connected=%d streaming=%d cid=0x%04x\n",
              s_connected ? 1 : 0, s_streaming ? 1 : 0,
              (unsigned)media_tracker.avdtp_cid);
    if (!s_connected || s_streaming || media_tracker.avdtp_cid == 0U)
    {
        return;
    }
    (void)request_stream_start("usb-start");
}

void usbpods_usb_stream_start(void)
{
    if (!bt_on_main_thread())
    {
        (void)bt_post_simple(BT_CMD_USB_STREAM_START);
        return;
    }
    a2dp_usb_stream_start();
}

void usbpods_usb_volume_changed(uint8_t volume_0_127)
{
    if (volume_0_127 > 127U) volume_0_127 = 127U;
    set_bt_volume((int16_t)volume_0_127);
    bt_volume_save(volume_0_127);
}

void usbpods_usb_format_changed(uint32_t rate, uint8_t bits)
{
    if (!bt_on_main_thread()) { (void)bt_post_usb_format(rate, bits); return; }
    (void)bits;
    if ((cur_codec != CODEC_ID_LDAC && cur_codec != CODEC_ID_LHDC) ||
        s_con_handle == HCI_CON_HANDLE_INVALID)
    {
        return;
    }
    if (rate == 0U)
    {
        return;
    }
    if (rate == (uint32_t)s_current_sample_rate)
    {
        /* 主机先 SET_INTERFACE 后 SET_CUR：前一次 alt 回调可能已经
           arm 了重连定时器，格式追平后必须取消，否则会无故断链一次。 */
        btstack_run_loop_remove_timer(&s_rate_resync_timer);
        s_rate_resync_active = false;
        return;
    }
    /* 24-bit 编码不做内部重采样：任何不匹配的 host rate（例如 LDAC 96k
       遇到主机 48k）都先重拨并重新发 EVT USBREQ，让主机/UI 追平；期间
       USB 回调不更新 ok_ms，泵继续发静音保活。 */

    s_rate_resync_active = true;
    btstack_run_loop_remove_timer(&s_rate_resync_timer);
    btstack_run_loop_set_timer_handler(&s_rate_resync_timer, rate_resync_handler);
    btstack_run_loop_set_timer(&s_rate_resync_timer, 300);
    btstack_run_loop_add_timer(&s_rate_resync_timer);
}

/* 控制台原始包型掩码入口。HCI 的 EDR 位是禁止位（1=禁用）：
   0x230E 仅允许 2-DH5，0x130E 仅允许 3-DH5，0x030E 允许 2-DH5/3-DH5，
   0xCC18 为全部 BR + 全部 EDR。只接受这几种已知安全掩码，避免误输入
   把包型设成控制器拒绝或无法工作的组合。 */
static bool a2dp_source_console_pkt_valid(uint16_t types)
{
    return types == 0x230EU || types == 0x130EU ||
           types == 0x030EU || types == 0xCC18U;
}

bool a2dp_source_console_pkt(uint16_t types)
{
    if (!a2dp_source_console_pkt_valid(types))
    {
        return false;
    }
    if (!bt_on_main_thread())
    {
        bt_cmd_t c = { .op = (uint8_t)BT_CMD_CONSOLE_PKT, .rate = types };
        return bt_cmd_post(&c);
    }
    if (s_con_handle == HCI_CON_HANDLE_INVALID)
    {
        return false;
    }
    const int rc = hci_send_cmd(&hci_change_connection_packet_type, s_con_handle, types);
    audio_trace_add(AUDIO_TRACE_PKT_TYPE, types, (uint32_t)rc, s_con_handle);
    return rc == 0;
}

/* 合法 3-DH5-only 掩码：BR DM1 占位 + 禁用其余 EDR，仅留 3-DH5。 */
void a2dp_source_set_3dh5_only(void)
{
    if (!bt_on_main_thread()) { (void)bt_post_simple(BT_CMD_FORCE_3DH5); return; }
    if (s_con_handle != HCI_CON_HANDLE_INVALID)
    {
        /* 仅允许 3-DH5（EDR 3Mbps 5-slot）+ BR DM1 合法占位。 */
        const int rc = hci_send_cmd(&hci_change_connection_packet_type,
                                    s_con_handle, 0x130EU);
        audio_trace_add(AUDIO_TRACE_PKT_TYPE, 0x130EU, (uint32_t)rc, s_con_handle);
        ULOG_LITE("set 3dh5-only (0x130E): handle=0x%04x rc=%d\n",
                  (unsigned)s_con_handle, rc);
    }
}

/* 合法 2-DH5-only 掩码：BR DM1 占位 + 禁用其余 EDR，仅留 2-DH5。 */
void a2dp_source_set_2dh5_only(void)
{
    if (!bt_on_main_thread()) { (void)bt_post_simple(BT_CMD_FORCE_2DH5); return; }
    if (s_con_handle != HCI_CON_HANDLE_INVALID)
    {
        /* 仅允许 2-DH5 + BR DM1 合法占位；避免控制器在链路变差时回退到
           需要拆包的 2-DH3/BR 包型。 */
        const int rc = hci_send_cmd(&hci_change_connection_packet_type,
                                    s_con_handle, 0x230EU);
        audio_trace_add(AUDIO_TRACE_PKT_TYPE, 0x230EU, (uint32_t)rc, s_con_handle);
        ULOG_LITE("set 2dh5-only (0x230E): handle=0x%04x rc=%d\n",
                  (unsigned)s_con_handle, rc);
    }
}

static void pkt_type_timer_handler(btstack_timer_source_t *ts)
{
    (void)ts;
    if (s_con_handle == HCI_CON_HANDLE_INVALID)
    {
        return;
    }
    apply_current_codec_packet_type();
}

void a2dp_source_read_rssi(void)
{
    if (!bt_on_main_thread()) { (void)bt_post_simple(BT_CMD_READ_RSSI); return; }
    if (s_con_handle != HCI_CON_HANDLE_INVALID)
    {
        (void)gap_read_rssi(s_con_handle);
    }
}

void a2dp_source_user_disconnect(void)
{
    if (!bt_on_main_thread()) { (void)bt_post_simple(BT_CMD_USER_DISCONNECT); return; }
    s_user_disconnect         = true;
    s_pending_slot            = 0U;
    s_slot_reconnect_attempts = 0U;
    s_slot_wait_retries       = 0U;
    s_pair_slot               = 0U;
    s_pair_wait_disconnect    = false;
    s_boot_retry_active       = false;
    s_boot_retries            = 0U;
    btstack_run_loop_remove_timer(&s_boot_timer);
    btstack_run_loop_remove_timer(&s_pair_timer);
    btstack_run_loop_remove_timer(&s_slot_timer);

    if (s_con_handle != HCI_CON_HANDLE_INVALID)
    {
        audio_link_quiesce("user-disconnect");
        gap_disconnect(s_con_handle);
    }
    else
    {
        if (s_connect_pending)
        {
            (void)hci_send_cmd(&hci_create_connection_cancel, s_peer_addr);
        }
        emit_state("idle");
    }
}

/* ==================== 初始化 ==================== */

int btstack_main(int argc, const char *argv[])
{
    (void)argc;
    (void)argv;

    bt_cmd_init(xTaskGetCurrentTaskHandle());

    /* 音量持久化到 NVS；连接时恢复，避免每次连上都重置为 100。 */
    media_tracker.volume = bt_volume_load();

    /* 音频运行时关闭 HCI dump：每条 ACL 都会打印整包十六进制，
       115200 串口会被打满并拖死发送泵。需要抓包时再打开。 */
    /* hci_dump_init(hci_dump_embedded_stdout_get_instance()); */

    l2cap_init();
    sdp_init();

    /* 套只读 link key DB 包装：dedicated bonding 不再删 key */
    {
        const btstack_tlv_t *tlv_impl = NULL;
        void                *tlv_ctx  = NULL;
        btstack_tlv_get_instance(&tlv_impl, &tlv_ctx);
        if (tlv_impl != NULL)
        {
            s_tlv_link_key_db = btstack_link_key_db_tlv_get_instance(tlv_impl, tlv_ctx);
            if (s_tlv_link_key_db != NULL)
            {
                s_link_key_db_wrap = *s_tlv_link_key_db;
                s_link_key_db_wrap.delete_link_key = &link_key_db_delete_noop;
                s_link_key_db_wrap.get_link_key    = &link_key_db_get_logged;
                hci_set_link_key_db(&s_link_key_db_wrap);
            }
        }
    }

    /* 禁止耳机发起角色切换：S31 作为音频源保持 master，避免从机
       轮询限制 5-slot ACL；inquiry 带 RSSI/EIR。 */
    gap_set_allow_role_switch(false);
    hci_set_master_slave_policy(0);
    hci_set_inquiry_mode(INQUIRY_MODE_RSSI_AND_EIR);

    /* 使用与耳机兼容的 CoD；但 **不要开 sniff**：
       LHDC 96k/900 是 5 ms 一包（200 包/s），sniff 会把链路拉到
       ~8-10 ms 才放一个 ACL 包，实测吐量只有 ~120 包/s。S31 不做
       低功耗，必须保持 active mode。 */
    gap_set_class_of_device(0x200414);
    gap_set_default_link_policy_settings(0);

    avdtp_source_init();
    avdtp_source_register_packet_handler(&a2dp_event_handler);

    avrcp_init();
    /* 必须注册全局 AVRCP 回调：连接建立/释放事件走这里；不注册会
       在 avrcp_emit_connection_established 里调用 NULL 崩溃。 */
    avrcp_register_packet_handler(&avrcp_controller_handler);
    avrcp_target_init();
    avrcp_target_register_packet_handler(&avrcp_target_handler);
    avrcp_controller_init();
    avrcp_controller_register_packet_handler(&avrcp_controller_handler);

    memset(s_sdp_a2dp_buf, 0, sizeof(s_sdp_a2dp_buf));
    a2dp_source_create_sdp_record(s_sdp_a2dp_buf, 0x10002,
                                  AVDTP_SOURCE_FEATURE_MASK_PLAYER, NULL, NULL);
    sdp_register_service(s_sdp_a2dp_buf);

    memset(s_sdp_avrcp_tg_buf, 0, sizeof(s_sdp_avrcp_tg_buf));
    avrcp_target_create_sdp_record(s_sdp_avrcp_tg_buf, 0x10001,
                                   AVRCP_FEATURE_MASK_CATEGORY_PLAYER_OR_RECORDER,
                                   NULL, NULL);
    sdp_register_service(s_sdp_avrcp_tg_buf);

    memset(s_sdp_avrcp_ct_buf, 0, sizeof(s_sdp_avrcp_ct_buf));
    avrcp_controller_create_sdp_record(s_sdp_avrcp_ct_buf, 0x10003,
                                       AVRCP_FEATURE_MASK_CATEGORY_MONITOR_OR_AMPLIFIER,
                                       NULL, NULL);
    sdp_register_service(s_sdp_avrcp_ct_buf);

    audio_slot_queue_init();

    s_hci_cb.callback = &hci_event_handler;
    hci_add_event_handler(&s_hci_cb);

    btstack_run_loop_set_timer_handler(&s_wake_timer, usb_wake_poll_handler);
    btstack_run_loop_set_timer(&s_wake_timer, 200);
    btstack_run_loop_add_timer(&s_wake_timer);

    hci_power_control(HCI_POWER_ON);
    return 0;
}
