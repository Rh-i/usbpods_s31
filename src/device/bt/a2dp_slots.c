#include "btstack_avdtp_source.h"
#include "a2dp_engine.h"
#include "service/system/pico_compat.h"
#include "service/system/audio_trace.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include <stdint.h>
#include <string.h>
#include "esp_timer.h"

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
static portMUX_TYPE s_slot_mux = portMUX_INITIALIZER_UNLOCKED;
static int               s_fill_idx = -1;
static uint16_t          s_fill_off;            /* byte offset in slot */
static volatile bool     s_pool_frozen;
static volatile uint32_t s_push_drops;

static void trace_drop_since(uint32_t before, uint8_t slot_count)
{
    const uint32_t now = s_push_drops;
    if (now == before)
    {
        return;
    }
    static volatile uint32_t last_trace_ms;
    const uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000LL);
    if (now_ms - last_trace_ms < 200U)
    {
        return;
    }
    last_trace_ms = now_ms;
    audio_trace_add(AUDIO_TRACE_SLOT_DROP, slot_count, now - before, 0U);
}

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

    portENTER_CRITICAL(&s_slot_mux);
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
    portEXIT_CRITICAL(&s_slot_mux);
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
    audio_slot_queue_configure_with_count(128U, 16U);
}

/* 取一个 slot；没有空闲时丢掉最旧的 ready slot，保留最新音频。
   必须在 s_slot_mux 临界区内调用。0xFF = 没有可用 slot。 */
static uint8_t slot_acquire(void)
{
    uint8_t idx;
    if (queue_try_remove(&s_free_q, &idx))
    {
        return idx;
    }
    if (queue_try_remove(&s_ready_q, &idx))
    {
        s_push_drops += s_slot_samples;
        return idx;
    }
    return 0xFFU;
}

static void slot_commit(uint8_t idx)
{
    if (!queue_try_add(&s_ready_q, &idx))
    {
        /* 理论上 slot_acquire 已保证 ready 不满；保底归还并计入丢样。 */
        (void)queue_try_add(&s_free_q, &idx);
        s_push_drops += s_slot_samples;
    }
}

__attribute__((weak)) void a2dp_slot_committed_hook(void) {}

void audio_slot_push_samples(const int16_t *src, uint16_t stereo_pair_count)
{
    bool committed = false;
    const uint32_t drop_before = s_push_drops;
    portENTER_CRITICAL_ISR(&s_slot_mux);
    if (src == NULL || s_pool_frozen || s_slot_count == 0U || s_slot_bytes != 2U)
    {
        s_push_drops += stereo_pair_count;
        portEXIT_CRITICAL_ISR(&s_slot_mux);
        return;
    }
    const uint16_t frame_bytes = 4U;
    uint16_t i = 0U;
    while (i < stereo_pair_count)
    {
        if (s_fill_idx < 0)
        {
            const uint8_t idx = slot_acquire();
            if (idx == 0xFFU)
            {
                s_push_drops += (uint16_t)(stereo_pair_count - i);
                portEXIT_CRITICAL_ISR(&s_slot_mux);
                trace_drop_since(drop_before, s_slot_count);
                if (committed) a2dp_slot_committed_hook();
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
            committed = true;
            s_fill_idx = -1;
            s_fill_off = 0U;
        }
    }
    portEXIT_CRITICAL_ISR(&s_slot_mux);
    trace_drop_since(drop_before, s_slot_count);
    if (committed) a2dp_slot_committed_hook();
}

void audio_slot_push_samples_s24(const uint8_t *src, uint16_t stereo_pair_count)
{
    /* 16-bit codec（SBC/AAC/AAC-ELD）遇到主机仍以 24-bit alt 发送时，
       截掉低 8 位后按 S16 入队。主机格式切换失败时至少不会完全无声；
       不做重采样，也不改变 24-bit codec 的 slot 布局。 */
    if (s_slot_bytes == 2U)
    {
        int16_t tmp[64U * 2U];
        uint16_t i = 0U;
        while (i < stereo_pair_count)
        {
            const uint16_t n = (uint16_t)((stereo_pair_count - i < 64U)
                                              ? (stereo_pair_count - i) : 64U);
            for (uint16_t k = 0U; k < n; ++k)
            {
                const uint8_t *p = &src[6U * (i + k)];
                tmp[2U * k]     = (int16_t)((uint16_t)p[1] | ((uint16_t)p[2] << 8));
                tmp[2U * k + 1] = (int16_t)((uint16_t)p[4] | ((uint16_t)p[5] << 8));
            }
            audio_slot_push_samples(tmp, n);
            i = (uint16_t)(i + n);
        }
        return;
    }

    bool committed = false;
    const uint32_t drop_before = s_push_drops;
    portENTER_CRITICAL_ISR(&s_slot_mux);
    if (src == NULL || s_pool_frozen || s_slot_count == 0U || s_slot_bytes != 3U)
    {
        s_push_drops += stereo_pair_count;
        portEXIT_CRITICAL_ISR(&s_slot_mux);
        trace_drop_since(drop_before, s_slot_count);
        return;
    }
    const uint16_t frame_bytes = 6U;
    uint16_t i = 0U;
    while (i < stereo_pair_count)
    {
        if (s_fill_idx < 0)
        {
            const uint8_t idx = slot_acquire();
            if (idx == 0xFFU)
            {
                s_push_drops += (uint16_t)(stereo_pair_count - i);
                portEXIT_CRITICAL_ISR(&s_slot_mux);
                trace_drop_since(drop_before, s_slot_count);
                if (committed) a2dp_slot_committed_hook();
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
            committed = true;
            s_fill_idx = -1;
            s_fill_off = 0U;
        }
    }
    portEXIT_CRITICAL_ISR(&s_slot_mux);
    trace_drop_since(drop_before, s_slot_count);
    if (committed) a2dp_slot_committed_hook();
}


void audio_slot_request_flush(bool live)
{
    (void)live;
    portENTER_CRITICAL(&s_slot_mux);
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
    portEXIT_CRITICAL(&s_slot_mux);
}

void audio_slot_live_close_grace(void)
{
}

void audio_slot_grace_cancel(void)
{
}


uint32_t a2dp_source_push_drops(void)
{
    return s_push_drops;
}
