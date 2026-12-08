/**
 * @file btstack_avdtp_source.c
 * @brief S31 A2DP Source 引擎
 *
 * 负责 PCM slot、发送泵、AVDTP 协商、codec registry、四槽位和 AVRCP。
 * 编码任务固定在 core1；BTstack/Controller 的核心由 bt_core_mode 选择。
 */

#include "btstack_config.h"
#include "service/log/usbpods_log.h"

#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "btstack.h"
#include "btstack_avdtp_source.h"
#include "hci.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "btstack_tlv.h"
#include "classic/btstack_link_key_db_tlv.h"
#include "hci_dump.h"
#include "hci_dump_embedded_stdout.h"

#include "a2dp_engine.h"
#include "codec/codec.h"
#include "codec/codec_fdk.h"

#include "bsp/led_mode.h"
#include "device/usb/uac2.h"
#include "service/settings/bt_volume.h"
#include "service/settings/pair_slots.h"
#include "service/settings/settings.h"
#include "service/settings/tx_power.h"
#include "service/system/pico_compat.h"

/* ==================== 全局状态（a2dp_engine.h 约定） ==================== */

a2dp_media_sending_context_t media_tracker;
remote_sep_entry_t           remote_seps[AVDTP_MAX_SEP_NUM];
uint16_t                     num_remote_seps;
uint8_t                      selected_remote_sep_index;
a2dp_stream_context_t        sc;

uint16_t media_codec_config_len;
uint8_t  media_codec_config_data[AVDTP_MAX_MEDIA_CODEC_CONFIG_LEN];

uint8_t  cur_codec;
uint8_t  audio_timer_interval = 5;
uint16_t acc_num_simples      = 128;
uint16_t rtp_samples_per_frame = 128;

bool    eld_resample;
int16_t eld_rs_buf[960];

uint32_t      src_tx_pkts;
uint32_t      src_send_fails;
uint32_t      src_splice_last_ms;
volatile bool src_auto_kick_pending;
bool          src_proto_log;

uint32_t src_full_bitrate;
uint8_t  src_vbr_mode;
bool     src_relay_rate_low;
bool     finish_setup_aac;
uint8_t  aac_audio_timer_interval = 5;

uint32_t usbpods_flush_occurred_count;
uint32_t usbpods_enhanced_flush_done_count;

#ifdef HAVE_AAC_FDK
HANDLE_AACENCODER handleAAC;
AACENC_InfoStruct aacinf;
#endif

/* ==================== 本地状态 ==================== */

static int               s_current_sample_rate = 48000;
static volatile bool     s_usb_streaming;
static volatile uint32_t s_last_usb_pcm_ms;
static volatile bool     s_streaming;
static volatile bool     s_connected;
static volatile bool     s_avrcp_volume_changed;
static volatile bool     s_muted;
static uint16_t          s_con_handle;
static bd_addr_t         s_peer_addr;
static uint8_t           s_remote_caps;   /* PAIR_CAPS_* seen on this link */

/* ---- console/USB -> BTstack main-thread command queue ------------------ */
typedef enum
{
    BT_CMD_CONNECT_SLOT = 1,
    BT_CMD_PAIR_SLOT,
    BT_CMD_CONNECT_ADDR,
    BT_CMD_FORGET_SLOT,
    BT_CMD_FORGET_ADDR,
    BT_CMD_SCAN,
    BT_CMD_USER_DISCONNECT,
    BT_CMD_READ_RSSI,
    BT_CMD_CONSOLE_DISCONNECT,
    BT_CMD_SET_VOLUME,
    BT_CMD_FORCE_2DH5,
    BT_CMD_FORCE_3DH5,
    BT_CMD_USB_FORMAT,
    BT_CMD_USB_STREAM_STOP,
    BT_CMD_CONSOLE_PKT,
} bt_cmd_op_t;

typedef struct
{
    uint8_t  op;
    uint8_t  slot;
    uint8_t  mac[6];
    uint32_t rate;
    uint8_t  bits;
    int16_t  volume;
} bt_cmd_t;

#define BT_CMD_QUEUE 16
static bt_cmd_t          s_cmdq[BT_CMD_QUEUE];
static volatile uint8_t  s_cmd_head;
static volatile uint8_t  s_cmd_tail;
static volatile uint8_t  s_cmd_count;
static portMUX_TYPE      s_cmd_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool     s_cmd_scheduled;
static TaskHandle_t      s_btstack_task_handle;
static volatile bool     s_btstack_ready;
static btstack_context_callback_registration_t s_cmd_cb;

void usbpods_usb_format_changed(uint32_t rate, uint8_t bits);

static void bt_cmd_drain(void *context);
static void audio_pump_stop(void);
static void a2dp_usb_stream_stop(void);

static bool bt_on_main_thread(void)
{
    return s_btstack_ready &&
           (xTaskGetCurrentTaskHandle() == s_btstack_task_handle);
}

static bool bt_cmd_post(const bt_cmd_t *cmd)
{
    if (!s_btstack_ready) return false;
    bool posted = false;
    bool schedule = false;
    taskENTER_CRITICAL(&s_cmd_mux);
    if (s_cmd_count < BT_CMD_QUEUE)
    {
        s_cmdq[s_cmd_head] = *cmd;
        s_cmd_head = (uint8_t)((s_cmd_head + 1U) % BT_CMD_QUEUE);
        ++s_cmd_count;
        posted = true;
        if (!s_cmd_scheduled)
        {
            s_cmd_scheduled = true;
            schedule = true;
        }
    }
    taskEXIT_CRITICAL(&s_cmd_mux);
    if (schedule) btstack_run_loop_execute_on_main_thread(&s_cmd_cb);
    return posted;
}

static void bt_cmd_drain(void *context)
{
    (void)context;
    for (;;)
    {
        bt_cmd_t cmd;
        bool have = false;
        taskENTER_CRITICAL(&s_cmd_mux);
        if (s_cmd_count > 0U)
        {
            cmd = s_cmdq[s_cmd_tail];
            s_cmd_tail = (uint8_t)((s_cmd_tail + 1U) % BT_CMD_QUEUE);
            --s_cmd_count;
            have = true;
        }
        else
        {
            s_cmd_scheduled = false;
        }
        taskEXIT_CRITICAL(&s_cmd_mux);
        if (!have) return;

        switch (cmd.op)
        {
            case BT_CMD_CONNECT_SLOT:       a2dp_source_connect_slot(cmd.slot); break;
            case BT_CMD_PAIR_SLOT:          a2dp_source_pair_slot(cmd.slot, cmd.mac); break;
            case BT_CMD_CONNECT_ADDR:       a2dp_source_connect_addr(cmd.mac); break;
            case BT_CMD_FORGET_SLOT:        a2dp_source_forget_slot(cmd.slot); break;
            case BT_CMD_FORGET_ADDR:        a2dp_source_forget_addr(cmd.mac); break;
            case BT_CMD_SCAN:               a2dp_source_scan_manual(); break;
            case BT_CMD_USER_DISCONNECT:    a2dp_source_user_disconnect(); break;
            case BT_CMD_READ_RSSI:          a2dp_source_read_rssi(); break;
            case BT_CMD_CONSOLE_DISCONNECT: a2dp_source_console_disconnect(); break;
            case BT_CMD_SET_VOLUME:         set_bt_volume(cmd.volume); break;
            case BT_CMD_FORCE_2DH5:         a2dp_source_force_2dh5(); break;
            case BT_CMD_FORCE_3DH5:         a2dp_source_force_3dh5(); break;
            case BT_CMD_USB_FORMAT:         usbpods_usb_format_changed(cmd.rate, cmd.bits); break;
            case BT_CMD_USB_STREAM_STOP:    a2dp_usb_stream_stop(); break;
            case BT_CMD_CONSOLE_PKT:
                if (s_con_handle != 0U)
                {
                    (void)hci_send_cmd(&hci_change_connection_packet_type,
                                       s_con_handle, (uint16_t)cmd.rate);
                }
                break;
            default: break;
        }
    }
}

static void bt_cmd_init(void)
{
    s_cmd_cb.callback = bt_cmd_drain;
    s_cmd_cb.context  = NULL;
    s_cmd_cb.item     = NULL;
}

static bool bt_post_simple(bt_cmd_op_t op)
{
    bt_cmd_t c = { .op = (uint8_t)op };
    return bt_cmd_post(&c);
}

static bool bt_post_slot(bt_cmd_op_t op, uint8_t slot)
{
    bt_cmd_t c = { .op = (uint8_t)op, .slot = slot };
    return bt_cmd_post(&c);
}

static bool bt_post_mac(bt_cmd_op_t op, const uint8_t mac[6])
{
    bt_cmd_t c = { .op = (uint8_t)op };
    memcpy(c.mac, mac, 6U);
    return bt_cmd_post(&c);
}

static bool bt_post_volume(int16_t volume)
{
    bt_cmd_t c = { .op = (uint8_t)BT_CMD_SET_VOLUME, .volume = volume };
    return bt_cmd_post(&c);
}

static bool bt_post_usb_format(uint32_t rate, uint8_t bits)
{
    bt_cmd_t c = { .op = (uint8_t)BT_CMD_USB_FORMAT, .rate = rate, .bits = bits };
    return bt_cmd_post(&c);
}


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
    settings_lock();
    settings()->codec_dis    = cfg.codec_dis;
    settings()->ldac_quality = cfg.ldac_quality;
    settings()->lhdc_rate    = cfg.lhdc_rate;
    settings_unlock();
    settings_mark_dirty();
    if (cfg.tx_mode == 0U)
    {
        tx_power_set_auto();
    }
    else
    {
        (void)tx_power_set_dbm(cfg.tx_dbm);
    }
    ULOG_LITE("slot %d audio cfg: codec_dis=0x%02x ldac=%u lhdc=%u tx=%s%d\n",
           slot, cfg.codec_dis, cfg.ldac_quality, cfg.lhdc_rate,
           cfg.tx_mode == 0U ? "auto" : "", cfg.tx_mode == 0U ? 0 : cfg.tx_dbm);
}
static bd_addr_t         s_scan_peer;
static bool              s_scan_peer_valid;
static bool              s_inquiry_active;
static uint8_t           s_caps_index;
static uint8_t           s_avrcp_retries;
static uint32_t          s_last_avrcp_op_ms;

static btstack_packet_callback_registration_t s_hci_cb;
static a2dp_source_scan_cb_t                  s_scan_cb;
static btstack_timer_source_t                 s_avdtp_retry_timer;
static btstack_timer_source_t                 s_rescan_timer;
static btstack_timer_source_t                 s_acl_settle_timer;
static btstack_timer_source_t                 s_enc_probe_timer;
static btstack_timer_source_t                 s_wake_timer;
static btstack_timer_source_t                 s_avrcp_retry_timer;
static btstack_timer_source_t                 s_boot_timer;
static bd_addr_t                              s_boot_peer;
static bool                                   s_boot_retry_active;
static uint8_t                                s_boot_retries;
static void boot_connect_handler(btstack_timer_source_t *ts);
static uint32_t                               s_last_start_attempt_ms;
static volatile bool                          s_stream_start_pending;
static bool                                   s_pkt_type_forced;
static bool                                   s_auth_done;
static bool                                   s_avdtp_retry_sent;
static bool                                   s_security_pending;
static bool                                   s_bonding;
static bool                                   s_pending_avdtp_after_bonding;
static uint8_t                                s_sdp_retries;

/* ---- 4 槽位配对/切换 ---- */
static a2dp_source_event_cb_t s_event_cb;
static bool                   s_manual_scan;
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
static btstack_timer_source_t s_rate_resync_timer;
static btstack_timer_source_t s_pkt_type_timer;
static void pkt_type_timer_handler(btstack_timer_source_t *ts);
static bool                   s_rate_resync_active;
static void slot_connect_handler(btstack_timer_source_t *ts);
static void pair_connect_handler(btstack_timer_source_t *ts);
static void pair_timeout_handler(btstack_timer_source_t *ts);
static void rate_resync_handler(btstack_timer_source_t *ts);

#define SCAN_NAME_CACHE 16
typedef struct
{
    uint8_t mac[6];
    char    name[PAIR_SLOT_NAME_LEN];
} scan_name_entry_t;

static scan_name_entry_t s_scan_names[SCAN_NAME_CACHE];
static uint8_t           s_scan_name_count;

static void emit_event(const char *fmt, ...)
{
    if (s_event_cb == NULL)
    {
        return;
    }
    char    line[192];
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (n > 0)
    {
        s_event_cb(line);
    }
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

static void emit_state(const char *state)
{
    char mac[18];
    if (s_con_handle != 0U)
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
               codec_label(s_con_handle != 0U ? cur_codec : 0U),
               (unsigned)media_tracker.volume);
}

static void scan_name_add(const uint8_t mac[6], const char *name)
{
    if (name == NULL || name[0] == '\0')
    {
        return;
    }
    for (uint8_t i = 0U; i < s_scan_name_count; ++i)
    {
        if (memcmp(s_scan_names[i].mac, mac, 6U) == 0)
        {
            snprintf(s_scan_names[i].name, sizeof(s_scan_names[i].name), "%s", name);
            return;
        }
    }
    uint8_t index = s_scan_name_count;
    if (index >= SCAN_NAME_CACHE)
    {
        index = 0U;
    }
    else
    {
        ++s_scan_name_count;
    }
    memcpy(s_scan_names[index].mac, mac, 6U);
    snprintf(s_scan_names[index].name, sizeof(s_scan_names[index].name), "%s", name);
}

static const char *scan_name_lookup(const uint8_t mac[6])
{
    for (uint8_t i = 0U; i < s_scan_name_count; ++i)
    {
        if (memcmp(s_scan_names[i].mac, mac, 6U) == 0)
        {
            return s_scan_names[i].name;
        }
    }
    return "";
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

/* ==================== PCM slot 池 ==================== */

#define SLOT_ARENA_INT16 32768   /* 64 KB：LHDC 192k/24 可放 11×960 samples
                                    (~55 ms)；用内存换发送抖动余量 */

static int16_t           s_pcm_arena[SLOT_ARENA_INT16];
static uint16_t          s_slot_samples = 128;  /* samples per channel */
static uint8_t           s_slot_bytes = 2;      /* 2 = S16, 3 = S24 */
static uint16_t          s_slot_stride = 512;   /* bytes per slot */
static uint8_t           s_slot_count;
static queue_t           s_free_q;
static queue_t           s_ready_q;
static SemaphoreHandle_t s_slot_mutex;
static int               s_fill_idx = -1;
static uint16_t          s_fill_off;            /* byte offset in slot */
static volatile bool     s_pool_frozen;
static volatile uint32_t s_push_drops;

void *audio_slot_data_bytes(uint8_t slot_idx)
{
    return &((uint8_t *)s_pcm_arena)[(uint32_t)slot_idx * s_slot_stride];
}

int16_t *audio_slot_data(uint8_t slot_idx)
{
    return (int16_t *)audio_slot_data_bytes(slot_idx);
}

bool audio_slot_is_24bit(void)
{
    return s_slot_bytes == 3U;
}

void audio_slot_release(uint8_t slot_idx)
{
    (void)queue_try_add(&s_free_q, &slot_idx);
}

uint8_t audio_slot_ready_count(void)
{
    return (uint8_t)queue_get_level(&s_ready_q);
}

bool audio_slot_pop(uint8_t *slot_idx)
{
    return queue_try_remove(&s_ready_q, slot_idx);
}

static void slot_lock(void)
{
    if (s_slot_mutex != NULL) (void)xSemaphoreTake(s_slot_mutex, portMAX_DELAY);
}

static void slot_unlock(void)
{
    if (s_slot_mutex != NULL) (void)xSemaphoreGive(s_slot_mutex);
}

void audio_slot_queue_configure_bytes(uint16_t samples_per_slot, uint8_t slot_count,
                                      uint8_t bytes_per_sample)
{
    if (samples_per_slot == 0U || slot_count == 0U || bytes_per_sample == 0U)
    {
        return;
    }

    const uint32_t stride = (uint32_t)samples_per_slot * 2U * bytes_per_sample;
    uint32_t want = stride * slot_count;
    if (want > sizeof(s_pcm_arena))
    {
        slot_count = (uint8_t)(sizeof(s_pcm_arena) / stride);
        if (slot_count == 0U)
        {
            return;
        }
    }
    if (stride > 0xFFFFU)
    {
        return;
    }

    slot_lock();
    s_slot_samples = samples_per_slot;
    s_slot_bytes   = bytes_per_sample;
    s_slot_stride  = (uint16_t)stride;
    s_slot_count   = slot_count;
    s_fill_idx     = -1;
    s_fill_off     = 0U;
    s_pool_frozen  = false;

    /* 重新初始化队列；旧缓冲区必须释放，避免每次连接泄漏。 */
    queue_deinit(&s_free_q);
    queue_deinit(&s_ready_q);
    queue_init(&s_free_q, sizeof(uint8_t), slot_count);
    queue_init(&s_ready_q, sizeof(uint8_t), slot_count);
    for (uint8_t i = 0U; i < slot_count; ++i)
    {
        (void)queue_try_add(&s_free_q, &i);
    }

    media_tracker.samples_ready       = 0U;
    media_tracker.codec_storage_count = 0U;
    media_tracker.codec_ready_to_send = 0U;
    media_tracker.codec_num_frames    = 0U;
    media_tracker.codec_xfer_active   = 0U;
    media_tracker.codec_xfer_data     = NULL;
    media_tracker.codec_xfer_len      = 0U;
    media_tracker.codec_xfer_frames   = 0U;
    slot_unlock();
}

void audio_slot_queue_configure_with_count(uint16_t samples_per_slot, uint8_t slot_count)
{
    audio_slot_queue_configure_bytes(samples_per_slot, slot_count, 2U);
}

void audio_slot_queue_configure(uint16_t samples_per_slot)
{
    audio_slot_queue_configure_with_count(samples_per_slot, s_slot_count ? s_slot_count : 16U);
}

void audio_slot_queue_init(void)
{
    if (s_slot_mutex == NULL)
    {
        s_slot_mutex = xSemaphoreCreateMutex();
    }
    audio_slot_queue_configure_with_count(128U, 16U);
}

static void slot_commit(uint8_t idx)
{
    if (!queue_try_add(&s_ready_q, &idx))
    {
        /* ready 满：丢最旧，保持低延迟 */
        uint8_t old;
        if (queue_try_remove(&s_ready_q, &old))
        {
            (void)queue_try_add(&s_free_q, &old);
        }
        if (!queue_try_add(&s_ready_q, &idx))
        {
            (void)queue_try_add(&s_free_q, &idx);
            ++s_push_drops;
        }
    }
}

void audio_slot_push_samples(const int16_t *src, uint16_t stereo_pair_count)
{
    slot_lock();
    if (src == NULL || s_pool_frozen || s_slot_count == 0U || s_slot_bytes != 2U)
    {
        s_push_drops += stereo_pair_count;
        slot_unlock();
        return;
    }
    if (s_fill_idx < 0 && queue_get_level(&s_free_q) == 0U)
    {
        s_push_drops += stereo_pair_count;
        slot_unlock();
        return;
    }

    const uint16_t frame_bytes = 4U;
    uint16_t i = 0U;
    while (i < stereo_pair_count)
    {
        if (s_fill_idx < 0)
        {
            uint8_t idx;
            if (!queue_try_remove(&s_free_q, &idx))
            {
                s_push_drops += (uint16_t)(stereo_pair_count - i);
                slot_unlock();
                return;
            }
            s_fill_idx = (int)idx;
            s_fill_off = 0U;
        }

        const uint16_t room = (uint16_t)((s_slot_stride - s_fill_off) / frame_bytes);
        const uint16_t n = (uint16_t)((stereo_pair_count - i < room)
                                          ? (stereo_pair_count - i) : room);
        memcpy(audio_slot_data_bytes((uint8_t)s_fill_idx) + s_fill_off,
               &src[2U * i], (size_t)n * frame_bytes);
        s_fill_off = (uint16_t)(s_fill_off + n * frame_bytes);
        i = (uint16_t)(i + n);

        if (s_fill_off >= s_slot_stride)
        {
            slot_commit((uint8_t)s_fill_idx);
            s_fill_idx = -1;
            s_fill_off = 0U;
        }
    }
    slot_unlock();
}

void audio_slot_push_samples_s24(const uint8_t *src, uint16_t stereo_pair_count)
{
    slot_lock();
    if (src == NULL || s_pool_frozen || s_slot_count == 0U || s_slot_bytes != 3U)
    {
        s_push_drops += stereo_pair_count;
        slot_unlock();
        return;
    }
    if (s_fill_idx < 0 && queue_get_level(&s_free_q) == 0U)
    {
        s_push_drops += stereo_pair_count;
        slot_unlock();
        return;
    }

    const uint16_t frame_bytes = 6U;
    uint16_t i = 0U;
    while (i < stereo_pair_count)
    {
        if (s_fill_idx < 0)
        {
            uint8_t idx;
            if (!queue_try_remove(&s_free_q, &idx))
            {
                s_push_drops += (uint16_t)(stereo_pair_count - i);
                slot_unlock();
                return;
            }
            s_fill_idx = (int)idx;
            s_fill_off = 0U;
        }

        const uint16_t room = (uint16_t)((s_slot_stride - s_fill_off) / frame_bytes);
        const uint16_t n = (uint16_t)((stereo_pair_count - i < room)
                                          ? (stereo_pair_count - i) : room);
        memcpy(audio_slot_data_bytes((uint8_t)s_fill_idx) + s_fill_off,
               &src[6U * i], (size_t)n * frame_bytes);
        s_fill_off = (uint16_t)(s_fill_off + n * frame_bytes);
        i = (uint16_t)(i + n);

        if (s_fill_off >= s_slot_stride)
        {
            slot_commit((uint8_t)s_fill_idx);
            s_fill_idx = -1;
            s_fill_off = 0U;
        }
    }
    slot_unlock();
}

/* USB UAC2 RX -> slot 池：S31 绝不做采样率/位深转换。
   主机由固件请求重新枚举到 codec 需要的 rate/bit；不匹配的 PCM 直接丢弃，
   等主机切过来。这样 USB 与蓝牙两端格式严格一致。 */
void usbpods_usb_pcm_rx(const int16_t *pcm, size_t frames)
{
    if (pcm == NULL || frames == 0U || cur_codec == CODEC_ID_NONE)
    {
        return;
    }

    uint32_t usb_rate = 0U;
    uint8_t  usb_bits = 0U;
    usb_audio_get_format(&usb_rate, &usb_bits, NULL);
    if (usb_rate != (uint32_t)s_current_sample_rate || usb_bits >= 24U ||
        audio_slot_is_24bit())
    {
        return;   /* 等待 PC 切到 codec 的格式 */
    }
    s_last_usb_pcm_ms = btstack_run_loop_get_time_ms();
    audio_slot_push_samples(pcm, (uint16_t)(frames > 0xFFFFU ? 0xFFFFU : frames));
}

void usbpods_usb_pcm_rx_s24(const uint8_t *pcm, size_t frames)
{
    if (pcm == NULL || frames == 0U || cur_codec == CODEC_ID_NONE)
    {
        return;
    }

    uint32_t usb_rate = 0U;
    uint8_t  usb_bits = 0U;
    usb_audio_get_format(&usb_rate, &usb_bits, NULL);
    if (usb_rate != (uint32_t)s_current_sample_rate || usb_bits != 24U ||
        !audio_slot_is_24bit())
    {
        return;   /* 等待 PC 切到 codec 的格式 */
    }
    s_last_usb_pcm_ms = btstack_run_loop_get_time_ms();
    audio_slot_push_samples_s24(pcm, (uint16_t)(frames > 0xFFFFU ? 0xFFFFU : frames));
}

void audio_slot_request_flush(bool live)
{
    (void)live;
    slot_lock();
    s_pool_frozen = true;

    uint8_t idx;
    while (queue_try_remove(&s_ready_q, &idx))
    {
        (void)queue_try_add(&s_free_q, &idx);
    }
    while (queue_try_remove(&s_free_q, &idx))
    {
    }
    for (uint8_t i = 0U; i < s_slot_count; ++i)
    {
        (void)queue_try_add(&s_free_q, &i);
    }

    s_fill_idx = -1;
    s_fill_off = 0U;
    media_tracker.samples_ready       = 0U;
    media_tracker.codec_storage_count = 0U;
    media_tracker.codec_ready_to_send = 0U;
    media_tracker.codec_xfer_active   = 0U;
    media_tracker.codec_xfer_data     = NULL;
    media_tracker.codec_xfer_len      = 0U;
    media_tracker.codec_xfer_frames   = 0U;
    s_pool_frozen = false;
    slot_unlock();
}

void audio_slot_live_close_grace(void)
{
}

void audio_slot_grace_cancel(void)
{
}

void a2dp_source_queue_jitter(uint8_t ms)
{
    (void)ms;
}

/* ==================== FDK-AAC 编码（AAC-LC） ==================== */

#ifdef HAVE_AAC_FDK

void codec_fdk_release(void)
{
    if (handleAAC != NULL)
    {
        aacEncClose(&handleAAC);
        handleAAC = NULL;
    }
}

int codec_fdk_fill(a2dp_media_sending_context_t *context)
{
    if (handleAAC == NULL || aacinf.inputChannels == 0)
    {
        return 0;
    }

    const unsigned samples_per_au = acc_num_simples;
    const unsigned required_samples = samples_per_au * (unsigned)aacinf.inputChannels;

    if (context->samples_ready < samples_per_au)
    {
        return 0;
    }
    if ((context->max_media_payload_size - (int)context->codec_storage_count) <= 50)
    {
        return 0;
    }

    uint8_t slot_idx;
    if (!audio_slot_pop(&slot_idx))
    {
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
    int    out_size       = (int)(sizeof(context->codec_storage) - context->codec_storage_count);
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

    if (err != AACENC_OK)
    {
        ULOG_LITE("AAC: aacEncEncode failed %d\n", (int)err);
        return 0;
    }

    context->codec_storage_count += (uint16_t)out_args.numOutBytes;
    context->codec_num_frames++;
    context->samples_ready -= samples_per_au;
    return (int)samples_per_au;
}

static void aac_selftest(void)
{
    HANDLE_AACENCODER h = NULL;
    AACENC_InfoStruct info = {0};

    if (aacEncOpen(&h, 0x01, 2) != AACENC_OK)
    {
        ULOG_LITE("AAC selftest: aacEncOpen failed\n");
        return;
    }

    aacEncoder_SetParam(h, AACENC_AOT, 2);              /* AAC-LC */
    aacEncoder_SetParam(h, AACENC_SAMPLERATE, 48000);
    aacEncoder_SetParam(h, AACENC_CHANNELMODE, 2);
    aacEncoder_SetParam(h, AACENC_BITRATE, 192000);
    aacEncoder_SetParam(h, AACENC_TRANSMUX, TT_MP4_LATM_MCP1);
    aacEncoder_SetParam(h, AACENC_HEADER_PERIOD, 1);
    aacEncoder_SetParam(h, AACENC_AUDIOMUXVER, 1);

    if (aacEncEncode(h, NULL, NULL, NULL, NULL) != AACENC_OK)
    {
        ULOG_LITE("AAC selftest: init encode failed\n");
        aacEncClose(&h);
        return;
    }

    aacEncInfo(h, &info);

    int16_t pcm[2048] = {0};
    uint8_t out[2048] = {0};

    AACENC_BufDesc in_buf  = {0};
    AACENC_BufDesc out_buf = {0};
    AACENC_InArgs  in_args = {0};
    AACENC_OutArgs out_args = {0};

    int   in_identifier  = IN_AUDIO_DATA;
    int   in_size        = (int)sizeof(pcm);
    int   in_elem_size   = 2;
    int   out_identifier = OUT_BITSTREAM_DATA;
    int   out_size       = (int)sizeof(out);
    int   out_elem_size  = 1;
    void *in_ptr         = pcm;
    void *out_ptr        = out;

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

    in_args.numInSamples = info.frameLength * info.inputChannels;

    const int64_t t0 = esp_timer_get_time();
    const AACENC_ERROR err = aacEncEncode(h, &in_buf, &out_buf, &in_args, &out_args);
    const int64_t us = esp_timer_get_time() - t0;

    ULOG_LITE("AAC selftest: frameLength=%d ch=%d out=%d B err=%d time=%lld us\n",
           info.frameLength, info.inputChannels, out_args.numOutBytes,
           (int)err, (long long)us);

    aacEncClose(&h);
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
    for (int i = 0; codec_registry[i] != NULL; ++i)
    {
        const codec_ops_t *ops = codec_registry[i];

        if (!codec_enabled(ops->id))
        {
            continue;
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
    }

    ULOG_LITE("A2DP: no usable codec for this peer\n");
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
    media_tracker.avdtp_cid       = 0U;
    apply_slot_audio_cfg(s_peer_addr);
    const int st = hci_send_cmd(&hci_create_connection, s_peer_addr,
                                hci_usable_acl_packet_types(), 1, 0, 0, 1);
    if (st != 0)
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
            emit_state("idle");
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
        case 0:    rate = 0U; break; /* auto: 96/192k -> 900 */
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
    codec_lhdc_request_rate(2U);   /* apply live on the next encoder tick */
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

uint32_t a2dp_source_push_drops(void)
{
    return s_push_drops;
}

void a2dp_source_set_scan_callback(a2dp_source_scan_cb_t callback)
{
    s_scan_cb = callback;
}

/* ==================== 发送泵 ==================== */

static btstack_timer_source_t s_audio_timer;
static uint32_t               s_last_pump_ms;

static void audio_pump(btstack_timer_source_t *ts)
{
    const uint32_t now = btstack_run_loop_get_time_ms();
    uint32_t       elapsed = now - s_last_pump_ms;
    if (elapsed > 100U)
    {
        elapsed = 100U;
    }
    s_last_pump_ms = now;

    uint32_t add = (elapsed * (uint32_t)s_current_sample_rate) / 1000U;
    const uint32_t max_credit = (uint32_t)s_current_sample_rate / 10U; /* 100 ms 上限 */
    media_tracker.samples_ready += add;
    if (media_tracker.samples_ready > max_credit)
    {
        media_tracker.samples_ready = max_credit;
    }

#ifdef HAVE_LDAC
    /* 运行中切换 LDAC 330/660/990（EQMID 随 LDAC 帧头下发）。 */
    codec_ldac_tick();
#endif
#ifdef HAVE_LHDC
    codec_lhdc_tick();
#endif

    const codec_ops_t *ops = codec_by_id(cur_codec);
    if (ops != NULL && ops->fill != NULL)
    {
        (void)ops->fill(&media_tracker);
    }

    if (media_tracker.codec_storage_count > 0U && media_tracker.codec_ready_to_send == 0U)
    {
        media_tracker.codec_ready_to_send = 1U;
        a2dp_source_stream_endpoint_request_can_send_now(media_tracker.avdtp_cid,
                                                        media_tracker.local_seid);
    }

    btstack_run_loop_set_timer(ts, audio_timer_interval);
    btstack_run_loop_add_timer(ts);
}

static void audio_pump_start(void)
{
    if (s_streaming)
    {
        return;
    }
    s_streaming    = true;
    s_last_pump_ms = btstack_run_loop_get_time_ms();
    btstack_run_loop_set_timer_handler(&s_audio_timer, audio_pump);
    btstack_run_loop_set_timer(&s_audio_timer, audio_timer_interval);
    btstack_run_loop_add_timer(&s_audio_timer);
}

static void audio_pump_stop(void)
{
    if (!s_streaming)
    {
        return;
    }
    s_streaming = false;
    btstack_run_loop_remove_timer(&s_audio_timer);
}

void start_led_blink(void)
{
    led_set_mode(LED_PLAYING);
}

static void boot_connect_handler(btstack_timer_source_t *ts)
{
    (void)ts;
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
    if (!s_connected || media_tracker.avrcp_cid != 0U || s_avrcp_retries >= 6U)
    {
        return;
    }
    s_avrcp_retries++;
    uint16_t cid = 0U;
    const int st = avrcp_connect(s_peer_addr, &cid);
    (void)st;
    media_tracker.avrcp_cid = cid;
    if (media_tracker.avrcp_cid == 0U)
    {
        btstack_run_loop_set_timer(ts, 1500);
        btstack_run_loop_add_timer(ts);
    }
}

static void avrcp_connect_start(void)
{
    s_avrcp_retries = 1U;
    uint16_t cid = 0U;
    const int st = avrcp_connect(s_peer_addr, &cid);
    media_tracker.avrcp_cid = cid;
    (void)st;
    btstack_run_loop_remove_timer(&s_avrcp_retry_timer);
    btstack_run_loop_set_timer_handler(&s_avrcp_retry_timer, avrcp_retry_handler);
    btstack_run_loop_set_timer(&s_avrcp_retry_timer, 1500);
    btstack_run_loop_add_timer(&s_avrcp_retry_timer);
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
        (s_last_start_attempt_ms == 0U || (now - s_last_start_attempt_ms) > 2000U))
    {
        s_last_start_attempt_ms  = now;
        s_stream_start_pending   = true;
        avdtp_source_start_stream(media_tracker.avdtp_cid, media_tracker.local_seid);
    }
    btstack_run_loop_set_timer(ts, 200);
    btstack_run_loop_add_timer(ts);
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
                if (s_sdp_retries < 3U && s_con_handle != 0U)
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
                if (s_con_handle != 0U)
                {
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
                    settings()->cur_slot = (uint8_t)slot;
                    settings_mark_dirty();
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
                    codec_ldac_on_configuration(packet);
                    break;
                }
#endif
#ifdef HAVE_LHDC
                if (codec_lhdc_matches(vendor, codec))
                {
                    codec_lhdc_on_configuration(packet);
                    break;
                }
#endif
#ifdef HAVE_AACELD
                if (codec_aaceld_matches(vendor, codec))
                {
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
            if (status != 0U)
            {
                ULOG_LITE("A2DP: media connection failed (%u)\n", status);
                break;
            }

            media_tracker.local_seid  = avdtp_subevent_streaming_connection_established_get_local_seid(packet);
            media_tracker.remote_seid = avdtp_subevent_streaming_connection_established_get_remote_seid(packet);

            {
                const int m = avdtp_max_media_payload_size(media_tracker.avdtp_cid,
                                                           media_tracker.local_seid);
                media_tracker.max_media_payload_size = (m >= 0x290 && m <= 1024) ? m : 0x290;
            }
#ifdef HAVE_LDAC
            /* 媒体 MTU 已知：LDAC 重新计算打包预算。 */
            codec_ldac_on_media_open();
#endif
#ifdef HAVE_AAC_FDK
            if (cur_codec == CODEC_ID_AAC)
            {
                codec_aac_on_media_open();
            }
#endif

            ULOG_LITE("A2DP: media channel up, starting stream\n");
            s_stream_start_pending  = true;
            s_last_start_attempt_ms = btstack_run_loop_get_time_ms();
            avdtp_source_start_stream(media_tracker.avdtp_cid, media_tracker.local_seid);

            s_avrcp_retries = 0U;
            avrcp_connect_start();
            break;
        }

        case AVDTP_SUBEVENT_SIGNALING_ACCEPT:
        {
            const uint8_t signal = avdtp_subevent_signaling_accept_get_signal_identifier(packet);
            if (signal == AVDTP_SI_START)
            {
                ULOG_LITE("A2DP: stream started\n");
                s_stream_start_pending = false;
#ifdef HAVE_AACELD
                if (cur_codec == CODEC_ID_AACELD)
                {
                    /* 每次 START 都从新的毫秒时间线开始，和 参考工程 一致。 */
                    codec_aaceld_reset_rtp_clock();
                }
#endif
                /* 必须在 START 被接受后改包型；在 media-up 时发会被
                   控制器的 start 流程覆盖。MOONDROP LHDC 1000 实测
                   3-DH5=200 包/s、0 drops；WF LDAC 只用 2-DH5。 */
                if (cur_codec == CODEC_ID_LDAC)
                {
                    a2dp_source_force_2dh5();
                }
#ifdef HAVE_LHDC
                else if (cur_codec == CODEC_ID_LHDC)
                {
                    if (codec_lhdc_live_kbps() >= 990)
                    {
                        a2dp_source_force_3dh5();
                    }
                    else
                    {
                        a2dp_source_force_2dh5();
                    }
                }
#endif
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
                s_stream_start_pending = false;
            }
            else if (signal == AVDTP_SI_SET_CONFIGURATION)
            {
#ifdef HAVE_AACELD
                /* AirPods may reject Apple ELD; fall back to AAC-LC. */
                if (codec_aaceld_is_available())
                {
                    ULOG_LITE("A2DP: SET_CONFIGURATION rejected — disabling AAC-ELD, retrying AAC-LC\n");
                    codec_aaceld_note_capability(false);
                    set_next_capablity_and_start_stream();
                }
#endif
            }
            break;
        }

        case AVDTP_SUBEVENT_STREAMING_CAN_SEND_MEDIA_PACKET_NOW:
        {
            const codec_ops_t *ops = codec_by_id(cur_codec);
            if (ops != NULL && ops->send != NULL && media_tracker.codec_ready_to_send != 0U)
            {
                ops->send();

                /* 包型必须在真正开始发包后设置；START 时的设置会被
                   控制器启动流程覆盖。首包发送后补一次即可。 */
                if (!s_pkt_type_forced)
                {
                    s_pkt_type_forced = true;
                    if (cur_codec == CODEC_ID_LDAC)
                    {
                        a2dp_source_force_2dh5();
                    }
#ifdef HAVE_LHDC
                    else if (cur_codec == CODEC_ID_LHDC)
                    {
                        if (codec_lhdc_live_kbps() >= 990)
                        {
                            a2dp_source_force_3dh5();
                        }
                        else
                        {
                            a2dp_source_force_2dh5();
                        }
                    }
#endif
                }

                /* LDAC 96k/990 / LHDC 192k：发送完成后立刻补编码下一包，
                   避免只靠 1 ms 定时器、被 HCI 事件挤掉后周期性少发。 */
                if ((cur_codec == CODEC_ID_LDAC || cur_codec == CODEC_ID_LHDC) &&
                    ops->fill != NULL &&
                    media_tracker.codec_ready_to_send == 0U)
                {
                    (void)ops->fill(&media_tracker);
                    if (media_tracker.codec_storage_count > 0U)
                    {
                        media_tracker.codec_ready_to_send = 1U;
                        a2dp_source_stream_endpoint_request_can_send_now(
                            media_tracker.avdtp_cid, media_tracker.local_seid);
                    }
                }
            }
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
            if (s_con_handle != 0U)
            {
                /* 已经连上了（例如刚手动 pair）：不要再为同一只耳机
                   发起第二条 ACL，否则会把正在播放的流打断。 */
                ULOG_LITE("already connected, ignoring inquiry complete\n");
                break;
            }
            if (s_scan_peer_valid)
            {
                memcpy(s_peer_addr, s_scan_peer, sizeof(bd_addr_t));
                /* 与 参考工程 一致：不主动认证/加密，直接建 SDP/AVDTP。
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
                (void)hci_send_cmd(&hci_create_connection, s_peer_addr,
                                   hci_usable_acl_packet_types(), 1, 0, 0, 1);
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
            const bool pair_match =
                (s_pair_slot != 0U) && (memcmp(addr, s_pair_mac, 6U) == 0);
            const bool wanted =
                pair_match ||
                (s_pending_slot != 0U && new_slot == (int)s_pending_slot) ||
                (s_con_handle == 0U && new_slot > 0) ||
                (new_slot > 0 && new_slot == (int)pair_slots_cur());

            /* 只允许当前目标耳机在线。其它耳机开盖主动连上来时，拒绝它，
               避免它把正在播放的链路状态/槽位配置搅乱。 */
            if (!wanted)
            {
                ULOG_LITE("reject unsolicited ACL from %s (slot %d, cur %u)\n",
                       bd_addr_to_str(addr), new_slot, (unsigned)pair_slots_cur());
                gap_disconnect(new_handle);
                break;
            }
            if (s_con_handle != 0U && s_con_handle != new_handle)
            {
                ULOG_LITE("ACL switch: drop old 0x%04x, accept 0x%04x\n",
                       s_con_handle, new_handle);
                gap_disconnect(s_con_handle);
            }

            memcpy(s_peer_addr, addr, sizeof(bd_addr_t));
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
            if (opcode == HCI_OPCODE_HCI_SET_CONNECTION_ENCRYPTION)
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
                if (s_con_handle != 0U)
                {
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
            if (s_con_handle != 0U && disc_handle != s_con_handle)
            {
                ULOG_LITE("ignore stale ACL disconnect 0x%04x\n", disc_handle);
                break;
            }
            btstack_run_loop_remove_timer(&s_acl_settle_timer);
            btstack_run_loop_remove_timer(&s_pkt_type_timer);
            audio_pump_stop();
            {
                /* Free the encoder (and stop its core1 task) at link loss,
                   then clear the stale codec id so USB PCM is not converted
                   for a codec that is no longer running. */
                const codec_ops_t *ops = codec_by_id(cur_codec);
                if (ops != NULL && ops->release != NULL)
                {
                    ops->release();
                }
                cur_codec = CODEC_ID_NONE;
                usb_audio_clear_request();
            }
            s_connected = false;
            s_con_handle = 0U;
            s_auth_done = false;
            s_avdtp_retry_sent = false;
            s_security_pending = false;
            s_sdp_retries = 0U;
            s_stream_start_pending = false;
            s_pkt_type_forced = false;
            media_tracker.avdtp_cid = 0U;
            media_tracker.avrcp_cid = 0U;
            audio_slot_request_flush(false);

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

    const uint32_t now = btstack_run_loop_get_time_ms();
    if (s_last_avrcp_op_ms != 0U && (now - s_last_avrcp_op_ms) < 250U)
    {
        return;
    }
    s_last_avrcp_op_ms = now;

    switch (avrcp_subevent_operation_get_operation_id(packet))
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
            set_bt_volume(media_tracker.volume);
            (void)avrcp_controller_enable_notification(
                cid, AVRCP_NOTIFICATION_EVENT_VOLUME_CHANGED);
        }
        else
        {
            media_tracker.avrcp_cid = 0U;
        }
    }
    else if (packet[2] == AVRCP_SUBEVENT_CONNECTION_RELEASED)
    {
        media_tracker.avrcp_cid = 0U;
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
        avdtp_source_start_stream(media_tracker.avdtp_cid, media_tracker.local_seid);
    }
}

void a2dp_source_apply_eld_rate(void)
{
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
    if (s_con_handle != 0U)
    {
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
    if (s_con_handle != 0U)
    {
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

void core1_aaceld_encoder_loop(void)
{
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

void a2dp_source_set_event_callback(a2dp_source_event_cb_t callback)
{
    s_event_cb = callback;
}

void a2dp_source_scan_manual(void)
{
    if (!bt_on_main_thread()) { (void)bt_post_simple(BT_CMD_SCAN); return; }
    /* 用户主动扫描优先于开机重连/槽位切换。 */
    s_boot_retry_active = false;
    s_boot_retries      = 0U;
    s_pending_slot      = 0U;
    btstack_run_loop_remove_timer(&s_boot_timer);
    btstack_run_loop_remove_timer(&s_slot_timer);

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

    if (s_con_handle != 0U)
    {
        if (s_slot_wait_retries < 6U)
        {
            ++s_slot_wait_retries;
            gap_disconnect(s_con_handle);
            btstack_run_loop_set_timer_handler(&s_slot_timer, slot_connect_handler);
            btstack_run_loop_set_timer(&s_slot_timer, 500);
            btstack_run_loop_add_timer(&s_slot_timer);
        }
        else
        {
            s_slot_wait_retries = 0U;
            s_pending_slot      = 0U;
            emit_state("idle");
        }
        return;
    }
    s_slot_wait_retries = 0U;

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

static void pair_timeout_handler(btstack_timer_source_t *ts)
{
    (void)ts;
    if (s_pair_slot != 0U)
    {
        emit_event("EVT PAIR %u err", (unsigned)s_pair_slot);
        s_pair_slot            = 0U;
        s_pair_wait_disconnect = false;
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
        emit_state("idle");
        return;
    }

    /* 只有 A2DP 真正 connected 时才提前返回。只有残留 ACL handle
       但 s_connected=false 必须继续走断开/重拨，否则 connect 命令会
       假成功，AirPods 永远回不来。 */
    if (s_con_handle != 0U && s_connected && pair_slots_cur() == slot)
    {
        emit_state("connected");
        return;
    }

    s_user_disconnect         = false;
    s_pair_slot               = 0U;
    s_pair_wait_disconnect    = false;
    s_slot_reconnect_attempts = 0U;
    s_slot_wait_retries       = 0U;
    s_pending_slot            = slot;
    s_boot_retry_active       = false;
    s_boot_retries            = 0U;
    btstack_run_loop_remove_timer(&s_boot_timer);
    btstack_run_loop_remove_timer(&s_pair_timer);

    if (s_con_handle != 0U)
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
    s_pair_wait_disconnect    = false;
    s_boot_retry_active       = false;
    s_boot_retries            = 0U;
    btstack_run_loop_remove_timer(&s_boot_timer);

    btstack_run_loop_remove_timer(&s_pair_timer);
    btstack_run_loop_set_timer_handler(&s_pair_timer, pair_timeout_handler);
    btstack_run_loop_set_timer(&s_pair_timer, 15000);
    btstack_run_loop_add_timer(&s_pair_timer);
    emit_event("EVT PAIR %u connecting", (unsigned)slot);

    if (s_con_handle != 0U)
    {
        /* 先断开旧耳机，断开事件里再连目标 MAC。 */
        s_pair_wait_disconnect = true;
        gap_disconnect(s_con_handle);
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

    if (s_con_handle != 0U && memcmp(s_peer_addr, ps.mac, 6U) == 0)
    {
        s_user_disconnect = true;
        gap_disconnect(s_con_handle);
    }
    (void)pair_slots_clear(slot);
    a2dp_source_forget_addr(ps.mac);

    if (s_pair_slot == slot)
    {
        s_pair_slot = 0U;
        btstack_run_loop_remove_timer(&s_pair_timer);
    }
    emit_state("idle");
}

static void rate_resync_handler(btstack_timer_source_t *ts)
{
    (void)ts;
    if (!s_rate_resync_active)
    {
        return;
    }
    s_rate_resync_active = false;
    if (s_con_handle == 0U ||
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

    gap_disconnect(s_con_handle);
}

static void a2dp_usb_stream_stop(void)
{
    s_last_usb_pcm_ms     = 0U;
    s_stream_start_pending = false;
    audio_slot_request_flush(false);

    if (s_streaming)
    {
        (void)avdtp_suspend_stream(media_tracker.avdtp_cid, media_tracker.local_seid);
        audio_pump_stop();
    }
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
        s_con_handle == 0U)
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
    /* LDAC 只支持 44.1/48/88.2/96；LHDC 额外支持 192。 */
    if (cur_codec == CODEC_ID_LDAC)
    {
        if (rate != 44100U && rate != 48000U && rate != 88200U &&
            rate != 96000U)
        {
            return;
        }
    }
    else
    {
        if (rate != 44100U && rate != 48000U &&
            rate != 96000U && rate != 192000U)
        {
            return;
        }
    }

    s_rate_resync_active = true;
    btstack_run_loop_remove_timer(&s_rate_resync_timer);
    btstack_run_loop_set_timer_handler(&s_rate_resync_timer, rate_resync_handler);
    btstack_run_loop_set_timer(&s_rate_resync_timer, 300);
    btstack_run_loop_add_timer(&s_rate_resync_timer);
}

/* 高码率 A2DP 媒体包用 2-DH5：1000 kbps 单包约 647 B，默认包型在
   真实音乐下会退到 BR/低效包型，实测只能到 ~174 包/s；强制 2-DH5
   后恢复到 ~199 包/s、丢样接近 0。AAC/ELD/SBC 不强制。 */
void a2dp_source_console_pkt(uint16_t types)
{
    if (!bt_on_main_thread())
    {
        bt_cmd_t c = { .op = (uint8_t)BT_CMD_CONSOLE_PKT, .rate = types };
        (void)bt_cmd_post(&c);
        return;
    }
    if (s_con_handle != 0U)
    {
        (void)hci_send_cmd(&hci_change_connection_packet_type, s_con_handle, types);
    }
}

void a2dp_source_force_2dh5(void)
{
    if (!bt_on_main_thread()) { (void)bt_post_simple(BT_CMD_FORCE_2DH5); return; }
    if (s_con_handle != 0U)
    {
        (void)hci_send_cmd(&hci_change_connection_packet_type,
                           s_con_handle, 0x1000U);
    }
}

void a2dp_source_force_3dh5(void)
{
    if (!bt_on_main_thread()) { (void)bt_post_simple(BT_CMD_FORCE_3DH5); return; }
    if (s_con_handle != 0U)
    {
        (void)hci_send_cmd(&hci_change_connection_packet_type,
                           s_con_handle, 0x2000U);
    }
}

static void pkt_type_timer_handler(btstack_timer_source_t *ts)
{
    (void)ts;
    if (s_con_handle == 0U)
    {
        return;
    }
    if (cur_codec == CODEC_ID_LDAC)
    {
        a2dp_source_force_2dh5();
    }
#ifdef HAVE_LHDC
    else if (cur_codec == CODEC_ID_LHDC)
    {
        if (codec_lhdc_live_kbps() >= 990)
        {
            a2dp_source_force_3dh5();
        }
        else
        {
            a2dp_source_force_2dh5();
        }
    }
#endif
}

void a2dp_source_read_rssi(void)
{
    if (!bt_on_main_thread()) { (void)bt_post_simple(BT_CMD_READ_RSSI); return; }
    if (s_con_handle != 0U)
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

    if (s_con_handle != 0U)
    {
        gap_disconnect(s_con_handle);
    }
    else
    {
        emit_state("idle");
    }
}

/* ==================== 初始化 ==================== */

int btstack_main(int argc, const char *argv[])
{
    (void)argc;
    (void)argv;

    s_btstack_task_handle = xTaskGetCurrentTaskHandle();
    bt_cmd_init();
    s_btstack_ready = true;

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

    /* 与 参考工程 一致：允许耳机发起角色切换；inquiry 带 RSSI/EIR */
    hci_set_master_slave_policy(0);
    hci_set_inquiry_mode(INQUIRY_MODE_RSSI_AND_EIR);

    /* 与 参考工程 相同的 CoD；但 **不要开 sniff**：
       LHDC 192k/900 是 5 ms 一包（200 包/s），sniff 会把链路拉到
       ~8-10 ms 才放一个 ACL 包，实测吐量只有 ~120 包/s。S31 不做
       低功耗，必须保持 active mode。 */
    gap_set_class_of_device(0x200414);
    gap_set_default_link_policy_settings(LM_LINK_POLICY_ENABLE_ROLE_SWITCH);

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
