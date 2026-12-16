/*
 * codec_sbc.c — SBC, the mandatory A2DP baseline codec.
 *
 * Encoder: BTstack's built-in SBC encoder. Packet: SBC payload header byte
 * (frame count) + frames; RTP clock advances by frames * samples-per-frame.
 */

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#include "codec.h"
#include "../a2dp_engine.h"
#include "../btstack_avdtp_source.h"   /* AUDIO_SLOT_COUNT_* */
#include "device/usb/uac2.h"
#include "service/log/usbpods_log.h"
#include "service/settings/settings.h"
#include "service/settings/pair_slots.h"
#include "codec_pkt_pool.h"
#include "codec_wake.h"


static avdtp_stream_endpoint_t *stream_endpoint_sbc;

/* ---- capability bitmap type ---- */
typedef struct {
    // bitmaps
    uint8_t sampling_frequency_bitmap;
    uint8_t channel_mode_bitmap;
    uint8_t block_length_bitmap;
    uint8_t subbands_bitmap;
    uint8_t allocation_method_bitmap;
    uint8_t min_bitpool_value;
    uint8_t max_bitpool_value;
} media_codec_information_sbc_t;

/* ---- configuration type ---- */
typedef struct {
    int reconfigure;
    int num_channels;
    int sampling_frequency;
    int block_length;
    int subbands;
    int min_bitpool_value;
    int max_bitpool_value;

    int channel_mode;
    int allocation_method;
} avdtp_media_codec_configuration_sbc_t;

/* ---- encoder state ---- */
static btstack_sbc_encoder_state_t sbc_encoder_state;
static uint8_t s_sbc_bitpool;

/* ---- capability template ---- */
static const uint8_t media_sbc_codec_capabilities[] = {
    0xFF,//(AVDTP_SBC_44100 << 4) | AVDTP_SBC_STEREO,
    0xFF,//(AVDTP_SBC_BLOCK_LENGTH_16 << 4) | (AVDTP_SBC_SUBBANDS_8 << 2) | AVDTP_SBC_ALLOCATION_METHOD_LOUDNESS,
    2, 53
};

/* ---- local config buffer ---- */
static uint8_t local_stream_endpoint_sbc_media_codec_configuration[4];

#define SBC_PAYLOAD_HDR 1   /* A2DP SBC media payload header: frame count */

/* SBC 编码从 BTstack 同步路径迁到 CPU1：编码任务只写包队列，
   BTstack 的 fill 只取已编码包。 */
#define SBC_PKT_QUEUE 8
#define SBC_PKT_MAX   1200
typedef struct
{
    uint16_t len;
    uint8_t  frames;
    uint8_t  data[SBC_PKT_MAX];
} sbc_pkt_t;

static sbc_pkt_t        *s_sbc_q;
static volatile uint8_t  s_sbc_head;
static volatile uint8_t  s_sbc_tail;
static volatile uint8_t  s_sbc_count;
static portMUX_TYPE      s_sbc_mux = portMUX_INITIALIZER_UNLOCKED;
static TaskHandle_t      s_sbc_task;
static portMUX_TYPE      s_sbc_wake_mux = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t s_sbc_lock;
static _Atomic bool      s_sbc_active;
/* 当前 SBC 配置下每帧的字节数（固定值）。编码任务先用它判断下一帧
   是否放得下，放不下就把 slot 留在队列里，绝不“先编码再丢弃” —— 那会
   直接吃掉 128 个 PCM 采样，造成周期性断音和噪声。 */
static uint16_t          s_sbc_frame_len;
/* 连续发送失败计数：ACL 忙通常几次就恢复；一直失败说明包永远发不出去，
   超过上限就丢包前进，不能把整个发送队列卡死。 */
static uint8_t           s_sbc_send_retries;

static void sbc_pkt_reset(void)
{
    taskENTER_CRITICAL(&s_sbc_mux);
    s_sbc_head = s_sbc_tail = s_sbc_count = 0U;
    taskEXIT_CRITICAL(&s_sbc_mux);
}

static sbc_pkt_t *sbc_pkt_peek(void)
{
    sbc_pkt_t *pkt = NULL;
    taskENTER_CRITICAL(&s_sbc_mux);
    if (s_sbc_q != NULL && s_sbc_count > 0U)
    {
        pkt = &s_sbc_q[s_sbc_tail];
    }
    taskEXIT_CRITICAL(&s_sbc_mux);
    return pkt;
}

static void sbc_pkt_consume(void)
{
    taskENTER_CRITICAL(&s_sbc_mux);
    if (s_sbc_count > 0U)
    {
        s_sbc_tail = (uint8_t)((s_sbc_tail + 1U) % SBC_PKT_QUEUE);
        --s_sbc_count;
    }
    taskEXIT_CRITICAL(&s_sbc_mux);
    codec_sbc_wake();
}

void codec_sbc_wake(void)
{
    codec_wake_task(&s_sbc_wake_mux, &s_sbc_task);
}

/* 单生产者（SBC 编码任务）/单消费者（BTstack fill）环形队列。
   payload 在 PSRAM 中，拷贝放在自旋锁外；调用方持有 s_sbc_lock，
   flush/重配拿同一把锁，因此不会在写 payload 期间重置队列。 */
static bool sbc_pkt_push(const uint8_t *data, uint16_t len, uint8_t frames)
{
    if (data == NULL || len == 0U || len > SBC_PKT_MAX ||
        s_sbc_q == NULL || s_sbc_count >= SBC_PKT_QUEUE)
    {
        return false;
    }
    const uint8_t head = s_sbc_head;
    sbc_pkt_t *pkt = &s_sbc_q[head];
    pkt->len = len;
    pkt->frames = frames;
    memcpy(pkt->data, data, len);
    __sync_synchronize();

    bool ok = false;
    taskENTER_CRITICAL(&s_sbc_mux);
    if (s_sbc_q != NULL && s_sbc_count < SBC_PKT_QUEUE)
    {
        s_sbc_head = (uint8_t)((head + 1U) % SBC_PKT_QUEUE);
        ++s_sbc_count;
        ok = true;
    }
    taskEXIT_CRITICAL(&s_sbc_mux);
    return ok;
}

static void sbc_encoder_task(void *arg)
{
    (void)arg;
    uint8_t pkt[SBC_PKT_MAX];

    for (;;)
    {
        /* 只在 A2DP 真正 STREAMING 时编码。SUSPEND 期间继续编码只会把
           旧 PCM 灌满包队列，重启流时先播出这几百毫秒的旧音频。 */
        if (!atomic_load(&s_sbc_active) || !check_is_streaming() ||
            s_sbc_count >= SBC_PKT_QUEUE)
        {
            (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(5));
            continue;
        }

        uint8_t frames = 0U;
        uint16_t bytes = 0U;
        /* 媒体通道还没建立时用保守的 656；真实 MTU 在 media-up 时由
           codec_sbc_on_media_open() 重置后重新打包。 */
        int max_payload = (media_tracker.max_media_payload_size > 0)
                              ? media_tracker.max_media_payload_size : 656;
        if (max_payload > SBC_PKT_MAX) max_payload = SBC_PKT_MAX;
        const int payload_limit = max_payload - SBC_PAYLOAD_HDR;

        const uint32_t batch_start = btstack_run_loop_get_time_ms();
        while (frames < 8U)
        {
            /* 空间不够放下一整帧时结束本包，slot 不弹出。SBC 帧长在同一
               配置下恒定（blocks/subbands/bitpool 固定），因此用上一帧的
               长度判断是精确的。 */
            if (frames > 0U && s_sbc_frame_len > 0U &&
                (int)bytes + (int)s_sbc_frame_len > payload_limit)
            {
                break;
            }

            /* 锁只包住编码器状态和 slot 的取/还；等 slot 的时间不再持锁，
               避免 sbc_stop_task()/重配在 BTstack 任务上阻塞 18 ms。 */
            if (s_sbc_lock != NULL) xSemaphoreTake(s_sbc_lock, portMAX_DELAY);
            if (!atomic_load(&s_sbc_active) || !check_is_streaming())
            {
                if (s_sbc_lock != NULL) xSemaphoreGive(s_sbc_lock);
                break;
            }

            uint8_t slot_idx;
            if (!audio_slot_pop(&slot_idx))
            {
                if (s_sbc_lock != NULL) xSemaphoreGive(s_sbc_lock);
                if (frames == 0U) break;
                if ((btstack_run_loop_get_time_ms() - batch_start) >= 18U) break;
                (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(2));
                continue;
            }

            btstack_sbc_encoder_process_data(audio_slot_data(slot_idx));
            const uint16_t frame_size = btstack_sbc_encoder_sbc_buffer_length();
            if (frame_size == 0U ||
                (int)bytes + (int)frame_size > payload_limit)
            {
                audio_slot_release(slot_idx);
                if (s_sbc_lock != NULL) xSemaphoreGive(s_sbc_lock);
                break;
            }
            s_sbc_frame_len = frame_size;
            memcpy(&pkt[1U + bytes], btstack_sbc_encoder_sbc_buffer(), frame_size);
            bytes = (uint16_t)(bytes + frame_size);
            ++frames;
            audio_slot_release(slot_idx);
            if (s_sbc_lock != NULL) xSemaphoreGive(s_sbc_lock);
        }
        if (frames == 0U)
        {
            (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(5));
            continue;
        }
        pkt[0] = frames;
        /* 在 SBC 互斥锁内完成 PSRAM 包入队，避免 flush 重配并发写。 */
        if (s_sbc_lock != NULL) xSemaphoreTake(s_sbc_lock, portMAX_DELAY);
        if (atomic_load(&s_sbc_active) && check_is_streaming())
        {
            (void)sbc_pkt_push(pkt, (uint16_t)(bytes + SBC_PAYLOAD_HDR), frames);
        }
        if (s_sbc_lock != NULL) xSemaphoreGive(s_sbc_lock);
    }
}

static void sbc_stop_task(void)
{
    atomic_store(&s_sbc_active, false);
    /* 持锁删除：先 take 再 vTaskDelete，编码任务不可能在删除瞬间持有
       这个 mutex；否则下一次 stop 会永久阻塞在 portMAX_DELAY。 */
    if (s_sbc_lock != NULL)
    {
        xSemaphoreTake(s_sbc_lock, portMAX_DELAY);
    }
    TaskHandle_t task = NULL;
    portENTER_CRITICAL_SAFE(&s_sbc_wake_mux);
    task = s_sbc_task;
    s_sbc_task = NULL;
    portEXIT_CRITICAL_SAFE(&s_sbc_wake_mux);
    if (task != NULL)
    {
        ULOG_LITE("sbc_enc stack HWM: %u\n",
                  (unsigned)uxTaskGetStackHighWaterMark(task));
        vTaskDelete(task);
    }
    if (s_sbc_lock != NULL)
    {
        xSemaphoreGive(s_sbc_lock);
    }
    s_sbc_frame_len = 0U;
    s_sbc_send_retries = 0U;
    sbc_pkt_reset();
}

/* ---- send ---- */
static void sbc_stage_clear(void)
{
    media_tracker.codec_xfer_active   = 0U;
    media_tracker.codec_xfer_data     = NULL;
    media_tracker.codec_xfer_len      = 0U;
    media_tracker.codec_xfer_frames   = 0U;
    media_tracker.codec_storage_count = 0U;
    media_tracker.codec_num_frames    = 0U;
    media_tracker.codec_ready_to_send = 0U;
}

/* 流停止/重启：丢掉预编码包和暂存，避免旧音频跨过 SUSPEND 播放。 */
static void sbc_flush(void)
{
    if (s_sbc_lock != NULL) xSemaphoreTake(s_sbc_lock, portMAX_DELAY);
    sbc_pkt_reset();
    s_sbc_send_retries = 0U;
    if (s_sbc_lock != NULL) xSemaphoreGive(s_sbc_lock);
    sbc_stage_clear();
}

static void a2dp_demo_send_media_packet_sbc(void){
    const unsigned int num_audio_samples_per_sbc_buffer =
        btstack_sbc_encoder_num_audio_frames();

    if (s_sbc_active)
    {
        const uint8_t frames = (uint8_t)media_tracker.codec_xfer_frames;
        uint8_t *data = media_tracker.codec_xfer_active
                            ? media_tracker.codec_xfer_data
                            : media_tracker.codec_storage;
        const uint16_t len = media_tracker.codec_xfer_active
                                 ? media_tracker.codec_xfer_len
                                 : media_tracker.codec_storage_count;
        const uint8_t rc = a2dp_source_stream_send_media_payload_rtp(
            media_tracker.avdtp_cid, media_tracker.local_seid, 0,
            media_tracker.rtp_timestamp, data, len);
        if (rc != 0U)
        {
            a2dp_source_note_send(rc);
            if (++s_sbc_send_retries <= 20U)
            {
                /* ACL 忙：队列和 RTP 时间戳都保持不动，清掉暂存标记，
                   下一次发送泵会用同一个包重试。 */
                sbc_stage_clear();
                return;
            }
            /* 连续失败：这一包不要了，时间戳照常前进，避免永久卡死。 */
            s_sbc_send_retries = 0U;
            media_tracker.rtp_timestamp +=
                (uint32_t)frames * num_audio_samples_per_sbc_buffer;
            if (media_tracker.codec_xfer_active)
            {
                sbc_pkt_consume();
            }
            sbc_stage_clear();
            return;
        }
        s_sbc_send_retries = 0U;
        a2dp_source_note_send(0U);
        media_tracker.rtp_timestamp +=
            (uint32_t)frames * num_audio_samples_per_sbc_buffer;
        if (media_tracker.codec_xfer_active)
        {
            sbc_pkt_consume();
        }
        sbc_stage_clear();
        return;
    }

    int bytes_in_storage = media_tracker.codec_storage_count;
    uint8_t num_sbc_frames =
        (uint8_t)(bytes_in_storage / btstack_sbc_encoder_sbc_buffer_length());
    media_tracker.codec_storage[0] = num_sbc_frames;
    const uint8_t rc = a2dp_source_stream_send_media_payload_rtp(
        media_tracker.avdtp_cid, media_tracker.local_seid, 0,
        media_tracker.rtp_timestamp, media_tracker.codec_storage,
        bytes_in_storage + 1);
    if (rc != 0U)
    {
        a2dp_source_note_send(rc);
        if (++s_sbc_send_retries <= 20U)
        {
            /* 保留已编码的帧，时间戳不推进；下一次泵会追加后重试。 */
            media_tracker.codec_ready_to_send = 0;
            return;
        }
        s_sbc_send_retries = 0U;
    }
    else
    {
        s_sbc_send_retries = 0U;
        a2dp_source_note_send(0U);
    }
    media_tracker.rtp_timestamp +=
        (uint32_t)num_sbc_frames * num_audio_samples_per_sbc_buffer;
    media_tracker.codec_storage_count = 0;
    media_tracker.codec_ready_to_send = 0;
}

/* ---- fill ---- */
static int fill_sbc_audio_buffer(a2dp_media_sending_context_t * context){
    int total_num_bytes_read = 0;
    unsigned int num_audio_samples_per_sbc_buffer = btstack_sbc_encoder_num_audio_frames();

    if (s_sbc_active)
    {
        if (context->codec_ready_to_send != 0U) return 0;
        sbc_pkt_t *pkt = sbc_pkt_peek();
        if (pkt == NULL || pkt->len == 0U || pkt->len > SBC_PKT_MAX) return 0;
        context->codec_xfer_data   = pkt->data;
        context->codec_xfer_len    = pkt->len;
        context->codec_xfer_frames = pkt->frames;
        context->codec_xfer_active = 1U;
        context->codec_storage_count = pkt->len;
        context->codec_num_frames    = pkt->frames;
        return (int)pkt->frames * (int)num_audio_samples_per_sbc_buffer;
    }

    /* RESERVE THE HEADER BYTE. Frames are staged at codec_storage[1 + count]
       and the send ships count + 1 bytes (the A2DP SBC payload header carries
       the frame count), but this bound only checked the frames — so whenever
       the frame size divides max_media_payload_size exactly the packet came
       out ONE byte over the L2CAP MTU and the send failed. 82 B frames hit it
       on 656: stereo / 8 subbands / 16 blocks / bitpool 35, an entirely
       ordinary negotiation. */
    while (context->samples_ready >= num_audio_samples_per_sbc_buffer &&
           (context->max_media_payload_size - SBC_PAYLOAD_HDR - context->codec_storage_count)
               >= btstack_sbc_encoder_sbc_buffer_length()){

        uint8_t slot_idx;
        if (!audio_slot_pop(&slot_idx)) break;

        btstack_sbc_encoder_process_data(audio_slot_data(slot_idx));

        uint16_t sbc_frame_size = btstack_sbc_encoder_sbc_buffer_length();
        uint8_t * sbc_frame = btstack_sbc_encoder_sbc_buffer();

        total_num_bytes_read += num_audio_samples_per_sbc_buffer;

        memcpy(&context->codec_storage[1 + context->codec_storage_count], sbc_frame, sbc_frame_size);
        context->codec_storage_count += sbc_frame_size;
        context->samples_ready -= num_audio_samples_per_sbc_buffer;

        audio_slot_release(slot_idx);
    }

    return total_num_bytes_read;
}

/* ---- capability dump ---- */
static void dump_sbc_capability(media_codec_information_sbc_t media_codec_sbc){
    PLOG("    - sampling_frequency: 0x%02x\n", media_codec_sbc.sampling_frequency_bitmap);
    PLOG("    - channel_mode: 0x%02x\n", media_codec_sbc.channel_mode_bitmap);
    PLOG("    - block_length: 0x%02x\n", media_codec_sbc.block_length_bitmap);
    PLOG("    - subbands: 0x%02x\n", media_codec_sbc.subbands_bitmap);
    PLOG("    - allocation_method: 0x%02x\n", media_codec_sbc.allocation_method_bitmap);
    PLOG("    - bitpool_value [%d, %d] \n", media_codec_sbc.min_bitpool_value, media_codec_sbc.max_bitpool_value);
}

/* ---- configuration dump ---- */
static void dump_sbc_configuration(avdtp_media_codec_configuration_sbc_t configuration){
    PLOG("Received media codec configuration:\n");
    PLOG("    - num_channels: %d\n", configuration.num_channels);
    PLOG("    - sampling_frequency: %d\n", configuration.sampling_frequency);
    PLOG("    - channel_mode: %d\n", configuration.channel_mode);
    PLOG("    - block_length: %d\n", configuration.block_length);
    PLOG("    - subbands: %d\n", configuration.subbands);
    PLOG("    - allocation_method: %d\n", configuration.allocation_method);
    PLOG("    - bitpool_value [%d, %d] \n", configuration.min_bitpool_value, configuration.max_bitpool_value);
}

/* capability event (AVDTP_SUBEVENT_SIGNALING_MEDIA_CODEC_SBC_CAPABILITY) */
void codec_sbc_on_capability(const uint8_t *packet){
    PLOG("CAPABILITY - MEDIA_CODEC: SBC, remote seid %u: \n",
         avdtp_subevent_signaling_media_codec_sbc_capability_get_remote_seid(packet));

    media_codec_information_sbc_t   sbc_capability;
    sbc_capability.sampling_frequency_bitmap = avdtp_subevent_signaling_media_codec_sbc_capability_get_sampling_frequency_bitmap(packet);
    sbc_capability.channel_mode_bitmap = avdtp_subevent_signaling_media_codec_sbc_capability_get_channel_mode_bitmap(packet);
    sbc_capability.block_length_bitmap = avdtp_subevent_signaling_media_codec_sbc_capability_get_block_length_bitmap(packet);
    sbc_capability.subbands_bitmap = avdtp_subevent_signaling_media_codec_sbc_capability_get_subbands_bitmap(packet);
    sbc_capability.allocation_method_bitmap = avdtp_subevent_signaling_media_codec_sbc_capability_get_allocation_method_bitmap(packet);
    sbc_capability.min_bitpool_value = avdtp_subevent_signaling_media_codec_sbc_capability_get_min_bitpool_value(packet);
    sbc_capability.max_bitpool_value = avdtp_subevent_signaling_media_codec_sbc_capability_get_max_bitpool_value(packet);
    dump_sbc_capability(sbc_capability);

}

/* configuration accepted (AVDTP_SUBEVENT_SIGNALING_MEDIA_CODEC_SBC_CONFIGURATION) */
void codec_sbc_on_configuration(const uint8_t *packet){
    ULOG_LITE("Set configuration and init encoder\n");
    avdtp_media_codec_configuration_sbc_t sbc_configuration;
    sbc_configuration.reconfigure = avdtp_subevent_signaling_media_codec_sbc_configuration_get_reconfigure(packet);
    sbc_configuration.num_channels = avdtp_subevent_signaling_media_codec_sbc_configuration_get_num_channels(packet);
    sbc_configuration.sampling_frequency = avdtp_subevent_signaling_media_codec_sbc_configuration_get_sampling_frequency(packet);
    sbc_configuration.block_length = avdtp_subevent_signaling_media_codec_sbc_configuration_get_block_length(packet);
    sbc_configuration.subbands = avdtp_subevent_signaling_media_codec_sbc_configuration_get_subbands(packet);
    sbc_configuration.min_bitpool_value = avdtp_subevent_signaling_media_codec_sbc_configuration_get_min_bitpool_value(packet);
    sbc_configuration.max_bitpool_value = avdtp_subevent_signaling_media_codec_sbc_configuration_get_max_bitpool_value(packet);
    
    avdtp_channel_mode_t channel_mode = (avdtp_channel_mode_t) avdtp_subevent_signaling_media_codec_sbc_configuration_get_channel_mode(packet);
    avdtp_sbc_allocation_method_t allocation_method = (avdtp_sbc_allocation_method_t) avdtp_subevent_signaling_media_codec_sbc_configuration_get_allocation_method(packet);
    
    // Map Bluetooth spec definition to SBC Encoder expected input
    sbc_configuration.allocation_method = (btstack_sbc_allocation_method_t)(((uint8_t) allocation_method) - 1);
    switch (channel_mode){
        case AVDTP_CHANNEL_MODE_JOINT_STEREO:
            sbc_configuration.channel_mode = SBC_CHANNEL_MODE_JOINT_STEREO;
            sbc_configuration.num_channels = 2;
            break;
        case AVDTP_CHANNEL_MODE_STEREO:
            sbc_configuration.channel_mode = SBC_CHANNEL_MODE_STEREO;
            sbc_configuration.num_channels = 2;
            break;
        case AVDTP_CHANNEL_MODE_DUAL_CHANNEL:
            sbc_configuration.channel_mode = SBC_CHANNEL_MODE_DUAL_CHANNEL;
            sbc_configuration.num_channels = 2;
            break;
        case AVDTP_CHANNEL_MODE_MONO:
            sbc_configuration.channel_mode = SBC_CHANNEL_MODE_MONO;
            sbc_configuration.num_channels = 1;
            break;
        default:
            btstack_assert(false);
            break;
    }
    dump_sbc_configuration(sbc_configuration);

    if (s_sbc_lock == NULL)
    {
        s_sbc_lock = xSemaphoreCreateMutex();
    }
    sbc_stop_task();

    configure_sample_rate(sbc_configuration.sampling_frequency);
    /* 16-bit 编码统一从主机收 48k/16：耳机只支持 44.1k 时由 USB 回调里的
       重采样器转换，不再请求主机切 alt/采样率。主机格式切换在 PipeWire
       上又慢又容易卡住，AirPods 的长时间无声就是这条路引起的。 */
    usb_audio_request_format(48000U, 16U);
    s_sbc_bitpool = (uint8_t)sbc_configuration.max_bitpool_value;
    btstack_sbc_encoder_init(&sbc_encoder_state, SBC_MODE_STANDARD,
        sbc_configuration.block_length, sbc_configuration.subbands, 
        sbc_configuration.allocation_method, sbc_configuration.sampling_frequency, 
        sbc_configuration.max_bitpool_value,
        sbc_configuration.channel_mode);

    audio_timer_interval = 10;

    if (!audio_slot_queue_configure_with_count(btstack_sbc_encoder_num_audio_frames(), AUDIO_SLOT_COUNT_SBC))
    {
        ULOG_ERR("SBC: slot arena allocation failed — aborting setup\n");
        return;
    }

    s_sbc_q = (sbc_pkt_t *)codec_pkt_pool_acquire(
        CODEC_PKT_OWNER_SBC, sizeof(sbc_pkt_t) * (size_t)SBC_PKT_QUEUE);
    if (s_sbc_q == NULL)
    {
        ULOG_ERR("SBC: packet pool busy — aborting setup\n");
        return;
    }
    sbc_pkt_reset();
    atomic_store(&s_sbc_active, true);
    TaskHandle_t task = NULL;
    if (xTaskCreatePinnedToCore(sbc_encoder_task, "sbc_enc", 8192, NULL, 6,
                                &task, 1) != pdPASS)
    {
        ULOG_ERR("SBC: encoder task create failed — synchronous fallback\n");
        atomic_store(&s_sbc_active, false);
        task = NULL;
        /* 同步 fallback 不经过包队列；归还共享池给后续 codec。 */
        codec_pkt_pool_release(CODEC_PKT_OWNER_SBC);
        s_sbc_q = NULL;
    }
    portENTER_CRITICAL_SAFE(&s_sbc_wake_mux);
    s_sbc_task = task;
    portEXIT_CRITICAL_SAFE(&s_sbc_wake_mux);

    cur_codec = CODEC_ID_SBC;

    avdtp_source_open_stream(media_tracker.avdtp_cid, media_tracker.local_seid, media_tracker.remote_seid);
}

/* ---- configure ---- */
static uint8_t sbc_configure(void){

    uint8_t  sbc_num = 0;
    for (int i = 0; i < num_remote_seps; i++){
        if ( remote_seps[i].sep.capabilities.media_codec.media_codec_type == AVDTP_CODEC_SBC){
    PLOG("found sbc!!! Remote Stream Endpoints ID is %d\n", i);
    selected_remote_sep_index = i;
    sbc_num = i;
    break;
        }
    }

    // // - SBC (create only once)
    if (stream_endpoint_sbc == NULL) {
        stream_endpoint_sbc = a2dp_source_create_stream_endpoint(AVDTP_AUDIO, AVDTP_CODEC_SBC, (uint8_t *) media_sbc_codec_capabilities, sizeof(media_sbc_codec_capabilities), (uint8_t*) local_stream_endpoint_sbc_media_codec_configuration, sizeof(local_stream_endpoint_sbc_media_codec_configuration));
        if (stream_endpoint_sbc == NULL) {
            ULOG_ERR("SBC: stream endpoint pool exhausted\n");
            return ERROR_CODE_MEMORY_CAPACITY_EXCEEDED;
        }
        btstack_assert(stream_endpoint_sbc != NULL);
        stream_endpoint_sbc->media_codec_configuration_info = local_stream_endpoint_sbc_media_codec_configuration;
        stream_endpoint_sbc->media_codec_configuration_len  = sizeof(local_stream_endpoint_sbc_media_codec_configuration);
    }
    avdtp_source_register_delay_reporting_category(avdtp_local_seid(stream_endpoint_sbc));
    {
        /* SBC 优先 48k；耳机只支持 44.1k 时回退 44.1k。主机始终按
           48k/16 输入，耳机需要 44.1k 时由 USB 回调里的重采样器转换。 */
        const uint8_t sink_freq = avdtp_subevent_signaling_media_codec_sbc_capability_get_sampling_frequency_bitmap(
            remote_seps[sbc_num].media_codec_event);
        const uint32_t preferred = (sink_freq & 0x10U) ? 48000U :
                                   ((sink_freq & 0x20U) ? 44100U : 48000U);
        avdtp_set_preferred_sampling_frequency(stream_endpoint_sbc, preferred);
    }
    /* JOINT stereo, not plain stereo: at the same bitpool it codes the
       correlated part of the image once (M/S per subband) instead of twice,
       so it is strictly better on normal music — and it is what Android,
       macOS and iOS all pick. Plain STEREO also made the 82-byte frame size
       reachable, which is exactly the size that overflowed the payload. */
    avdtp_set_preferred_channel_mode(stream_endpoint_sbc, AVDTP_SBC_JOINT_STEREO);

    // set up local stream_endpoint; need change
    sc.local_stream_endpoint = stream_endpoint_sbc;

    // store local seid
    media_tracker.local_seid  = avdtp_local_seid(sc.local_stream_endpoint);
    media_tracker.remote_seid = remote_seps[sbc_num].sep.seid;


    // choose SBC config params
    const uint8_t * packet = remote_seps[sbc_num].media_codec_event;

    // choose SBC config params
    avdtp_configuration_sbc_t configuration;
    configuration.sampling_frequency = avdtp_choose_sbc_sampling_frequency(sc.local_stream_endpoint, avdtp_subevent_signaling_media_codec_sbc_capability_get_sampling_frequency_bitmap(packet));
    configuration.channel_mode       = avdtp_choose_sbc_channel_mode(sc.local_stream_endpoint, avdtp_subevent_signaling_media_codec_sbc_capability_get_channel_mode_bitmap(packet));
    configuration.block_length       = avdtp_choose_sbc_block_length(sc.local_stream_endpoint, avdtp_subevent_signaling_media_codec_sbc_capability_get_block_length_bitmap(packet));
    configuration.subbands           = avdtp_choose_sbc_subbands(sc.local_stream_endpoint, avdtp_subevent_signaling_media_codec_sbc_capability_get_subbands_bitmap(packet));
    configuration.allocation_method  = avdtp_choose_sbc_allocation_method(sc.local_stream_endpoint, avdtp_subevent_signaling_media_codec_sbc_capability_get_allocation_method_bitmap(packet));
    configuration.max_bitpool_value  = avdtp_choose_sbc_max_bitpool_value(sc.local_stream_endpoint, avdtp_subevent_signaling_media_codec_sbc_capability_get_max_bitpool_value(packet));
    configuration.min_bitpool_value  = avdtp_choose_sbc_min_bitpool_value(sc.local_stream_endpoint, avdtp_subevent_signaling_media_codec_sbc_capability_get_min_bitpool_value(packet));

    // setup SBC configuration
    avdtp_config_sbc_store(media_codec_config_data, &configuration);
    media_codec_config_len = 4;

    avdtp_capabilities_t new_configuration;
    new_configuration.media_codec.media_type = AVDTP_AUDIO;
    new_configuration.media_codec.media_codec_type = remote_seps[selected_remote_sep_index].sep.capabilities.media_codec.media_codec_type ;
    new_configuration.media_codec.media_codec_information_len = media_codec_config_len;
    new_configuration.media_codec.media_codec_information = media_codec_config_data;
    int status = avdtp_source_set_configuration(media_tracker.avdtp_cid, media_tracker.local_seid, media_tracker.remote_seid, 1 << AVDTP_MEDIA_CODEC, new_configuration);
    return status;
}

/* ---- ops ---------------------------------------------------------------- */

static bool sbc_available(void){
    /* SBC is the mandatory baseline: usable iff the scan found an SBC SEP */
    for (int i = 0; i < num_remote_seps; i++)
        if (remote_seps[i].sep.capabilities.media_codec.media_codec_type == AVDTP_CODEC_SBC)
            return true;
    return false;
}

static void sbc_release(void){
    /* BTstack's SBC encoder is static state — nothing to free. */
    sbc_stop_task();
    codec_pkt_pool_release(CODEC_PKT_OWNER_SBC);
    s_sbc_q = NULL;
}

int codec_sbc_bitpool(void)
{
    return s_sbc_bitpool;
}

/* 媒体 L2CAP 建立后真实 MTU 才可知。此前编码任务可能已按默认值
   （1000 / 656）预编码了几包；MTU 更小时这些包发不出去，会卡住
   发送队列。这里丢掉预编码包，让任务按真实 payload 重新打包。 */
void codec_sbc_on_media_open(void)
{
    /* 等正在 gather/编码的一批结束，再清空队列；否则它可能在 reset
       之后用旧的 payload 预算推入一个过大的包。 */
    if (s_sbc_lock != NULL)
    {
        xSemaphoreTake(s_sbc_lock, portMAX_DELAY);
    }
    sbc_pkt_reset();
    media_tracker.codec_xfer_active   = 0U;
    media_tracker.codec_xfer_data     = NULL;
    media_tracker.codec_xfer_len      = 0U;
    media_tracker.codec_xfer_frames   = 0U;
    media_tracker.codec_storage_count = 0U;
    media_tracker.codec_num_frames    = 0U;
    media_tracker.codec_ready_to_send = 0U;
    if (s_sbc_lock != NULL)
    {
        xSemaphoreGive(s_sbc_lock);
    }
}

const codec_ops_t codec_sbc_ops = {
    .id        = CODEC_ID_SBC,
    .name      = "SBC",
    .available = sbc_available,
    .configure = sbc_configure,
    .release   = sbc_release,
    .fill      = fill_sbc_audio_buffer,
    .send      = a2dp_demo_send_media_packet_sbc,
    .flush     = sbc_flush,
};
