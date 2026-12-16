/*
 * codec_aaceld.c — Apple AAC-ELD (vendor 0x004C, codec 0x8001).
 *
 * S31 port: 48 kHz / 16-bit ELD path using FDK-AAC AOT 39, raw AUs with
 * Apple's 4-byte AU header. The codec requests USB 48k/16; 16-bit PCM at
 * other rates is resampled by the USB callback and 24-bit PCM is truncated
 * to S16, so the encoder always sees 48k/16.
 */

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_timer.h"

#include "codec.h"
#include "codec_fdk.h"
#include "codec_pkt_pool.h"
#include "codec_wake.h"
#include "service/log/usbpods_log.h"
#include "service/mode/bt_core_mode.h"
#include "../a2dp_engine.h"
#include "../btstack_avdtp_source.h"
#include "device/usb/uac2.h"
#include "service/settings/settings.h"

#define A2DP_CODEC_VENDOR_ID_APPLE 0x004C
#define A2DP_APPLE_CODEC_AAC_ELD   0x8001
#define ELD_GRANULE_SAMPLES        480U
#define ELD_DEFAULT_BITRATE        256000U
#define ELD_MAX_AUS_PER_PACKET     3U

static avdtp_stream_endpoint_t *stream_endpoint_aaceld;
static bool have_aaceld;
static uint16_t s_eld_seq;
static uint32_t s_eld_rtp_base_ms;
static uint32_t s_eld_dbg_last_ms;
static uint32_t s_eld_dbg_count;

/* ELD 编码固定在 core1 独立任务，BTstack 只搬运/发送。
   单 AU/包符合 Apple “up to 3 frames per RTP”，100 AU/s 的包率可控。 */
#define ELD_PKT_QUEUE 8
#define ELD_PKT_MAX   1024
#define ELD_SEND_RETRY_MAX 20U
typedef struct
{
    uint16_t len;
    uint8_t  frames;
    uint8_t  data[ELD_PKT_MAX];
} eld_pkt_t;

static eld_pkt_t        *s_eld_pkts;
static volatile uint8_t s_eld_head;
static volatile uint8_t s_eld_tail;
static volatile uint8_t s_eld_count;
static portMUX_TYPE     s_eld_mux = portMUX_INITIALIZER_UNLOCKED;
static TaskHandle_t     s_eld_task;
static portMUX_TYPE     s_eld_wake_mux = portMUX_INITIALIZER_UNLOCKED;
static _Atomic bool     s_eld_active;
/* 发送背压重试状态，语义同 LDAC/LHDC：保留当前 AU 包 2 ms 后重试。 */
static volatile bool    s_eld_send_retry_pending;
static volatile int64_t s_eld_send_retry_at_us;
static volatile uint8_t s_eld_send_retries;

static void eld_pkt_reset(void)
{
    taskENTER_CRITICAL(&s_eld_mux);
    s_eld_head  = 0U;
    s_eld_tail  = 0U;
    s_eld_count = 0U;
    taskEXIT_CRITICAL(&s_eld_mux);
}

static eld_pkt_t *eld_pkt_peek(void)
{
    eld_pkt_t *pkt = NULL;
    taskENTER_CRITICAL(&s_eld_mux);
    if (s_eld_pkts != NULL && s_eld_count > 0U)
    {
        pkt = &s_eld_pkts[s_eld_tail];
    }
    taskEXIT_CRITICAL(&s_eld_mux);
    return pkt;
}

static void eld_pkt_consume(void)
{
    taskENTER_CRITICAL(&s_eld_mux);
    if (s_eld_count > 0U)
    {
        s_eld_tail = (uint8_t)((s_eld_tail + 1U) % ELD_PKT_QUEUE);
        --s_eld_count;
    }
    taskEXIT_CRITICAL(&s_eld_mux);
    codec_aaceld_wake();
}

void codec_aaceld_wake(void)
{
    codec_wake_task(&s_eld_wake_mux, &s_eld_task);
}

/* 单生产者（ELD 编码任务）/单消费者（BTstack fill）环形队列。
   payload 在 PSRAM 中，拷贝放在自旋锁外；调用方持有 codec_fdk_lock，
   flush/重配拿同一把锁，避免边写 payload 边清队列。 */
static void eld_pkt_push(const uint8_t *data, uint16_t len, uint8_t frames)
{
    if (data == NULL || len == 0U || len > ELD_PKT_MAX ||
        s_eld_pkts == NULL || s_eld_count >= ELD_PKT_QUEUE)
    {
        return;
    }
    const uint8_t head = s_eld_head;
    eld_pkt_t *pkt = &s_eld_pkts[head];
    pkt->len    = len;
    pkt->frames = frames;
    memcpy(pkt->data, data, len);
    __sync_synchronize();

    taskENTER_CRITICAL(&s_eld_mux);
    if (s_eld_pkts != NULL && s_eld_count < ELD_PKT_QUEUE)
    {
        s_eld_head = (uint8_t)((head + 1U) % ELD_PKT_QUEUE);
        ++s_eld_count;
    }
    taskEXIT_CRITICAL(&s_eld_mux);
}

void codec_aaceld_reset_rtp_clock(void)
{
    /* Apple AAC-ELD 的实测时间线是 1 kHz 毫秒时钟（参考工程对 macOS→AirPods
       3732 个包的抓包结论），不是标准 AAC 的 48 kHz 采样计数；按采样时钟
       累加会让 AirPods 数秒内静音。 */
    s_eld_rtp_base_ms = 0U;
    media_tracker.rtp_timestamp = 0U;
}

void codec_aaceld_note_capability(bool present){ have_aaceld = present; }
bool codec_aaceld_is_available(void){ return have_aaceld; }
static bool aaceld_available(void){ return have_aaceld; }

/* 媒体 L2CAP 建立后真实 MTU 才可知：丢掉按默认 payload 预编码的包，
   避免第一包过大卡住发送队列。 */
void codec_aaceld_on_media_open(void)
{
    codec_fdk_lock();
    eld_pkt_reset();
    codec_fdk_unlock();
    s_eld_send_retry_pending = false;
    s_eld_send_retries = 0U;
    media_tracker.codec_xfer_active   = 0U;
    media_tracker.codec_xfer_data     = NULL;
    media_tracker.codec_xfer_len      = 0U;
    media_tracker.codec_xfer_frames   = 0U;
    media_tracker.codec_storage_count = 0U;
    media_tracker.codec_num_frames    = 0U;
    media_tracker.codec_ready_to_send = 0U;
}

bool codec_aaceld_matches(uint32_t vendor_id, uint16_t codec_id){
    return vendor_id == A2DP_CODEC_VENDOR_ID_APPLE && codec_id == A2DP_APPLE_CODEC_AAC_ELD;
}

/* vendor(4) + codec(2) + object(2) + freq/ch(2) + reserved(1) + vbr/bitrate(3) */
static uint8_t media_aaceld_codec_capabilities[] = {
    0x4C, 0x00, 0x00, 0x00,
    0x01, 0x80,
    0x00, 0x80,                /* AAC-ELD */
    0x00, 0x8C,                /* 48 kHz + stereo */
    0x00,
    0x83, 0xE8, 0x00           /* VBR bit + 256 kbps */
};

static uint8_t local_stream_endpoint_aaceld_media_codec_configuration[14];

static uint8_t aaceld_configure(void){
    int aaceld_num = -1;
    if (num_remote_seps == 0){
        ULOG_ERR("Remote Stream Endpoints not discovered yet\n");
        return ERROR_CODE_UNSUPPORTED_FEATURE_OR_PARAMETER_VALUE;
    }
    for (int i = 0; i < num_remote_seps; i++){
        if (remote_seps[i].vendor_id == A2DP_CODEC_VENDOR_ID_APPLE &&
            remote_seps[i].codec_id == A2DP_APPLE_CODEC_AAC_ELD){
            selected_remote_sep_index = i;
            aaceld_num = i;
            break;
        }
    }
    if (aaceld_num < 0){
        ULOG_ERR("not found Apple AAC-ELD\n");
        return ERROR_CODE_UNSUPPORTED_FEATURE_OR_PARAMETER_VALUE;
    }

    avdtp_media_codec_type_t codec_type =
        remote_seps[aaceld_num].sep.capabilities.media_codec.media_codec_type;
    if (codec_type != AVDTP_CODEC_NON_A2DP) {
        ULOG_ERR("AAC-ELD codec type mismatch\n");
        return ERROR_CODE_UNSUPPORTED_FEATURE_OR_PARAMETER_VALUE;
    }

    if (stream_endpoint_aaceld == NULL) {
        stream_endpoint_aaceld = a2dp_source_create_stream_endpoint(
            AVDTP_AUDIO, AVDTP_CODEC_NON_A2DP,
            media_aaceld_codec_capabilities, sizeof(media_aaceld_codec_capabilities),
            local_stream_endpoint_aaceld_media_codec_configuration,
            sizeof(local_stream_endpoint_aaceld_media_codec_configuration));
        if (stream_endpoint_aaceld == NULL) {
            ULOG_ERR("AAC-ELD: stream endpoint pool exhausted\n");
            return ERROR_CODE_MEMORY_CAPACITY_EXCEEDED;
        }
        btstack_assert(stream_endpoint_aaceld != NULL);
        stream_endpoint_aaceld->media_codec_configuration_info =
            local_stream_endpoint_aaceld_media_codec_configuration;
        stream_endpoint_aaceld->media_codec_configuration_len =
            sizeof(local_stream_endpoint_aaceld_media_codec_configuration);
        avdtp_source_register_delay_reporting_category(
            avdtp_local_seid(stream_endpoint_aaceld));
    }

    sc.local_stream_endpoint = stream_endpoint_aaceld;
    media_tracker.local_seid  = avdtp_local_seid(sc.local_stream_endpoint);
    media_tracker.remote_seid = remote_seps[aaceld_num].sep.seid;

    sc.local_stream_endpoint->remote_configuration_bitmap =
        store_bit16(sc.local_stream_endpoint->remote_configuration_bitmap,
                    AVDTP_MEDIA_CODEC, 1);
    sc.local_stream_endpoint->remote_configuration.media_codec.media_type = AVDTP_AUDIO;
    sc.local_stream_endpoint->remote_configuration.media_codec.media_codec_type = codec_type;

    memcpy(media_codec_config_data, media_aaceld_codec_capabilities, 6);
    media_codec_config_data[6]  = 0x00;  /* object type AAC-ELD */
    media_codec_config_data[7]  = 0x80;
    media_codec_config_data[8]  = 0x00;  /* 48 kHz + stereo */
    media_codec_config_data[9]  = 0x84;
    media_codec_config_data[10] = 0x00;
    media_codec_config_data[11] = 0x83;  /* VBR bit + 256 kbps */
    media_codec_config_data[12] = 0xE8;
    media_codec_config_data[13] = 0x00;
    media_codec_config_len = 14;

    avdtp_capabilities_t new_configuration;
    new_configuration.media_codec.media_type = AVDTP_AUDIO;
    new_configuration.media_codec.media_codec_type = codec_type;
    new_configuration.media_codec.media_codec_information_len = media_codec_config_len;
    new_configuration.media_codec.media_codec_information = media_codec_config_data;
    const uint8_t status = avdtp_source_set_configuration(
        media_tracker.avdtp_cid, media_tracker.local_seid, media_tracker.remote_seid,
        1 << AVDTP_MEDIA_CODEC, new_configuration);
    ULOG_LITE("Set Apple AAC-ELD Connection Result is %u\n", (unsigned)status);
    return status;
}

static void aaceld_encoder_task(void *arg)
{
    (void)arg;
    uint8_t out[ELD_PKT_MAX - 4];
    uint32_t oversize_log_ms = 0U;

    for (;;)
    {
        if (!atomic_load(&s_eld_active) || handleAAC == NULL || !check_is_streaming())
        {
            (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(5));
            continue;
        }
        if (s_eld_count >= ELD_PKT_QUEUE)
        {
            (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(2));
            continue;
        }

        uint8_t pkt[ELD_PKT_MAX];
        uint16_t len = 0U;
        uint8_t frames = 0U;
        const uint32_t batch_start = btstack_run_loop_get_time_ms();
        int max_payload = (media_tracker.max_media_payload_size > 0)
                              ? media_tracker.max_media_payload_size
                              : 1000;
        if (max_payload > ELD_PKT_MAX)
        {
            max_payload = ELD_PKT_MAX;
        }

        while (frames < 3U)
        {
            codec_fdk_lock();
            if (!atomic_load(&s_eld_active) || handleAAC == NULL ||
                aacinf.inputChannels == 0 || !check_is_streaming())
            {
                codec_fdk_unlock();
                break;
            }
            uint8_t slot_idx;
            if (!audio_slot_pop(&slot_idx))
            {
                codec_fdk_unlock();
                if (frames == 0U)
                {
                    (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(2));
                    break;
                }
                if ((btstack_run_loop_get_time_ms() - batch_start) >= 25U)
                {
                    break;
                }
                (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(2));
                continue;
            }

            const unsigned samples = (aacinf.frameLength > 0)
                                         ? (unsigned)aacinf.frameLength
                                         : ELD_GRANULE_SAMPLES;
            const unsigned required = samples * (unsigned)aacinf.inputChannels;
            int out_size = (int)sizeof(out);
            AACENC_BufDesc in_buf = {0}, out_buf = {0};
            AACENC_InArgs in_args = {0};
            AACENC_OutArgs out_args = {0};
            int in_identifier = IN_AUDIO_DATA;
            int in_size = (int)(required * sizeof(int16_t));
            int in_elem_size = 2;
            int out_identifier = OUT_BITSTREAM_DATA;
            int out_elem_size = 1;
            void *in_ptr = audio_slot_data(slot_idx);
            void *out_ptr = out;

            in_buf.numBufs = 1;
            in_buf.bufs = &in_ptr;
            in_buf.bufferIdentifiers = &in_identifier;
            in_buf.bufSizes = &in_size;
            in_buf.bufElSizes = &in_elem_size;
            out_buf.numBufs = 1;
            out_buf.bufs = &out_ptr;
            out_buf.bufferIdentifiers = &out_identifier;
            out_buf.bufSizes = &out_size;
            out_buf.bufElSizes = &out_elem_size;
            in_args.numInSamples = (INT)required;

            const AACENC_ERROR err = aacEncEncode(handleAAC, &in_buf, &out_buf,
                                                  &in_args, &out_args);
            audio_slot_release(slot_idx);
            codec_fdk_unlock();
            if (err != AACENC_OK || out_args.numOutBytes <= 0 ||
                out_args.numOutBytes > (int)sizeof(out))
            {
                if (err != AACENC_OK)
                {
                    ULOG_ERR("AAC-ELD encode error %d\n", (int)err);
                }
                if (frames > 0U)
                {
                    break;
                }
                continue;
            }

            const unsigned au = (unsigned)out_args.numOutBytes;
            const bool au_fits = (au + 4U <= (unsigned)max_payload);
            if (!au_fits)
            {
                /* 单个 AU 已超过协商的媒体 payload：无法组包，丢弃该 AU
                   （限频报警）；不能每个 slot 都重试并永久吞掉所有 PCM。 */
                if (frames > 0U)
                {
                    codec_fdk_lock();
                    if (atomic_load(&s_eld_active) && check_is_streaming())
                    {
                        eld_pkt_push(pkt, len, frames);
                    }
                    codec_fdk_unlock();
                    len = 0U;
                    frames = 0U;
                }
                const uint32_t now_ms = btstack_run_loop_get_time_ms();
                if (now_ms - oversize_log_ms >= 5000U)
                {
                    oversize_log_ms = now_ms;
                    ULOG_ERR("AAC-ELD: AU %u B exceeds payload %d B, dropping\n",
                             (unsigned)au, max_payload);
                }
                continue;
            }
            if (frames > 0U &&
                (unsigned)len + 4U + au > (unsigned)max_payload)
            {
                /* 当前批已有完整 AU：先发布这一包，再把刚编码的 AU 放进新包，
                   不要像以前一样 break 后把已编码 AU 静默丢掉。 */
                codec_fdk_lock();
                if (atomic_load(&s_eld_active) && check_is_streaming())
                {
                    eld_pkt_push(pkt, len, frames);
                }
                codec_fdk_unlock();
                len = 0U;
                frames = 0U;
            }

            const uint16_t seq = s_eld_seq & 0x0FFFU;
            s_eld_seq = (uint16_t)((s_eld_seq + 1U) & 0x0FFFU);
            pkt[len + 0] = (uint8_t)(0xB0U | ((seq >> 8) & 0x0FU));
            pkt[len + 1] = (uint8_t)(seq & 0xFFU);
            pkt[len + 2] = (uint8_t)(0x10U | ((au >> 8) & 0x0FU));
            pkt[len + 3] = (uint8_t)(au & 0xFFU);
            memcpy(&pkt[len + 4], out, au);
            len = (uint16_t)(len + 4U + au);
            ++frames;
        }

        if (frames > 0U && atomic_load(&s_eld_active) && check_is_streaming())
        {
            /* 在 FDK 锁内完成 PSRAM 包入队，与 flush/重配互斥。 */
            codec_fdk_lock();
            if (atomic_load(&s_eld_active) && check_is_streaming())
            {
                eld_pkt_push(pkt, len, frames);
            }
            codec_fdk_unlock();
        }
    }
}

static void aaceld_stop_task(void)
{
    atomic_store(&s_eld_active, false);
    /* 持锁删除任务（任务拿到 FDK 锁后才复查 active），避免删除持有
       s_fdk_lock 的任务后锁永远无法释放。 */
    unsigned hwm = 0U;
    codec_fdk_lock();
    TaskHandle_t task = NULL;
    portENTER_CRITICAL_SAFE(&s_eld_wake_mux);
    task = s_eld_task;
    s_eld_task = NULL;
    portEXIT_CRITICAL_SAFE(&s_eld_wake_mux);
    if (task != NULL)
    {
        hwm = (unsigned)uxTaskGetStackHighWaterMark(task);
        vTaskDelete(task);
    }
    codec_fdk_unlock();
    if (hwm != 0U)
    {
        ULOG_LITE("eld_enc stack HWM: %u\n", hwm);
    }
    s_eld_send_retry_pending = false;
    s_eld_send_retries = 0U;
    eld_pkt_reset();
}

/* 流停止/重启：丢掉预编码 AU 和暂存，避免旧音频跨过 SUSPEND。 */
static void aaceld_flush(void)
{
    codec_fdk_lock();
    eld_pkt_reset();
    codec_fdk_unlock();
    s_eld_send_retry_pending = false;
    s_eld_send_retries = 0U;
    media_tracker.codec_xfer_active   = 0U;
    media_tracker.codec_xfer_data     = NULL;
    media_tracker.codec_xfer_len      = 0U;
    media_tracker.codec_xfer_frames   = 0U;
    media_tracker.codec_storage_count = 0U;
    media_tracker.codec_num_frames    = 0U;
    media_tracker.codec_ready_to_send = 0U;
}

static int aaceld_fill(a2dp_media_sending_context_t *context)
{
    if (s_eld_send_retry_pending)
    {
        if (esp_timer_get_time() >= s_eld_send_retry_at_us)
        {
            s_eld_send_retry_pending = false;
            context->codec_ready_to_send = 0U;
        }
        return 0;
    }
    if (!atomic_load(&s_eld_active) || context->codec_ready_to_send != 0U) {
        return 0;
    }
    eld_pkt_t *pkt = eld_pkt_peek();
    if (pkt == NULL || pkt->len == 0U || pkt->len > ELD_PKT_MAX) {
        return 0;
    }
    context->codec_xfer_data   = pkt->data;
    context->codec_xfer_len    = pkt->len;
    context->codec_xfer_frames = pkt->frames;
    context->codec_xfer_active = 1U;
    context->codec_storage_count = pkt->len;
    context->codec_num_frames    = pkt->frames;
    return 0;
}

static void aaceld_send(void)
{
    if (media_tracker.codec_num_frames == 0U ||
        media_tracker.codec_storage_count == 0U) {
        media_tracker.codec_storage_count = 0;
        media_tracker.codec_ready_to_send = 0;
        media_tracker.codec_num_frames = 0;
        return;
    }

    const uint32_t now_ms = btstack_run_loop_get_time_ms();
    const uint32_t gap_ms = (s_eld_dbg_last_ms != 0U)
                                ? (now_ms - s_eld_dbg_last_ms) : 0U;
    const uint8_t *data = media_tracker.codec_xfer_active
                              ? media_tracker.codec_xfer_data
                              : media_tracker.codec_storage;
    const uint16_t len = media_tracker.codec_xfer_active
                             ? media_tracker.codec_xfer_len
                             : media_tracker.codec_storage_count;
    const uint16_t frames = media_tracker.codec_xfer_active
                                ? media_tracker.codec_xfer_frames
                                : media_tracker.codec_num_frames;
    const uint16_t seq0 = (uint16_t)(((data[0] & 0x0FU) << 8) | data[1]);
    (void)seq0;
    (void)frames;
    /* 与参考工程/Apple 实测一致：时间戳以毫秒为步进（1 kHz 时钟），发送
       后再按墙钟推进，不用 AU 采样数累加；发送失败重试期间保持不变。 */
    const uint8_t rc = a2dp_source_stream_send_media_payload_rtp(
        media_tracker.avdtp_cid, media_tracker.local_seid, 0,
        media_tracker.rtp_timestamp, (uint8_t *)data, len);
    a2dp_source_note_send(rc);

    if (s_eld_dbg_count < 5U || (s_eld_dbg_count % 128U) == 0U || gap_ms > 100U) {
        ULOG_FULL("ELD TX #%lu t=%lu seq=%u n=%u len=%u ts=%lu gap=%lu\n",
               (unsigned long)s_eld_dbg_count,
               (unsigned long)now_ms,
               (unsigned)seq0,
               (unsigned)frames,
               (unsigned)len,
               (unsigned long)media_tracker.rtp_timestamp,
               (unsigned long)gap_ms);
    }
    s_eld_dbg_count++;
    s_eld_dbg_last_ms = now_ms;

    if (rc != 0U)
    {
        if (++s_eld_send_retries <= ELD_SEND_RETRY_MAX)
        {
            s_eld_send_retry_pending = true;
            s_eld_send_retry_at_us = esp_timer_get_time() + 2000;
            return;
        }
        s_eld_send_retries = 0U;
        s_eld_send_retry_pending = false;
    }
    else
    {
        s_eld_send_retries = 0U;
        s_eld_send_retry_pending = false;
    }

    if (s_eld_rtp_base_ms == 0U) {
        s_eld_rtp_base_ms = now_ms ? now_ms : 1U;
    }
    media_tracker.rtp_timestamp = now_ms - s_eld_rtp_base_ms;

    if (media_tracker.codec_xfer_active) {
        eld_pkt_consume();
    }
    media_tracker.codec_xfer_active = 0U;
    media_tracker.codec_xfer_data = NULL;
    media_tracker.codec_xfer_len = 0U;
    media_tracker.codec_xfer_frames = 0U;
    media_tracker.codec_storage_count = 0;
    media_tracker.codec_ready_to_send = 0;
    media_tracker.codec_num_frames = 0;
}

void codec_aaceld_on_configuration(const uint8_t *packet)
{
    const uint8_t *info =
        a2dp_subevent_signaling_media_codec_other_configuration_get_media_codec_information(packet);
    const uint16_t len =
        a2dp_subevent_signaling_media_codec_other_configuration_get_media_codec_information_len(packet);
    if (info == NULL || len < 6U) {
        ULOG_ERR("AAC-ELD: short configuration\n");
        return;
    }

    aaceld_stop_task();
    codec_fdk_lock();
    if (handleAAC != NULL) {
        aacEncClose(&handleAAC);
        handleAAC = NULL;
    }
    /* 只打开 AAC 核心模块（0x01）。AAC-ELD 在 48k/256k 下 SBR 关闭；
       打开 SBR 模块（0x03）会额外分配约 33 KB 内部工作区和 36 KB
       PSRAM 动态池，挤压 FDK 需要的内部连续块。 */
    bool setup_ok = false;
    AACENC_ERROR err = AACENC_OK;
    do {
        if (aacEncOpen(&handleAAC, 0x01, 2) != AACENC_OK) {
            ULOG_ERR("AAC-ELD: aacEncOpen failed\n");
            break;
        }
        /* core1 独立任务编码：VBR5 是 AirPods 能持续解码的关键；
           SBR 关闭（48k 下 SBR 太贵，而 VBR 已是 Apple 配置要求的形态）。
           core1 + 5 ms 泵实测 100 AU/s。 */
        if ((err = aacEncoder_SetParam(handleAAC, AACENC_AOT, 39)) != AACENC_OK ||
            (err = aacEncoder_SetParam(handleAAC, AACENC_BITRATE, ELD_DEFAULT_BITRATE)) != AACENC_OK ||
            (err = aacEncoder_SetParam(handleAAC, AACENC_SAMPLERATE, 48000)) != AACENC_OK ||
            (err = aacEncoder_SetParam(handleAAC, AACENC_CHANNELMODE, 2)) != AACENC_OK ||
            (err = aacEncoder_SetParam(handleAAC, AACENC_GRANULE_LENGTH, ELD_GRANULE_SAMPLES)) != AACENC_OK ||
            (err = aacEncoder_SetParam(handleAAC, AACENC_SBR_MODE, 0)) != AACENC_OK ||
            (err = aacEncoder_SetParam(handleAAC, AACENC_BITRATEMODE, 5)) != AACENC_OK ||
            (err = aacEncoder_SetParam(handleAAC, AACENC_PEAK_BITRATE, ELD_DEFAULT_BITRATE)) != AACENC_OK ||
            (err = aacEncoder_SetParam(handleAAC, AACENC_AFTERBURNER, 0)) != AACENC_OK ||
            (err = aacEncoder_SetParam(handleAAC, AACENC_TRANSMUX, TT_MP4_RAW)) != AACENC_OK) {
            ULOG_ERR("AAC-ELD: encoder param failed %d\n", (int)err);
            break;
        }
        if (aacEncEncode(handleAAC, NULL, NULL, NULL, NULL) != AACENC_OK ||
            aacEncInfo(handleAAC, &aacinf) != AACENC_OK) {
            ULOG_ERR("AAC-ELD: encoder init failed\n");
            break;
        }
        /* aacEncOpen(0x01) 没有 SBR 模块，AACENC_SBR_MODE=0 的 setter 会
           成为 no-op；48k/256k 的自动表仍会选 SBR off，但低码率下可能
           自动打开 SBR。没有 hEnvEnc 时 SBR 编码路径会空指针解引用，
           所以在 init 后读回实际模式，异常就 fail-fast。 */
        const UINT sbr_active = aacEncoder_GetParam(handleAAC, AACENC_SBR_MODE);
        if (sbr_active != 0U) {
            ULOG_ERR("AAC-ELD: SBR unexpectedly active (%u)\n", (unsigned)sbr_active);
            break;
        }
        if (aacinf.frameLength != (INT)ELD_GRANULE_SAMPLES) {
            ULOG_ERR("AAC-ELD: unexpected frameLength %d (want 480)\n", (int)aacinf.frameLength);
            break;
        }
        setup_ok = true;
    } while (0);
    if (!setup_ok) {
        if (handleAAC != NULL) {
            aacEncClose(&handleAAC);
            handleAAC = NULL;
        }
        codec_fdk_unlock();
        return;
    }
    acc_num_simples = (uint16_t)aacinf.frameLength;
    rtp_samples_per_frame = acc_num_simples;
    s_eld_seq = 1;   /* Apple starts at 1 */
    s_eld_dbg_last_ms = 0U;
    s_eld_dbg_count = 0U;
    set_current_sample_rate(48000);
    usb_audio_request_format(48000U, 16U);
    codec_fdk_unlock();
    codec_aaceld_reset_rtp_clock();
    /* 10 ms ELD 帧：泵 10 ms；1 ms 泵会在任何停滞后把 3 个 AU 一次性
       灌进 ACL，打乱 Apple 的发送节奏。 */
    /* core1 每 10 ms 产出一个 AU；发送泵必须留出调度余量。
       10 ms 泵实测只有约 83 包/s（120% 欠载），5 ms 泵可稳定 100 AU/s。 */
    audio_timer_interval = 5;
    if (!audio_slot_queue_configure_with_count((uint16_t)acc_num_simples, AUDIO_SLOT_COUNT_ELD)) {
        ULOG_ERR("AAC-ELD: slot arena allocation failed — aborting setup\n");
        atomic_store(&s_eld_active, false);
        codec_fdk_release();
        return;
    }
    s_eld_pkts = (eld_pkt_t *)codec_pkt_pool_acquire(
        CODEC_PKT_OWNER_AACELD, sizeof(eld_pkt_t) * (size_t)ELD_PKT_QUEUE);
    if (s_eld_pkts == NULL) {
        ULOG_ERR("AAC-ELD: packet pool busy — aborting setup\n");
        atomic_store(&s_eld_active, false);
        codec_fdk_release();
        return;
    }
    eld_pkt_reset();
    atomic_store(&s_eld_active, true);
    const uint8_t eld_core = bt_core_mode_eld_core(bt_core_mode_load());
    TaskHandle_t task = NULL;
    if (xTaskCreatePinnedToCore(aaceld_encoder_task, "eld_enc", 16384, NULL, 6,
                                &task, eld_core) != pdPASS) {
        ULOG_ERR("AAC-ELD: encoder task create failed — aborting setup\n");
        atomic_store(&s_eld_active, false);
        task = NULL;
        codec_pkt_pool_release(CODEC_PKT_OWNER_AACELD);
        s_eld_pkts = NULL;
        codec_fdk_release();
        cur_codec = CODEC_ID_NONE;
        return;
    }
    portENTER_CRITICAL_SAFE(&s_eld_wake_mux);
    s_eld_task = task;
    portEXIT_CRITICAL_SAFE(&s_eld_wake_mux);
    cur_codec = CODEC_ID_AACELD;

    ULOG_LITE("AAC-ELD setup: %u Hz / 16-bit / frame %u / %lu kbps / raw AU (core1)\n",
           48000U, (unsigned)acc_num_simples,
           (unsigned long)(ELD_DEFAULT_BITRATE / 1000U));

    avdtp_source_open_stream(media_tracker.avdtp_cid, media_tracker.local_seid,
                             media_tracker.remote_seid);
}

static void aaceld_release(void)
{
    aaceld_stop_task();
    codec_fdk_release();
    codec_pkt_pool_release(CODEC_PKT_OWNER_AACELD);
    s_eld_pkts = NULL;
}

int codec_aaceld_live_kbps(void)
{
    codec_fdk_lock();
    const int kbps = (handleAAC != NULL)
                         ? (int)(ELD_DEFAULT_BITRATE / 1000U) : 0;
    codec_fdk_unlock();
    return kbps;
}

const codec_ops_t codec_aaceld_ops = {
    .id        = CODEC_ID_AACELD,
    .name      = "AAC-ELD",
    .available = aaceld_available,
    .configure = aaceld_configure,
    .release   = aaceld_release,
    .fill      = aaceld_fill,
    .send      = aaceld_send,
    .flush     = aaceld_flush,
};
