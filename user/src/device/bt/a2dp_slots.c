#include "btstack_avdtp_source.h"
#include "a2dp_engine.h"
#include "service/system/audio_trace.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include <stdatomic.h>
#include <stdint.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "a2dp_slots";

/* ==================== PCM slot 池 ==================== */

/* 上限 64 KiB：兼容 AAC-LC 16×1024×4B（64 KiB）与 LHDC 96k/24
   16×480×6B（46,080 B）等缓冲。实际缓冲按当前 codec 的 stride×slot 数
   从内部 heap 分配，AAC-ELD 仅需 11.5 KiB、SBC 8 KiB；ACL 断开后释放，
   USB ISR 访问的仍是内部 SRAM，拷贝路径与性能不变。 */
#define SLOT_ARENA_MAX_BYTES 65536U
#define SLOT_MAX_COUNT       64U     /* 最多 64 个 slot（LDAC 当前配置） */

static uint8_t          *s_slot_buf;
static uint32_t          s_slot_buf_cap;
static uint16_t          s_slot_samples = 128;  /* samples per channel */
static volatile uint8_t  s_slot_bytes = 2;      /* 2 = S16, 3 = S24 */
static volatile uint16_t s_slot_stride = 512;   /* bytes per slot */
static volatile uint8_t  s_slot_count;
static portMUX_TYPE      s_slot_mux = portMUX_INITIALIZER_UNLOCKED;

/* 所有 slot 状态都在 s_slot_mux 下维护。原先使用 pico queue，重配时会在
   临界区里 heap_caps_free/malloc 并重置 queue 自旋锁；与 console 的
   audio_slot_ready_count() 以及 USB ISR 形成竞态。现改为状态数组 +
   按需内部 RAM 缓冲：heap 分配/释放在临界区外完成，锁内只交换指针和
   重置状态，既无锁内堆操作，也能在空闲/低需求 codec 下省出内部 RAM。 */
enum {
    SLOT_FREE = 0,
    SLOT_FILLING,
    SLOT_READY,
    SLOT_LEASED,
};

static uint8_t           s_slot_state[SLOT_MAX_COUNT];
static uint8_t           s_free_list[SLOT_MAX_COUNT];
static uint8_t           s_free_count;
static uint8_t           s_ready_ring[SLOT_MAX_COUNT];
static uint8_t           s_ready_head;
static uint8_t           s_ready_count;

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
    static _Atomic uint32_t last_trace_ms;
    const uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000LL);
    const uint32_t prev_ms = atomic_load_explicit(&last_trace_ms, memory_order_relaxed);
    if (now_ms - prev_ms < 200U)
    {
        return;
    }
    atomic_store_explicit(&last_trace_ms, now_ms, memory_order_relaxed);
    audio_trace_add(AUDIO_TRACE_SLOT_DROP, slot_count, now - before, 0U);
}

void *audio_slot_data_bytes(uint8_t slot_idx)
{
    if (s_slot_buf == NULL || slot_idx >= s_slot_count)
    {
        return NULL;
    }
    return &s_slot_buf[(uint32_t)slot_idx * s_slot_stride];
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
    portENTER_CRITICAL_SAFE(&s_slot_mux);
    if (slot_idx < s_slot_count && s_slot_state[slot_idx] == SLOT_LEASED)
    {
        s_slot_state[slot_idx] = SLOT_FREE;
        if (s_free_count < s_slot_count)
        {
            s_free_list[s_free_count++] = slot_idx;
        }
    }
    portEXIT_CRITICAL_SAFE(&s_slot_mux);
}

uint8_t audio_slot_ready_count(void)
{
    uint8_t n;
    portENTER_CRITICAL_SAFE(&s_slot_mux);
    n = s_ready_count;
    portEXIT_CRITICAL_SAFE(&s_slot_mux);
    return n;
}

uint32_t audio_slot_arena_bytes(void)
{
    uint32_t cap;
    portENTER_CRITICAL_SAFE(&s_slot_mux);
    cap = s_slot_buf_cap;
    portEXIT_CRITICAL_SAFE(&s_slot_mux);
    return cap;
}

bool audio_slot_pop(uint8_t *slot_idx)
{
    if (slot_idx == NULL)
    {
        return false;
    }
    bool ok = false;
    portENTER_CRITICAL_SAFE(&s_slot_mux);
    if (s_ready_count > 0U)
    {
        const uint8_t idx = s_ready_ring[s_ready_head];
        s_ready_head = (uint8_t)((s_ready_head + 1U) % SLOT_MAX_COUNT);
        --s_ready_count;
        s_slot_state[idx] = SLOT_LEASED;
        *slot_idx = idx;
        ok = true;
    }
    portEXIT_CRITICAL_SAFE(&s_slot_mux);
    return ok;
}

bool audio_slot_queue_configure_bytes(uint16_t samples_per_slot, uint8_t slot_count,
                                      uint8_t bytes_per_sample)
{
    if (samples_per_slot == 0U || slot_count == 0U || bytes_per_sample == 0U)
    {
        return false;
    }

    const uint32_t stride = (uint32_t)samples_per_slot * 2U * bytes_per_sample;
    if (stride == 0U || stride > 0xFFFFU)
    {
        return false;
    }
    if (slot_count > SLOT_MAX_COUNT)
    {
        slot_count = SLOT_MAX_COUNT;
    }
    if ((uint32_t)stride * (uint32_t)slot_count > SLOT_ARENA_MAX_BYTES)
    {
        slot_count = (uint8_t)(SLOT_ARENA_MAX_BYTES / stride);
        if (slot_count == 0U)
        {
            return false;
        }
    }
    const uint32_t need = stride * (uint32_t)slot_count;

    /* 在锁外分配新缓冲；旧 codec 任务已停止，锁内只交换指针/重置状态，
       锁外释放旧缓冲，避免在 USB ISR 临界区内做 heap 操作。 */
    uint8_t *new_buf = NULL;
    uint8_t *old_buf = NULL;
    if (s_slot_buf == NULL || s_slot_buf_cap < need)
    {
        new_buf = (uint8_t *)heap_caps_malloc(
            need, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (new_buf == NULL)
        {
            ESP_LOGE(TAG, "slot arena alloc %lu failed", (unsigned long)need);
            portENTER_CRITICAL_SAFE(&s_slot_mux);
            s_pool_frozen = true;
            s_slot_count  = 0U;
            s_ready_head  = 0U;
            s_ready_count = 0U;
            s_free_count  = 0U;
            s_fill_idx    = -1;
            s_fill_off    = 0U;
            for (uint8_t i = 0U; i < SLOT_MAX_COUNT; ++i)
            {
                s_slot_state[i] = SLOT_FREE;
            }
            portEXIT_CRITICAL_SAFE(&s_slot_mux);
            return false;
        }
    }

    portENTER_CRITICAL_SAFE(&s_slot_mux);
    if (new_buf != NULL)
    {
        old_buf       = s_slot_buf;
        s_slot_buf    = new_buf;
        s_slot_buf_cap = need;
    }
    s_slot_samples = samples_per_slot;
    s_slot_bytes   = bytes_per_sample;
    s_slot_stride  = (uint16_t)stride;
    s_slot_count   = slot_count;
    s_fill_idx     = -1;
    s_fill_off     = 0U;
    s_pool_frozen  = false;
    s_ready_head   = 0U;
    s_ready_count  = 0U;
    s_free_count   = 0U;
    for (uint8_t i = 0U; i < slot_count; ++i)
    {
        s_slot_state[i] = SLOT_FREE;
        s_free_list[s_free_count++] = i;
    }
    for (uint8_t i = slot_count; i < SLOT_MAX_COUNT; ++i)
    {
        s_slot_state[i] = SLOT_FREE;
    }

    portEXIT_CRITICAL_SAFE(&s_slot_mux);

    /* media_tracker 不属于 slot 状态机，放到自旋锁外重置以缩短临界区。 */
    media_tracker.samples_ready       = 0U;
    media_tracker.codec_storage_count = 0U;
    media_tracker.codec_ready_to_send = 0U;
    media_tracker.codec_num_frames    = 0U;
    media_tracker.codec_xfer_active   = 0U;
    media_tracker.codec_xfer_data     = NULL;
    media_tracker.codec_xfer_len      = 0U;
    media_tracker.codec_xfer_frames   = 0U;

    if (old_buf != NULL)
    {
        heap_caps_free(old_buf);
    }
    return true;
}

void audio_slot_queue_release(void)
{
    uint8_t *old_buf = NULL;

    portENTER_CRITICAL_SAFE(&s_slot_mux);
    old_buf        = s_slot_buf;
    s_slot_buf     = NULL;
    s_slot_buf_cap = 0U;
    s_slot_count   = 0U;
    s_fill_idx     = -1;
    s_fill_off     = 0U;
    s_pool_frozen  = false;
    s_ready_head   = 0U;
    s_ready_count  = 0U;
    s_free_count   = 0U;
    for (uint8_t i = 0U; i < SLOT_MAX_COUNT; ++i)
    {
        s_slot_state[i] = SLOT_FREE;
    }
    portEXIT_CRITICAL_SAFE(&s_slot_mux);

    if (old_buf != NULL)
    {
        heap_caps_free(old_buf);
    }
}

bool audio_slot_queue_configure_with_count(uint16_t samples_per_slot, uint8_t slot_count)
{
    return audio_slot_queue_configure_bytes(samples_per_slot, slot_count, 2U);
}

void audio_slot_queue_configure(uint16_t samples_per_slot)
{
    audio_slot_queue_configure_with_count(samples_per_slot, s_slot_count ? s_slot_count : 16U);
}

void audio_slot_queue_init(void)
{
    /* 启动时不预分配 64 KiB 池；等第一个 codec 配置时按实际
       stride×slot 数申请（ACL 断开后释放）。 */
    portENTER_CRITICAL_SAFE(&s_slot_mux);
    s_slot_samples = 128U;
    s_slot_bytes   = 2U;
    s_slot_stride  = 512U;
    s_slot_count   = 0U;
    s_fill_idx     = -1;
    s_fill_off     = 0U;
    s_pool_frozen  = false;
    s_ready_head   = 0U;
    s_ready_count  = 0U;
    s_free_count   = 0U;
    for (uint8_t i = 0U; i < SLOT_MAX_COUNT; ++i)
    {
        s_slot_state[i] = SLOT_FREE;
    }
    portEXIT_CRITICAL_SAFE(&s_slot_mux);
}

/* 取一个 slot；没有空闲时丢掉最旧的 ready slot，保留最新音频。
   必须在 s_slot_mux 临界区内调用。0xFF = 没有可用 slot。 */
static uint8_t slot_acquire_locked(void)
{
    uint8_t idx;
    if (s_free_count == 0U && s_ready_count > 0U)
    {
        /* 队列已满（含编码任务租用中的 slot）：不能只丢 1 个旧 slot
           然后填回，这样队列会永久停在满载并在消费=生产时也每 slot
           丢一次。溢出时一次性 trim 到低水位，留出空位让消费端追上；
           丢的是最旧音频，听感为一次有界跳变而不是持续丢帧。 */
        uint8_t keep = (uint8_t)((s_slot_count * 3U) / 4U);
        if (keep >= s_slot_count)
        {
            keep = (s_slot_count > 2U) ? (uint8_t)(s_slot_count - 2U) : 1U;
        }
        while (s_ready_count > keep)
        {
            const uint8_t old = s_ready_ring[s_ready_head];
            s_ready_head = (uint8_t)((s_ready_head + 1U) % SLOT_MAX_COUNT);
            --s_ready_count;
            s_slot_state[old] = SLOT_FREE;
            if (s_free_count < s_slot_count)
            {
                s_free_list[s_free_count++] = old;
            }
            s_push_drops += s_slot_samples;
        }
        /* 极端情况（keep=0 或只有 leased/filling 占满）下兜底丢最旧。 */
        if (s_free_count == 0U && s_ready_count > 0U)
        {
            const uint8_t old = s_ready_ring[s_ready_head];
            s_ready_head = (uint8_t)((s_ready_head + 1U) % SLOT_MAX_COUNT);
            --s_ready_count;
            s_slot_state[old] = SLOT_FREE;
            s_free_list[s_free_count++] = old;
            s_push_drops += s_slot_samples;
        }
    }
    if (s_free_count > 0U)
    {
        idx = s_free_list[--s_free_count];
        s_slot_state[idx] = SLOT_FILLING;
        return idx;
    }
    return 0xFFU;
}

static void slot_commit_locked(uint8_t idx)
{
    if (s_ready_count < s_slot_count)
    {
        const uint8_t pos = (uint8_t)((s_ready_head + s_ready_count) % SLOT_MAX_COUNT);
        s_ready_ring[pos] = idx;
        ++s_ready_count;
        s_slot_state[idx] = SLOT_READY;
        return;
    }
    /* 理论上 slot_acquire 已保证 ready 不满；保底归还并计入丢样。 */
    s_slot_state[idx] = SLOT_FREE;
    if (s_free_count < s_slot_count)
    {
        s_free_list[s_free_count++] = idx;
    }
    s_push_drops += s_slot_samples;
}

/* 统一实现：在 s_slot_mux 内把 PCM 追加进当前 fill slot。
   返回本次是否至少提交了一个完整 slot。 */
static bool slot_push_locked(const uint8_t *src, uint16_t stereo_pair_count,
                             uint16_t frame_bytes, bool *hit_drop)
{
    bool committed = false;
    const uint32_t drops_before = s_push_drops;
    uint16_t i = 0U;
    while (i < stereo_pair_count)
    {
        if (s_fill_idx < 0)
        {
            const uint8_t idx = slot_acquire_locked();
            if (idx == 0xFFU)
            {
                s_push_drops += (uint16_t)(stereo_pair_count - i);
                *hit_drop = true;
                return committed;
            }
            s_fill_idx = (int)idx;
            s_fill_off = 0U;
        }

        const uint16_t room = (uint16_t)((s_slot_stride - s_fill_off) / frame_bytes);
        const uint16_t n = (uint16_t)((stereo_pair_count - i < room)
                                          ? (stereo_pair_count - i) : room);
        memcpy(audio_slot_data_bytes((uint8_t)s_fill_idx) + s_fill_off,
               &src[(size_t)i * frame_bytes], (size_t)n * frame_bytes);
        s_fill_off = (uint16_t)(s_fill_off + n * frame_bytes);
        i = (uint16_t)(i + n);

        if (s_fill_off >= s_slot_stride)
        {
            slot_commit_locked((uint8_t)s_fill_idx);
            committed = true;
            s_fill_idx = -1;
            s_fill_off = 0U;
        }
    }
    if (s_push_drops != drops_before)
    {
        *hit_drop = true;
    }
    return committed;
}

void audio_slot_push_samples_begin(const int16_t *src, uint16_t stereo_pair_count,
                                   audio_slot_push_result_t *result)
{
    if (result == NULL)
    {
        return;
    }
    result->committed = false;
    result->dropped = false;
    result->drop_before = s_push_drops;
    result->slot_count = s_slot_count;
    portENTER_CRITICAL_SAFE(&s_slot_mux);
    if (src == NULL || s_pool_frozen || s_slot_count == 0U || s_slot_bytes != 2U)
    {
        s_push_drops += stereo_pair_count;
        result->dropped = true;
        portEXIT_CRITICAL_SAFE(&s_slot_mux);
        return;
    }
    bool dropped = false;
    result->committed = slot_push_locked((const uint8_t *)src, stereo_pair_count, 4U, &dropped);
    result->dropped = dropped || (s_push_drops != result->drop_before);
    portEXIT_CRITICAL_SAFE(&s_slot_mux);
}

void audio_slot_push_samples_finish(const audio_slot_push_result_t *result)
{
    if (result == NULL)
    {
        return;
    }
    if (result->dropped)
    {
        trace_drop_since(result->drop_before, result->slot_count);
    }
    if (result->committed)
    {
        a2dp_slot_committed_hook();
    }
}

void audio_slot_push_samples(const int16_t *src, uint16_t stereo_pair_count)
{
    audio_slot_push_result_t result;
    audio_slot_push_samples_begin(src, stereo_pair_count, &result);
    audio_slot_push_samples_finish(&result);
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
    bool dropped = false;
    const uint32_t drop_before = s_push_drops;
    portENTER_CRITICAL_SAFE(&s_slot_mux);
    if (src == NULL || s_pool_frozen || s_slot_count == 0U || s_slot_bytes != 3U)
    {
        s_push_drops += stereo_pair_count;
        portEXIT_CRITICAL_SAFE(&s_slot_mux);
        trace_drop_since(drop_before, s_slot_count);
        return;
    }
    committed = slot_push_locked(src, stereo_pair_count, 6U, &dropped);
    portEXIT_CRITICAL_SAFE(&s_slot_mux);
    if (dropped)
    {
        trace_drop_since(drop_before, s_slot_count);
    }
    if (committed)
    {
        a2dp_slot_committed_hook();
    }
}

void audio_slot_request_flush(bool live)
{
    (void)live;
    portENTER_CRITICAL_SAFE(&s_slot_mux);
    s_pool_frozen = true;

    /* 保留编码任务已经 pop 走、正在处理中的 LEASED slot；其余 slot
       （free/部分填充/尚未消费的 ready）全部归还空闲池。把 LEASED slot
       也加回 free_list 会让 USB ISR/发送泵覆盖编码任务正在读的 PCM，
       并产生同一 slot 的重复所有权。 */
    uint8_t leased[SLOT_MAX_COUNT];
    for (uint8_t i = 0U; i < SLOT_MAX_COUNT; ++i)
    {
        leased[i] = (i < s_slot_count && s_slot_state[i] == SLOT_LEASED) ? 1U : 0U;
    }
    s_ready_head  = 0U;
    s_ready_count = 0U;
    s_free_count  = 0U;
    s_fill_idx    = -1;
    s_fill_off    = 0U;
    for (uint8_t i = 0U; i < s_slot_count; ++i)
    {
        if (leased[i] != 0U)
        {
            s_slot_state[i] = SLOT_LEASED;
        }
        else
        {
            s_slot_state[i] = SLOT_FREE;
            s_free_list[s_free_count++] = i;
        }
    }

    s_pool_frozen = false;
    portEXIT_CRITICAL_SAFE(&s_slot_mux);

    media_tracker.samples_ready       = 0U;
    media_tracker.codec_storage_count = 0U;
    media_tracker.codec_ready_to_send = 0U;
    media_tracker.codec_num_frames    = 0U;
    media_tracker.codec_xfer_active   = 0U;
    media_tracker.codec_xfer_data     = NULL;
    media_tracker.codec_xfer_len      = 0U;
    media_tracker.codec_xfer_frames   = 0U;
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
