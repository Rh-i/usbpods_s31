/*
 * codec_aac.c — MPEG AAC-LC (LATM/MCP1) A2DP source codec.
 *
 * Shares the FDK encoder handle with AAC-ELD (codec_fdk.h): only one of the
 * two is ever configured at a time, and each open closes a previous instance
 * first (a leaked ~100 KB FDK instance kills the heap — error 33).
 */

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_timer.h"

#include "aacenc_lib.h"

#include "codec.h"
#include "codec_fdk.h"
#include "codec_pkt_pool.h"
#include "codec_wake.h"
#include "btstack_run_loop.h"
#include "../a2dp_engine.h"
#include "../btstack_avdtp_source.h"
#include "device/usb/uac2.h"
#include "service/log/usbpods_log.h"
#include "service/settings/settings.h"
#include "service/settings/pair_slots.h"


static avdtp_stream_endpoint_t *stream_endpoint_aac;

/* ---- caps template + type ---- */
static uint8_t media_aac_codec_capabilities[] = {
        0xF0,
        0xFF,
        0xFC,
        0x80,
        0,
        0
};

typedef struct {
    int reconfigure;
    int sampling_frequency_bitmap;
    int object_type_bitmap;
    int bit_rate;
    int channels_bitmap;
    int vbr;
} avdtp_media_codec_capabilities_aac_t;

/* ---- local config buffer ---- */
static uint8_t local_stream_endpoint_aac_media_codec_configuration[6];

/* ---- bitrate state ----
   There is no tuning constant here any more: the ceiling is PACKET GEOMETRY.
   One AAC-LC access unit is 1024 samples and we ship exactly one per RTP
   payload, so the most a link can carry is
       payload_bytes * 8 * sample_rate / 1024.
   For the classic 656 B payload (the 672 B L2CAP MTU nearly every sink
   negotiates) that is 234 kbps at 48 k and 215 kbps at 44.1 k — which is why
   220 kbps tested as "the most stable rate for most headsets": frames above
   it simply did not fit in a packet. Now we follow whatever the headset
   advertises, bounded only by what its ACTUAL negotiated MTU can carry, so a
   sink with a bigger MTU gets the higher rate it asked for. */
#define AAC_DEFAULT_BIT_RATE 192000   /* used when the sink states no limit */
#define AAC_LATM_HDR_RESERVE 16       /* StreamMuxConfig rides inside every frame
                                         (HEADER_PERIOD 1) on top of the coded
                                         bits; ~8-12 B for LC stereo, 16 keeps a
                                         little slack. The RTP header is already
                                         excluded by avdtp_max_media_payload_size. */
static int aac_bit_rate = AAC_DEFAULT_BIT_RATE;

/* negotiated media payload, or the conservative classic value when the media
   channel is not open yet (encoder init runs before OPEN) */
static int aac_payload_budget(void){
    int m = avdtp_max_media_payload_size(media_tracker.avdtp_cid, media_tracker.local_seid);
    if (m < 160 || m > 1024) m = 656;
    return m;
}
static int aac_bitrate_ceiling(uint32_t sample_rate){
    int payload = aac_payload_budget() - AAC_LATM_HDR_RESERVE;
    if (payload < 128) payload = 128;
    if (sample_rate == 0) sample_rate = 48000;
    return (int)(((uint64_t) payload * 8u * sample_rate) / 1024u);
}
/* Object types the SINK advertised (A2DP bitmap: 0x80 MPEG-2 AAC LC,
   0x40 MPEG-4 AAC LC, 0x20 LTP, 0x10 scalable). Kept from the capability
   scan because SET_CONFIGURATION must name one the sink actually supports —
   a hardcoded 0x80 is rejected by sinks that only offer MPEG-4 LC (HW: a
   headset advertising object type 64 fell back to SBC). */
static uint8_t aac_object_type_bitmap;
static uint16_t aac_sink_freq_bitmap;
static uint8_t  aac_sink_ch_bitmap;
static uint8_t  aac_sink_vbr;   /* sink's VBR capability (we send CBR anyway) */

/* ---- CPU1 AAC-LC encoder task + packet queue ------------------------- */
#define AAC_PKT_QUEUE 8
#define AAC_PKT_MAX   1200
#define AAC_SEND_RETRY_MAX 20U
typedef struct
{
    uint16_t len;
    uint8_t  frames;
    uint8_t  data[AAC_PKT_MAX];
} aac_pkt_t;

static aac_pkt_t        *s_aac_q;
static volatile uint8_t  s_aac_head;
static volatile uint8_t  s_aac_tail;
static volatile uint8_t  s_aac_count;
static portMUX_TYPE      s_aac_mux = portMUX_INITIALIZER_UNLOCKED;
static TaskHandle_t      s_aac_task;
static portMUX_TYPE      s_aac_wake_mux = portMUX_INITIALIZER_UNLOCKED;
static _Atomic bool      s_aac_active;
/* 发送背压：ACL 忙时保留当前包，2 ms 后由 fill 重新请求 can-send-now。 */
static volatile bool     s_aac_send_retry_pending;
static volatile int64_t  s_aac_send_retry_at_us;
static volatile uint8_t  s_aac_send_retries;

static void aac_pkt_reset(void)
{
    taskENTER_CRITICAL(&s_aac_mux);
    s_aac_head = s_aac_tail = s_aac_count = 0U;
    taskEXIT_CRITICAL(&s_aac_mux);
}

static aac_pkt_t *aac_pkt_peek(void)
{
    aac_pkt_t *pkt = NULL;
    taskENTER_CRITICAL(&s_aac_mux);
    if (s_aac_q != NULL && s_aac_count > 0U)
    {
        pkt = &s_aac_q[s_aac_tail];
    }
    taskEXIT_CRITICAL(&s_aac_mux);
    return pkt;
}

static void aac_pkt_consume(void)
{
    taskENTER_CRITICAL(&s_aac_mux);
    if (s_aac_count > 0U)
    {
        s_aac_tail = (uint8_t)((s_aac_tail + 1U) % AAC_PKT_QUEUE);
        --s_aac_count;
    }
    taskEXIT_CRITICAL(&s_aac_mux);
    codec_aac_wake();
}

void codec_aac_wake(void)
{
    codec_wake_task(&s_aac_wake_mux, &s_aac_task);
}

/* 单生产者（AAC 编码任务）/单消费者（BTstack fill）环形队列。
   payload 在 PSRAM 中，拷贝移到自旋锁外；调用方持有 codec_fdk_lock，
   因此 flush/重配不会在写 payload 期间重置队列。自旋锁只用于发布
   head/count，保证与 console/其他核读取一致。 */
static bool aac_pkt_push(const uint8_t *data, uint16_t len, uint8_t frames)
{
    if (data == NULL || len == 0U || len > AAC_PKT_MAX ||
        s_aac_q == NULL || s_aac_count >= AAC_PKT_QUEUE)
    {
        return false;
    }
    const uint8_t head = s_aac_head;
    aac_pkt_t *pkt = &s_aac_q[head];
    pkt->len = len;
    pkt->frames = frames;
    memcpy(pkt->data, data, len);
    __sync_synchronize();

    bool ok = false;
    taskENTER_CRITICAL(&s_aac_mux);
    if (s_aac_q != NULL && s_aac_count < AAC_PKT_QUEUE)
    {
        s_aac_head = (uint8_t)((head + 1U) % AAC_PKT_QUEUE);
        ++s_aac_count;
        ok = true;
    }
    taskEXIT_CRITICAL(&s_aac_mux);
    return ok;
}

static void aac_encoder_task(void *arg)
{
    (void)arg;
    uint8_t out[AAC_PKT_MAX];

    for (;;)
    {
        if (!atomic_load(&s_aac_active) || !check_is_streaming() ||
            s_aac_count >= AAC_PKT_QUEUE)
        {
            (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(5));
            continue;
        }

        /* 锁顺序：先取 FDK 锁，再 pop slot；任何退出路径都先归还 slot
           再释放锁，避免 stop_task 删除任务时留下 LEASED slot。 */
        codec_fdk_lock();
        if (!atomic_load(&s_aac_active) || handleAAC == NULL ||
            aacinf.inputChannels == 0)
        {
            codec_fdk_unlock();
            (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(2));
            continue;
        }
        uint8_t slot_idx;
        if (!audio_slot_pop(&slot_idx))
        {
            codec_fdk_unlock();
            (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(2));
            continue;
        }

        const unsigned samples = (aacinf.frameLength > 0)
                                     ? (unsigned)aacinf.frameLength
                                     : acc_num_simples;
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
        if (err != AACENC_OK || out_args.numOutBytes <= 0 ||
            out_args.numOutBytes > (int)sizeof(out))
        {
            codec_fdk_unlock();
            if (err != AACENC_OK)
            {
                ULOG_ERR("AAC encode error %d\n", (int)err);
            }
            continue;
        }
        /* 在 FDK 锁内完成 PSRAM 包入队；payload 拷贝不在 s_aac_mux 里。 */
        (void)aac_pkt_push(out, (uint16_t)out_args.numOutBytes, 1U);
        codec_fdk_unlock();
    }
}

static void aac_stop_task(void)
{
    atomic_store(&s_aac_active, false);
    /* 持锁删除任务：编码任务只有在拿到 FDK 锁后才检查 s_aac_active，
       这样不会把“正持有该互斥锁的任务”删掉导致锁永久丢失。 */
    unsigned hwm = 0U;
    codec_fdk_lock();
    TaskHandle_t task = NULL;
    portENTER_CRITICAL_SAFE(&s_aac_wake_mux);
    task = s_aac_task;
    s_aac_task = NULL;
    portEXIT_CRITICAL_SAFE(&s_aac_wake_mux);
    if (task != NULL)
    {
        hwm = (unsigned)uxTaskGetStackHighWaterMark(task);
        vTaskDelete(task);
    }
    codec_fdk_unlock();
    if (hwm != 0U)
    {
        ULOG_LITE("aac_enc stack HWM: %u\n", hwm);
    }
    s_aac_send_retry_pending = false;
    s_aac_send_retries = 0U;
    aac_pkt_reset();
}

/* 流停止/重启：丢掉预编码 AU，避免 SUSPEND 后播出旧音频。 */
static void aac_flush(void)
{
    /* 等编码任务离开 FDK 锁/完成当前入队，再重置共享包队列。 */
    codec_fdk_lock();
    aac_pkt_reset();
    codec_fdk_unlock();
    s_aac_send_retry_pending = false;
    s_aac_send_retries = 0U;
    media_tracker.codec_xfer_active   = 0U;
    media_tracker.codec_xfer_data     = NULL;
    media_tracker.codec_xfer_len      = 0U;
    media_tracker.codec_xfer_frames   = 0U;
    media_tracker.codec_storage_count = 0U;
    media_tracker.codec_num_frames    = 0U;
    media_tracker.codec_ready_to_send = 0U;
}

static int aac_fill(a2dp_media_sending_context_t *context)
{
    /* 上一次发送 ACL 忙：到重试时间后清 ready，让 pump 重新请求
       can-send-now；期间保留当前包和 codec_storage。 */
    if (s_aac_send_retry_pending)
    {
        if (esp_timer_get_time() >= s_aac_send_retry_at_us)
        {
            s_aac_send_retry_pending = false;
            context->codec_ready_to_send = 0U;
        }
        return 0;
    }
    if (atomic_load(&s_aac_active))
    {
        if (context->codec_ready_to_send != 0U) return 0;
        aac_pkt_t *pkt = aac_pkt_peek();
        if (pkt == NULL || pkt->len > AAC_PKT_MAX) return 0;
        context->codec_xfer_data   = pkt->data;
        context->codec_xfer_len    = pkt->len;
        context->codec_xfer_frames = pkt->frames;
        context->codec_xfer_active = 1U;
        context->codec_storage_count = pkt->len;
        context->codec_num_frames    = pkt->frames;
        return 0;
    }
    /* 任务创建失败时的旧同步路径 */
    return codec_fdk_fill(context);
}

static void aac_release(void)
{
    aac_stop_task();
    codec_fdk_release();
    codec_pkt_pool_release(CODEC_PKT_OWNER_AAC);
    s_aac_q = NULL;
}

/* ---- send ---- */
static void a2dp_demo_send_media_packet_aac(void) {
    /* 采样时钟：按本包实际包含的 AAC AU 数推进 RTP timestamp。
       一包可能有 1~N 个 AU；固定 +1024 会让时钟逐渐落后，
       AirPods 的 jitter buffer 几秒后就会静音。 */
    const uint16_t frames = (media_tracker.codec_xfer_active
                                 ? media_tracker.codec_xfer_frames
                                 : media_tracker.codec_num_frames);
    uint8_t *data = media_tracker.codec_xfer_active
                        ? media_tracker.codec_xfer_data
                        : &media_tracker.codec_storage[0];
    const uint16_t len = media_tracker.codec_xfer_active
                             ? media_tracker.codec_xfer_len
                             : media_tracker.codec_storage_count;

    const uint8_t rc = a2dp_source_stream_send_media_payload_rtp(
        media_tracker.avdtp_cid, media_tracker.local_seid, 0,
        media_tracker.rtp_timestamp, data, len);
    a2dp_source_note_send(rc);
    if (rc != 0U)
    {
        if (++s_aac_send_retries <= AAC_SEND_RETRY_MAX)
        {
            /* 保留包、时间戳和 ready，等待下一次 fill 重试。 */
            s_aac_send_retry_pending = true;
            s_aac_send_retry_at_us = esp_timer_get_time() + 2000;
            return;
        }
        s_aac_send_retries = 0U;
        s_aac_send_retry_pending = false;
    }
    else
    {
        s_aac_send_retries = 0U;
        s_aac_send_retry_pending = false;
    }

    media_tracker.rtp_timestamp += (uint32_t)frames * (uint32_t)rtp_samples_per_frame;

    if (media_tracker.codec_xfer_active)
    {
        aac_pkt_consume();
    }
    media_tracker.codec_xfer_active = 0U;
    media_tracker.codec_xfer_data = NULL;
    media_tracker.codec_xfer_len = 0U;
    media_tracker.codec_xfer_frames = 0U;
    media_tracker.codec_storage_count = 0;
    media_tracker.codec_ready_to_send = 0;
    media_tracker.codec_num_frames = 0;
}

/* ---- vbr helper ---- */
static int convert_aac_vbr(int vbr) {
    if (vbr)
        return 4;
    else
        return 0;
}

/* capability event parse (caching stays in the transport) */
void codec_aac_on_capability(const uint8_t *packet){
    uint8_t remote_seid = a2dp_subevent_signaling_media_codec_mpeg_aac_capability_get_remote_seid(packet);
    (void)remote_seid;
    PLOG("CAPABILITY - MEDIA_CODEC: MPEG AAC, remote seid %u: \n", remote_seid);

    avdtp_media_codec_capabilities_aac_t aac_capabilities;
    aac_capabilities.sampling_frequency_bitmap = a2dp_subevent_signaling_media_codec_mpeg_aac_capability_get_sampling_frequency_bitmap(packet);
    aac_capabilities.object_type_bitmap = a2dp_subevent_signaling_media_codec_mpeg_aac_capability_get_object_type_bitmap(packet);
    aac_capabilities.channels_bitmap = a2dp_subevent_signaling_media_codec_mpeg_aac_capability_get_channels_bitmap(packet);
    aac_capabilities.bit_rate = a2dp_subevent_signaling_media_codec_mpeg_aac_capability_get_bit_rate(packet);
    aac_capabilities.vbr = a2dp_subevent_signaling_media_codec_mpeg_aac_capability_get_vbr(packet);
    PLOG("A2DP Source: Received AAC capabilities! Sampling frequency bitmap: 0x%04x, object type %u, channel mode %u, bitrate %u, vbr: %u\n",
           aac_capabilities.sampling_frequency_bitmap, aac_capabilities.object_type_bitmap, aac_capabilities.channels_bitmap,
           aac_capabilities.bit_rate, aac_capabilities.vbr);
    /* The sink's bit_rate field is its MAXIMUM, and 0 means "unspecified" —
       NOT "zero bitrate". Echoing that 0 back in SET_CONFIGURATION gets the
       whole thing rejected (HW: a ROSE OpenFeel advertises bitrate 0 and
       answered "Rejected AVDTP_SI_SET_CONFIGURATION"). Keep our own default
       when the sink states no limit, and never ask for more than it allows. */
    aac_bit_rate = (aac_capabilities.bit_rate > 0) ? (int) aac_capabilities.bit_rate
                                                   : AAC_DEFAULT_BIT_RATE;
    aac_object_type_bitmap = (uint8_t) aac_capabilities.object_type_bitmap;
    aac_sink_freq_bitmap   = (uint16_t) aac_capabilities.sampling_frequency_bitmap;
    aac_sink_ch_bitmap     = (uint8_t) aac_capabilities.channels_bitmap;
    aac_sink_vbr           = (uint8_t) aac_capabilities.vbr;
}

/* configuration accepted -> encoder init */
void codec_aac_on_configuration(const uint8_t *packet){
    ULOG_LITE("Set configuration and init encoder\n");

    if(!finish_setup_aac){
        return;
    }
    avdtp_configuration_mpeg_aac_t aac_configuration;
    // avdtp_media_codec_configuration_aac_t aac_configuration;
    aac_configuration.sampling_frequency = a2dp_subevent_signaling_media_codec_mpeg_aac_configuration_get_sampling_frequency(
            packet);
    aac_configuration.object_type = a2dp_subevent_signaling_media_codec_mpeg_aac_configuration_get_object_type(
            packet);
    aac_configuration.channels = a2dp_subevent_signaling_media_codec_mpeg_aac_configuration_get_num_channels(
            packet);
    aac_configuration.bit_rate = a2dp_subevent_signaling_media_codec_mpeg_aac_configuration_get_bit_rate(
            packet);
    aac_configuration.vbr = a2dp_subevent_signaling_media_codec_mpeg_aac_configuration_get_vbr(packet);

    PLOG("A2DP Source: Received AAC configuration! Sampling frequency: %u, object type %u, channel mode %u, bitrate %lu, vbr: %u\n",
           (unsigned)aac_configuration.sampling_frequency, (unsigned)aac_configuration.object_type,
           (unsigned)aac_configuration.channels,
           (unsigned long)aac_configuration.bit_rate, (unsigned)aac_configuration.vbr);

           int vbr = convert_aac_vbr(aac_configuration.vbr);

           //aac_configuration.bit_rate = aac_bit_rate;

    aac_configuration.bit_rate = aac_bit_rate;
    {   int ceiling = aac_bitrate_ceiling(aac_configuration.sampling_frequency);
        if (aac_configuration.bit_rate > ceiling) {
            ULOG_LITE("AAC: sink asked %ld bps, but one AU must fit %d B of payload -> %d bps\n",
                   (long)aac_configuration.bit_rate, aac_payload_budget(), ceiling);
            aac_configuration.bit_rate = ceiling;
        }
    }


    //init encoder
    AACENC_ERROR err;
    aac_stop_task();
    codec_fdk_lock();
    // Close any previous encoder (ELD from an AirPods session, or a
    // reconnect) — aacEncOpen on a live handle allocates a SECOND
    // instance and leaks the first (~100 KB) until the heap dies
    // with AACENC_MEMORY_ERROR (33). The ELD path already does this.
    if (handleAAC != NULL) {
        aacEncClose(&handleAAC);
        handleAAC = NULL;
    }
    bool setup_ok = false;
    do {
        if ((err = aacEncOpen(&handleAAC, 0x01, aac_configuration.channels)) != AACENC_OK) {
            ULOG_LITE("Couldn't open AAC encoder: %d\n", err);
            break;
        }
        if ((err = aacEncoder_SetParam(handleAAC, AACENC_AOT, 2)) != AACENC_OK) {
            ULOG_LITE("Couldn't set audio object type: %d\n", err);
            break;
        }
        src_full_bitrate = aac_configuration.bit_rate;   /* ladder restore point */
        if ((err = aacEncoder_SetParam(handleAAC, AACENC_BITRATE, aac_configuration.bit_rate)) != AACENC_OK) {
            ULOG_LITE("Couldn't set bitrate: %d\n", err);
            break;
        }
        if ((err = aacEncoder_SetParam(handleAAC, AACENC_SAMPLERATE, aac_configuration.sampling_frequency)) !=
            AACENC_OK) {
            ULOG_LITE("Couldn't set sampling rate: %d\n", err);
            break;
        }
        if ((err = aacEncoder_SetParam(handleAAC, AACENC_CHANNELMODE, aac_configuration.channels)) != AACENC_OK) {
            ULOG_LITE("Couldn't set channel mode: %d\n", err);
            break;
        }
        if (aac_configuration.vbr) {
            if ((err = aacEncoder_SetParam(handleAAC, AACENC_BITRATEMODE, vbr)) != AACENC_OK) {
                ULOG_LITE("Couldn't set VBR bitrate mode %u: %d\n", aac_configuration.vbr, err);
                break;
            }
            src_vbr_mode = (uint8_t)vbr;    /* ladder restore point */
        } else {
            if ((err = aacEncoder_SetParam(handleAAC, AACENC_BITRATEMODE, 0)) != AACENC_OK) {
                ULOG_LITE("Couldn't set CBR bitrate mode: %d\n", err);
                break;
            }
            src_vbr_mode = 0;
        }
        /* FRAME-SIZE CEILING. AACENC_PEAK_BITRATE is what gives FDK a
           maxBitsPerFrame (aacenc_lib.cpp: the bit-reservoir switch uses
           userPeakBitrate for CBR *and* VBR, and in VBR it also steps the mode
           down when the peak is lower than the mode would need). Without it a
           peak AU is unbounded and can exceed max_media_payload_size (656 B),
           producing an oversized RTP payload that some sinks handle badly —
           the AAC-ELD path has always set this; AAC-LC never did. */
        if ((err = aacEncoder_SetParam(handleAAC, AACENC_PEAK_BITRATE,
                                       aac_configuration.bit_rate)) != AACENC_OK) {
            ULOG_LITE("Couldn't set AAC peak bitrate: %d\n", err);
            break;
        }
        if ((err = aacEncoder_SetParam(handleAAC, AACENC_AFTERBURNER, false)) != AACENC_OK) {
            ULOG_LITE("Couldn't enable afterburner: %d\n", err);
            break;
        }
        if ((err = aacEncoder_SetParam(handleAAC, AACENC_TRANSMUX, TT_MP4_LATM_MCP1)) != AACENC_OK) {
            ULOG_LITE("Couldn't enable LATM transport type: %d\n", err);
            break;
        }
        if ((err = aacEncoder_SetParam(handleAAC, AACENC_HEADER_PERIOD, 1)) != AACENC_OK) {
            ULOG_LITE("Couldn't set LATM header period: %d\n", err);
            break;
        }
        if ((err = aacEncoder_SetParam(handleAAC, AACENC_AUDIOMUXVER, 1)) != AACENC_OK) {
            ULOG_LITE("Couldn't set LATM version: %d\n", err);
            break;
        }
        if ((err = aacEncEncode(handleAAC, NULL, NULL, NULL, NULL)) != AACENC_OK) {
            ULOG_LITE("Couldn't initialize AAC encoder: %d\n", err);
            break;
        }
        if ((err = aacEncInfo(handleAAC, &aacinf)) != AACENC_OK) {
            ULOG_LITE("Couldn't get encoder info: %d\n", err);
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
    /* RTP 初始时间戳不要用 0：规范建议随机值，部分 sink 把 0 当作
       未初始化。这里用启动后的毫秒数做一个非零起点。 */
    media_tracker.rtp_timestamp = (btstack_run_loop_get_time_ms() | 1U);
    set_current_sample_rate(aac_configuration.sampling_frequency);
    /* 16-bit 编码统一从主机收 48k/16：AAC 只支持 44.1k 的耳机（AirPods）
       由重采样器在 USB 回调里转换，避免主机切 alt 造成长时间卡顿。 */
    usb_audio_request_format(48000U, 16U);
    /* AAC-LC 一帧是 1024 样本（不是 SBC 的 128）。slot 大小、每次
       aacEncEncode 的输入和 RTP timestamp 增量都必须用实际 frameLength，
       否则时间戳慢 8 倍，AirPods 会丢弃媒体包。 */
    acc_num_simples       = (uint16_t)aacinf.frameLength;
    rtp_samples_per_frame = aacinf.frameLength;
    ULOG_LITE("AAC setup complete: mode %s, %lu bps, peak cap %ld bps, max AU %u B\n",
           src_vbr_mode ? "VBR" : "CBR",
           (unsigned long) aacEncoder_GetParam(handleAAC, AACENC_BITRATE),
           (long)aac_configuration.bit_rate, (unsigned) aacinf.maxOutBufBytes);
    codec_fdk_unlock();

    audio_timer_interval = aac_audio_timer_interval;

    if (!audio_slot_queue_configure_with_count(acc_num_simples, AUDIO_SLOT_COUNT_AAC))
    {
        ULOG_ERR("AAC: slot arena allocation failed — aborting setup\n");
        codec_fdk_release();
        return;
    }

    s_aac_q = (aac_pkt_t *)codec_pkt_pool_acquire(
        CODEC_PKT_OWNER_AAC, sizeof(aac_pkt_t) * (size_t)AAC_PKT_QUEUE);
    if (s_aac_q == NULL)
    {
        ULOG_ERR("AAC: packet pool busy — aborting setup\n");
        codec_fdk_release();
        return;
    }
    aac_pkt_reset();
    atomic_store(&s_aac_active, true);
    /* 20 KiB 栈相对峰值用量（HWM 实测约 11.7 KiB）过大；与 AAC-ELD
       同为 16 KiB，保留足够 FDK 编码调用余量，同时减少内部 RAM 占用。 */
    TaskHandle_t task = NULL;
    if (xTaskCreatePinnedToCore(aac_encoder_task, "aac_enc", 16384, NULL, 6,
                                &task, 1) != pdPASS)
    {
        ULOG_ERR("AAC: encoder task create failed — synchronous fallback\n");
        atomic_store(&s_aac_active, false);
        task = NULL;
        /* 同步 fallback 不使用包队列；释放共享池，避免阻塞后续 codec。 */
        codec_pkt_pool_release(CODEC_PKT_OWNER_AAC);
        s_aac_q = NULL;
    }
    portENTER_CRITICAL_SAFE(&s_aac_wake_mux);
    s_aac_task = task;
    portEXIT_CRITICAL_SAFE(&s_aac_wake_mux);

    cur_codec = CODEC_ID_AAC;

    avdtp_source_open_stream(media_tracker.avdtp_cid, media_tracker.local_seid, media_tracker.remote_seid);

}

/* ---- configure ---- */
static uint8_t aac_configure(void){

    #ifdef HAVE_AAC_FDK
    // - AAC
    if (stream_endpoint_aac == NULL) {
        stream_endpoint_aac = a2dp_source_create_stream_endpoint(AVDTP_AUDIO, AVDTP_CODEC_MPEG_2_4_AAC, (uint8_t *) media_aac_codec_capabilities, sizeof(media_aac_codec_capabilities), (uint8_t*) local_stream_endpoint_aac_media_codec_configuration, sizeof(local_stream_endpoint_aac_media_codec_configuration));
        if (stream_endpoint_aac == NULL) {
            ULOG_ERR("AAC: stream endpoint pool exhausted\n");
            return ERROR_CODE_MEMORY_CAPACITY_EXCEEDED;
        }
        btstack_assert(stream_endpoint_aac != NULL);
        stream_endpoint_aac->media_codec_configuration_info = local_stream_endpoint_aac_media_codec_configuration;
        stream_endpoint_aac->media_codec_configuration_len  = sizeof(local_stream_endpoint_aac_media_codec_configuration);
        avdtp_source_register_delay_reporting_category(avdtp_local_seid(stream_endpoint_aac));
    }
    #endif

    uint8_t  aac_num = 0;
    for (int i = 0; i < num_remote_seps; i++){
        if ( remote_seps[i].sep.capabilities.media_codec.media_codec_type == AVDTP_CODEC_MPEG_2_4_AAC){
    PLOG("found aac!!! Remote Stream Endpoints ID is %d\n", i);
    selected_remote_sep_index = i;
    aac_num = i;
    break;
        }
    }

    // set up local stream_endpoint;
    sc.local_stream_endpoint = stream_endpoint_aac;

    // store local seid
    media_tracker.local_seid  = avdtp_local_seid(sc.local_stream_endpoint);
    media_tracker.remote_seid = remote_seps[aac_num].sep.seid;

    /* OBJECT TYPE — mind BTstack's shift. The capability event reports
       media_codec_information[0] >> 1, so the bitmap we hold is ALREADY
       shifted: bit 0x40 there means MPEG-2 AAC LC and 0x20 means MPEG-4 AAC
       LC (avdtp_util.c maps exactly those). Reading it as raw A2DP bits made
       us answer a sink advertising 0x40 ("MPEG-2 LC") with MPEG-4 LC, and a
       strict one refused with A2DP error 0xD7 NOT_SUPPORTED_OBJECT_TYPE
       (HW: ROSE OpenFeel; a lenient headset had accepted it and hidden the
       mistake). Pick the enum and let avdtp_config_mpeg_aac_store encode the
       byte — it already does 1 << (7 - (object_type - AVDTP_AAC_MPEG2_LC)).
       Only the LC flavours are usable: the encoder is plain AAC-LC. */
    avdtp_aac_object_type_t obj;
    if      (aac_object_type_bitmap & 0x40) obj = AVDTP_AAC_MPEG2_LC;
    else if (aac_object_type_bitmap & 0x20) obj = AVDTP_AAC_MPEG4_LC;
    else {
        ULOG_LITE("AAC: sink offers no LC object type (bitmap 0x%02x) — skipping AAC\n",
               aac_object_type_bitmap);
        return ERROR_CODE_UNSUPPORTED_FEATURE_OR_PARAMETER_VALUE;
    }

    // setup MPEG AAC configuration
    avdtp_configuration_mpeg_aac_t configuration;
    memset(&configuration, 0, sizeof(configuration));   /* drc etc: the struct
                                                           was uninitialised
                                                           stack, and drc rides
                                                           in config[0] bit 0 */
    configuration.object_type = obj;
    {
        /* AAC 优先 48k/16；耳机只支持 44.1k 时回退 44.1k。主机始终按
           48k/16 输入，耳机需要 44.1k 时由 USB 回调里的重采样器转换。 */
        if (aac_sink_freq_bitmap & 0x08U) {
            configuration.sampling_frequency = 48000;
        } else if (aac_sink_freq_bitmap & 0x10U) {
            configuration.sampling_frequency = 44100;
        } else {
            ULOG_LITE("AAC: sink offers neither 44.1k nor 48k (bitmap 0x%02x) — skipping AAC\n",
                   aac_sink_freq_bitmap);
            return ERROR_CODE_UNSUPPORTED_FEATURE_OR_PARAMETER_VALUE;
        }
    }
    configuration.channels = 2;

    /* belt and braces: aac_bit_rate is already sanitised at capability time,
       but SET_CONFIGURATION must never carry 0 (sinks reject it outright) */
    configuration.bit_rate = (aac_bit_rate > 0) ? aac_bit_rate : AAC_DEFAULT_BIT_RATE;
    {   int ceiling = aac_bitrate_ceiling(configuration.sampling_frequency);
        if (configuration.bit_rate > ceiling) configuration.bit_rate = ceiling;
    }


    /* CBR, like Android's A2DP AAC encoder (VBR is opt-in there and gated on
       the sink advertising it). Two reasons this matters here:
       - FDK DISCARDS AACENC_BITRATE in VBR mode and substitutes the VBR
         table value, so the bitrate we so carefully negotiate had no effect
         and we could exceed the maximum the sink declared;
       - VBR frame sizes are unbounded without a peak cap, and a peak AU can
         overflow the 656 B payload budget -> oversized RTP packet.
       Declaring vbr = 0 keeps the SET_CONFIGURATION honest about what we
       actually send. (The sink's own VBR capability is kept in
       aac_sink_vbr if VBR is ever offered as a user option.) */
    configuration.vbr = 0;

    avdtp_config_mpeg_aac_store(media_codec_config_data, &configuration);
    media_codec_config_len = 6;

    avdtp_capabilities_t new_configuration;
    new_configuration.media_codec.media_type = AVDTP_AUDIO;
    new_configuration.media_codec.media_codec_type =  2,    // Media Codec Type: A2DP_MEDIA_CT_AAC
    new_configuration.media_codec.media_codec_information_len = media_codec_config_len;
    new_configuration.media_codec.media_codec_information = media_codec_config_data;
    ULOG_LITE("AAC config bytes:");
    for (int ci = 0; ci < media_codec_config_len; ci++) ULOG_LITE(" %02x", media_codec_config_data[ci]);
    ULOG_LITE("  (sink caps: obj 0x%02x, freq 0x%04x, ch 0x%02x, br %d)\n",
           aac_object_type_bitmap, aac_sink_freq_bitmap, aac_sink_ch_bitmap, aac_bit_rate);
    int status = avdtp_source_set_configuration(media_tracker.avdtp_cid, media_tracker.local_seid, media_tracker.remote_seid, 1 << AVDTP_MEDIA_CODEC, new_configuration);
    ULOG_LITE("Set AAC Connection Result is %d\n", status);
    finish_setup_aac = true;

    return status;
}

/* On-air rate for the status line. Under VBR, FDK's GetParam(AACENC_BITRATE)
   can return garbage (HW: 35127 kbps on the ROSE at VBR/165k) — trust it only
   when plausible, else report the negotiated target from the sink caps. */
int codec_aac_live_kbps(void){
    codec_fdk_lock();
    int result = aac_bit_rate / 1000;
    if (handleAAC != NULL) {
        const uint32_t kb =
            (uint32_t)aacEncoder_GetParam(handleAAC, AACENC_BITRATE) / 1000u;
        if (kb >= 32U && kb <= 1000U) {
            result = (int)kb;
        }
    }
    codec_fdk_unlock();
    return result;
}

/* MTU IS ONLY KNOWN AFTER THE MEDIA CHANNEL OPENS.
   The encoder is configured from the SET_CONFIGURATION-accepted event, which
   fires BEFORE the media L2CAP channel exists — so avdtp_max_media_payload_size
   has nothing to report and the ceiling falls back to the conservative 656 B
   (HW: a link was clamped to 215 kbps even though the sink asked for 233 k).
   Once the media channel is up the real MTU is available, so re-apply the
   rate. Nothing has been encoded yet at this point, so FDK re-initialising on
   the next aacEncEncode is free. */
void codec_aac_on_media_open(void){
    if (cur_codec != CODEC_ID_AAC || handleAAC == NULL) return;
    /* FDK handle 与 CPU1 编码任务共享：GetParam/SetParam 以及包队列
       重置都必须和 aacEncEncode/入队互斥，避免改参数/清空时踩到在途帧。 */
    codec_fdk_lock();
    if (handleAAC == NULL) {
        codec_fdk_unlock();
        return;
    }
    /* MTU 现在才真正可知：丢掉按保守 payload 预编码的 AU，避免第一包
       过大导致发送失败；编码任务随后按新预算继续。 */
    aac_pkt_reset();
    s_aac_send_retry_pending = false;
    s_aac_send_retries = 0U;
    media_tracker.codec_xfer_active   = 0U;
    media_tracker.codec_xfer_data     = NULL;
    media_tracker.codec_xfer_len      = 0U;
    media_tracker.codec_xfer_frames   = 0U;
    media_tracker.codec_storage_count = 0U;
    media_tracker.codec_num_frames    = 0U;
    media_tracker.codec_ready_to_send = 0U;
    int ceiling = aac_bitrate_ceiling(get_current_sample_rate());
    int want    = (aac_bit_rate > 0) ? aac_bit_rate : AAC_DEFAULT_BIT_RATE;
    if (want > ceiling) want = ceiling;
    uint32_t now = aacEncoder_GetParam(handleAAC, AACENC_BITRATE);
    ULOG_LITE("AAC: media open — negotiated payload %d B, ceiling %d bps, sink wants %d bps\n",
           aac_payload_budget(), ceiling, aac_bit_rate);
    if ((uint32_t) want != now) {
        if (aacEncoder_SetParam(handleAAC, AACENC_BITRATE, want) == AACENC_OK &&
            aacEncoder_SetParam(handleAAC, AACENC_PEAK_BITRATE, want) == AACENC_OK) {
            src_full_bitrate = want;      /* AAC bitrate restore point */
            ULOG_LITE("AAC: media MTU known (%d B payload) -> %d bps\n",
                   aac_payload_budget(), want);
        }
    }
    codec_fdk_unlock();
}

/* ---- ops ---------------------------------------------------------------- */

static bool aac_available(void){
    for (int i = 0; i < num_remote_seps; i++)
        if (remote_seps[i].sep.capabilities.media_codec.media_codec_type == AVDTP_CODEC_MPEG_2_4_AAC)
            return true;
    return false;
}

const codec_ops_t codec_aac_ops = {
    .id        = CODEC_ID_AAC,
    .name      = "AAC",
    .available = aac_available,
    .configure = aac_configure,
    .release   = aac_release,            /* stop CPU1 task, then shared FDK handle */
    .fill      = aac_fill,               /* CPU1 task packet queue */
    .send      = a2dp_demo_send_media_packet_aac,
    .flush     = aac_flush,
};
