/*
 * codec_lhdc.c — Savitech LHDC V5 (vendor 0x053A, codec 0x4C35) A2DP source.
 *
 * Encoder: the Rust lhdcv5 crate (user/third_party/lhdcv5, no_std port, staticlib)
 * behind its C wrapper lhdcv5BT_enc.c.  One encode call consumes exactly one
 * 5 ms frame (240 samples at 44.1/48 k, 480 samples at 96 k); the wrapper's internal
 * circular buffer flushes a complete multi-frame payload when enough frames
 * have accumulated.  We prepend the 2-byte LHDC media header
 * [frames<<2|latency][seq] and ship it as one RTP payload.
 *
 * Capability layout (11-byte media_codec_information, after NON_A2DP):
 *   [0..3] vendor 3A 05 00 00   [4..5] codec 35 4C
 *   [6] rates: 0x20=44.1k 0x10=48k 0x04=96k
 *   [7] bit fmt 0x04=16/0x02=24/0x01=32 | max-BR bits(0x30) | min-BR (0xC0)
 *   [8] version 0x01 = V1 | 0x10 = 5 ms frame
 *   [9] features (JAS/AR/META/LL/LLESS*) — none supported here
 *   [10] LLESS raw flag
 *
 * The pipeline rate is the negotiated LHDC rate. The firmware asks the host
 * to switch to that rate via EVT USBREQ; 24-bit slots require the host rate to
 * match and a mismatch triggers a link resync. LHDC has no resampler of its own.
 */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"

#include "lhdcv5BT.h"

#include "codec.h"
#include "codec_pkt_pool.h"
#include "../a2dp_engine.h"
#include "../btstack_avdtp_source.h"
#include "device/usb/uac2.h"
#include "service/log/usbpods_log.h"
#include "service/mode/bt_core_mode.h"
#include "service/settings/settings.h"
#include "service/settings/pair_slots.h"
#include "service/system/audio_trace.h"

#define LHDC_VENDOR_ID  0x0000053A
#define LHDC_CODEC_ID   0x4C35

#define LHDC_DEFAULT_FRAME_SAMPLES 240   /* 5 ms at 48/44.1 k */
#define LHDC_MAX_FRAME_SAMPLES     480   /* 5 ms at 96 k       */

/* payload prefix: [hdr][seq] — hdr = frame_count << 2 | latency(2 bits) */
#define LHDC_HDR_BYTES     2
#define LHDC_LATENCY_BITS  0x00       /* low-latency hint; buds only display it */

/* Wrapper packs frames up to this; keep below max_media_payload_size minus
   our 2-byte prefix.  900 kbps / 5 ms = 562 B, so high-rate streams use one
   frame per packet and still fit. */
#define LHDC_MTU_FOR_PACKING 656   /* 1000 kbps / 5 ms = 625 B + 2 B header */

static HANDLE_LHDC_BT handleLHDC;
static volatile int s_live_kbps;   /* encoder 当前码率缓存，读路径不取锁 */
static avdtp_stream_endpoint_t *stream_endpoint_lhdc;
static bool    have_lhdc;
static uint8_t remote_caps[11];       /* sink's capability bytes (see layout) */

/* Negotiated stream shape, filled by lhdc_configure() and confirmed by
   codec_lhdc_on_configuration(). */
static uint32_t lhdc_frame_samples = LHDC_DEFAULT_FRAME_SAMPLES;
static uint32_t lhdc_rate_hz       = 48000U;
static uint8_t  lhdc_slot_bytes    = 2U;   /* 2 = S16, 3 = S24 */

/* Supported LHDC V5 sample-rate profiles (max 96k/24). */
typedef struct {
    uint32_t hz;
    uint8_t  pref_code;      /* persisted pair_slots lhdc_hz code */
    uint8_t  cap_bit;        /* capability rate bit */
    uint16_t frame_samples;  /* 5 ms frame */
} lhdc_rate_desc_t;

static const lhdc_rate_desc_t s_lhdc_rates[] = {
    {44100U, 1U, 0x20U, 240U},
    {48000U, 2U, 0x10U, 240U},
    {96000U, 3U, 0x04U, 480U},
};
#define LHDC_RATE_COUNT (sizeof(s_lhdc_rates) / sizeof(s_lhdc_rates[0]))

static const lhdc_rate_desc_t *lhdc_rate_by_hz(uint32_t hz)
{
    for (size_t i = 0U; i < LHDC_RATE_COUNT; ++i)
    {
        if (s_lhdc_rates[i].hz == hz) return &s_lhdc_rates[i];
    }
    return NULL;
}

static const lhdc_rate_desc_t *lhdc_rate_by_code(uint8_t code)
{
    for (size_t i = 0U; i < LHDC_RATE_COUNT; ++i)
    {
        if (s_lhdc_rates[i].pref_code == code) return &s_lhdc_rates[i];
    }
    return NULL;
}

static uint8_t lhdc_normalize_hz_code(uint8_t code)
{
    if (code <= 3U) return code;
    if (code == 4U) return 3U; /* retired 192k setting -> 96k */
    return 0U;
}

static uint8_t lhdc_pref_hz_code(void)
{
    pair_slot_audio_t cfg;
    const uint8_t slot = pair_slots_cur();
    if (slot != 0U && pair_slots_audio_get(slot, &cfg))
    {
        return lhdc_normalize_hz_code(cfg.lhdc_hz);
    }
    return 0U;
}

static uint8_t lhdc_pref_bits_code(void)
{
    pair_slot_audio_t cfg;
    const uint8_t slot = pair_slots_cur();
    if (slot != 0U && pair_slots_audio_get(slot, &cfg)) return cfg.lhdc_bits;
    return 0U;
}

static uint32_t lhdc_hz_code_to_hz(uint8_t code)
{
    const lhdc_rate_desc_t *r = lhdc_rate_by_code(lhdc_normalize_hz_code(code));
    return (r != NULL) ? r->hz : 0U;
}

static uint8_t lhdc_bits_code_to_bits(uint8_t code)
{
    switch (code)
    {
        case 1: return 16U;
        case 2: return 24U;
        default: return 0U;
    }
}

static void lhdc_host_cap(uint32_t *rate, uint8_t *bits)
{
    /* 不做主机源流自适应：LHDC 上限 96k/24。 */
    *rate = 96000U;
    *bits = 24U;
}

static uint32_t lhdc_highest_rate_le(uint32_t cap)
{
    if (cap == 0U || cap >= 96000U) return 96000U;
    if (cap >= 48000U) return 48000U;
    if (cap >= 44100U) return 44100U;
    return 0U;
}

static uint8_t lhdc_highest_bits_le(uint8_t cap)
{
    return (cap >= 24U) ? 24U : 16U;
}

/* ---- 独立编码任务 + 已编码包队列 --------------------------------------
 * LHDC 编码不放在 BTstack 任务里：码率控制/FFT 会饿死 HCI，USB slot
 * 随之溢出。LHDC 编码任务统一放 CPU1（与 Controller/BTstack/其余编码器同核），
 * CPU0 只跑 USB/控制台/设置/状态灯；通过 IRAM 热路径与调度优化控制干扰。
 * BTstack 只从包队列取包发送。 */
/* 128 包约 640 ms 的发送侧余量（200 包/s 的 48k/96k 900/1000 流；
   PSRAM 包池，不占内部 SRAM）：吸收 START/AVRCP/包型切换、VHCI 同步
   发送和空口短时重传/调度抖动造成的 ACL 停顿，避免短时掉速立刻让
   PCM slot 池溢出，同时不引入过长的音频延迟。支持档位单包最大约
   658 B（LHDC 头 + 48k/96k 1000 的编码帧）；704 B 留了余量，但
   44.1k/1000 的 684 B 帧会超过 sink 的 656 B 媒体预算，已在 bitrate
   选择处降为 900 kbps。 */
#define LHDC_PKT_QUEUE  128
#define LHDC_PKT_DATA   704
#define LHDC_PKT_MAX    1200   /* encoder scratch / bench buffer */

typedef struct {
    uint16_t len;
    uint16_t frames;
    uint32_t ts;
    uint8_t  data[LHDC_PKT_DATA];
} lhdc_pkt_t;

static lhdc_pkt_t      *s_pktq;
static volatile uint16_t s_pkt_head;
static volatile uint16_t s_pkt_tail;
static volatile uint16_t s_pkt_count;
static portMUX_TYPE     s_pkt_mux = portMUX_INITIALIZER_UNLOCKED;

/* A2DP 发送背压：链路忙时 avdtp_source_stream_send_media_payload_rtp
   返回失败。以前这里直接推进 RTP 时间戳并丢掉已编码包，send_fails
   还是 0，听感就是规律性断音。现在保留包，重试截止与 audio_pump 的
   5 ms 帧泵对齐（实际在下一泵 tick 检查）；连续失败 20 次（约 120 ms，
   最坏含 FreeRTOS tick 抖动）才丢弃并推进时间戳，避免永久卡死。 */
#define LHDC_SEND_RETRY_MAX  20U
static volatile uint8_t  s_send_retries;
static volatile bool     s_send_retry_pending;
static volatile int64_t  s_send_retry_at_us;

static TaskHandle_t      s_enc_task;
static portMUX_TYPE      s_enc_task_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool     s_enc_waiting_space;
static SemaphoreHandle_t s_lhdc_lock;

void codec_lhdc_lock_init(void)
{
    if (s_lhdc_lock == NULL)
    {
        s_lhdc_lock = xSemaphoreCreateMutex();
    }
}
static volatile bool     s_enc_active;
static volatile bool     s_bench_active;
static uint8_t           s_enc_core = 1U;   /* 当前任务所在核心（1=与 BTstack 同核） */
static uint32_t          s_enc_ts;
static uint8_t           s_tx_seq;
static portMUX_TYPE     s_enc_stat_mux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t          s_enc_calls;
static uint64_t          s_enc_us_sum;
static uint32_t          s_enc_us_max;
static uint32_t          s_enc_over_4500;
static uint32_t          s_enc_over_5000;

static void lhdc_pkt_reset(bool reset_timeline);
static void lhdc_release(void);
static void lhdc_encoder_task(void *arg);
static void lhdc_move_encoder_task(uint8_t core, UBaseType_t prio);

/* 事件唤醒：slot commit（USB 任务/ISR）或发送出队释放空间时唤醒
   lhdc_enc，替代 1–2 ms 轮询。句柄在同一把 spinlock 下发布/退休，
   避免 CPU0 唤醒与 BTstack 删除任务之间的 UAF。 */
static void codec_lhdc_wake_encoder(void)
{
    BaseType_t woken = pdFALSE;
    portENTER_CRITICAL_SAFE(&s_enc_task_mux);
    TaskHandle_t t = s_enc_task;
    if (t != NULL) {
        if (xPortInIsrContext()) {
            vTaskNotifyGiveFromISR(t, &woken);
        } else {
            xTaskNotifyGive(t);
        }
    }
    portEXIT_CRITICAL_SAFE(&s_enc_task_mux);
    if (woken == pdTRUE) {
        portYIELD_FROM_ISR(woken);
    }
}

static void lhdc_enc_task_retire(void)
{
    TaskHandle_t t;
    portENTER_CRITICAL_SAFE(&s_enc_task_mux);
    t = s_enc_task;
    s_enc_task = NULL;
    portEXIT_CRITICAL_SAFE(&s_enc_task_mux);
    if (t != NULL) {
        vTaskDelete(t);
    }
}

static bool lhdc_enc_task_start(UBaseType_t prio, uint8_t core)
{
    TaskHandle_t h = NULL;
    if (xTaskCreatePinnedToCore(lhdc_encoder_task, "lhdc_enc", 16384, NULL,
                                prio, &h, core) != pdPASS) {
        return false;
    }
    s_enc_core = core;
    portENTER_CRITICAL_SAFE(&s_enc_task_mux);
    s_enc_task = h;
    portEXIT_CRITICAL_SAFE(&s_enc_task_mux);
    return true;
}

void a2dp_slot_committed_hook(void)
{
    if (s_enc_waiting_space) {
        return;   /* 编码任务在等包队列空位，slot 提交不是它等的事件 */
    }
    codec_lhdc_wake_encoder();
}

/* Live retune. lhdcv5BT_set_bitrate defers the switch until the encoder's
   input ring drains, so it is safe on a running stream — but it must run in
   the PUMP context that owns the encoder, never from USB/console context.
   Web and console only REQUEST; codec_lhdc_tick() applies. */
static volatile uint8_t lhdc_pending_rate;   /* 0 = nothing requested */

void codec_lhdc_request_rate(uint8_t r){
    if (r >= 1 && r <= 5) lhdc_pending_rate = r;   /* 4 = 900, 5 = 1000 */
}

/* Persisted choice → bitrate table index.
 * [64,160,192,256,320,400,500,900,1000] — 3=256, 5=400, 6=500, 7=900, 8=1000.
 * 统一布局后所有档位都可用：auto 走 900，显式 1000 仍按 1000。 */
static uint8_t lhdc_bitrate_index_for(uint32_t rate)
{
    uint8_t idx;
    switch (settings()->lhdc_rate)
    {
        case 1:  idx = 3; break;    /* 256 kbps */
        case 2:  idx = 5; break;    /* 400 kbps */
        case 3:  idx = 6; break;    /* 500 kbps */
        case 5:  idx = 8; break;    /* 1000 kbps */
        case 4:
        default: idx = 7; break;    /* auto / 900 kbps */
    }
    /* 44.1k/1000 的编码帧约 682B + 2B LHDC 头，超过源端
       LHDC_MTU_FOR_PACKING=656 与 sink 的媒体 payload 预算；发送会
       持续失败并堆满 slot。44.1k 最高用 900 kbps（帧约 614B）。 */
    if (rate <= 44100U && idx > 7U) {
        idx = 7U;
    }
    return idx;
}

int codec_lhdc_setting_kbps(void)
{
    switch (settings()->lhdc_rate)
    {
        case 1:  return 256;
        case 2:  return 400;
        case 3:  return 500;
        case 4:  return 900;
        case 5:  return 1000;
        default: return 900;  /* auto */
    }
}

int codec_lhdc_setting_mode_kbps(void){
    switch (settings()->lhdc_rate){
        case 1:  return 256;
        case 2:  return 400;
        case 3:  return 500;
        case 4:  return 900;
        case 5:  return 1000;
        default: return 0;
    }
}

void codec_lhdc_tick(void){
    /* LHDC 编码任务固定在 CPU1（与 Controller/BTstack/其余编码器同核）。
       旧状态兜底迁移到 CPU1。 */
    if (s_enc_task != NULL && s_enc_core != 1U) {
        lhdc_move_encoder_task(1U, 6U);
    }
    if (s_enc_active) {
        return;   /* 编码任务拥有 handle，由它在空闲时应用 */
    }
    uint8_t r = lhdc_pending_rate;
    if (r == 0) return;
    lhdc_pending_rate = 0;
    const uint8_t rate_idx = lhdc_bitrate_index_for(lhdc_rate_hz);
    if (s_lhdc_lock != NULL) xSemaphoreTake(s_lhdc_lock, portMAX_DELAY);
    const bool ok = (handleLHDC != NULL) &&
                    (lhdcv5BT_set_bitrate(handleLHDC, rate_idx) == LHDC_FRET_SUCCESS);
    if (ok) {
        uint32_t kbps = 0U;
        if (lhdcv5BT_get_bitrate(handleLHDC, &kbps) == LHDC_FRET_SUCCESS) {
            s_live_kbps = (int)kbps;
        }
    }
    if (s_lhdc_lock != NULL) xSemaphoreGive(s_lhdc_lock);
    if (ok) {
        /* 包型必须随码率/采样率一起切换（44.1k/1000 例外走 3-DH5）。 */
        a2dp_source_force_lhdc_packet_type();
        ULOG_LITE("LHDC bitrate: %d kbps — applied live\n", codec_lhdc_setting_kbps());
    } else {
        ULOG_LITE("LHDC bitrate: live retune refused — applies at the next connection\n");
    }
}

/* Rust panic lands here (rt.rs) — fold into the IDF fatal path so the
 * backtrace/watchdog forensics capture it instead of a silent lockup. */
void lhdcv5_rust_panic(void);
void lhdcv5_rust_panic(void) {
    abort();
}

/* ---- capabilities (what WE offer as a source) --------------------------- */

static uint8_t media_lhdc_codec_capabilities[] = {
    0x3A, 0x05, 0x00, 0x00,           /* vendor LE */
    0x35, 0x4C,                       /* codec  LE */
    0x34,                             /* rates: 44.1 + 48 + 96 k */
    0x06,                             /* 16-bit | 24-bit, default BR range */
    0x11,                             /* version 1 | 5 ms frames */
    0x00,                             /* no JAS/AR/META/LL features */
    0x00,                             /* no lossless-raw */
};

static uint8_t local_stream_endpoint_lhdc_media_codec_configuration[11];
static uint8_t media_codec_config_data_lhdc[11];

bool codec_lhdc_matches(uint32_t vendor_id, uint16_t codec_id){
    return vendor_id == LHDC_VENDOR_ID && codec_id == LHDC_CODEC_ID;
}

/* The remote seid is captured HERE, at capability-scan time, because it
   cannot be re-derived later: remote_seps[].capabilities.media_codec.
   media_codec_information points into a SHARED reassembly buffer, and a
   headset with TWO vendor SEPs (HW: ROSE BudsFeel — LHDC V5 on seid 3,
   LHDC V3 on seid 4) leaves BOTH entries reading as the last-scanned
   vendor codec. configure()'s old re-scan then matched nothing and LHDC
   silently lost to SBC. */
static uint8_t lhdc_remote_seid;

void codec_lhdc_note_capability(bool present, const uint8_t *caps11, uint8_t remote_seid){
    have_lhdc = present;
    lhdc_remote_seid = present ? remote_seid : 0;
    if (present && caps11 != NULL) {
        memcpy(remote_caps, caps11, sizeof(remote_caps));
        ULOG_LITE("LHDC V5 sink caps: rates 0x%02x fmt/br 0x%02x ver 0x%02x feat 0x%02x\n",
               remote_caps[6], remote_caps[7], remote_caps[8], remote_caps[9]);
    }
}

static bool lhdc_available(void){ return have_lhdc && bt_core_mode_lhdc_enabled(bt_core_mode_load()); }

/* ---- negotiation -------------------------------------------------------- */

static uint32_t lhdc_rate_bit_to_hz(uint8_t b){
    for (size_t i = 0U; i < LHDC_RATE_COUNT; ++i)
    {
        if ((b & s_lhdc_rates[i].cap_bit) != 0U) return s_lhdc_rates[i].hz;
    }
    return 0U;
}

static uint8_t lhdc_hz_to_rate_bit(uint32_t hz){
    const lhdc_rate_desc_t *r = lhdc_rate_by_hz(hz);
    return (r != NULL) ? r->cap_bit : 0U;
}

/* 能力公告按槽位设置和主机实际上限生成：没有显式选择时公告所有
   <= 上限的 rate/bit；显式选择时只公告该组合。 */
static void lhdc_update_capabilities(void)
{
    uint32_t cap_rate;
    uint8_t  cap_bits;
    lhdc_host_cap(&cap_rate, &cap_bits);

    const uint8_t pref_hz   = lhdc_pref_hz_code();
    const uint8_t pref_bits = lhdc_pref_bits_code();
    uint32_t pref_hz_hz = 0U;
    uint8_t rate_byte = 0U;
    if (pref_hz != 0U)
    {
        pref_hz_hz = lhdc_hz_code_to_hz(pref_hz);
        if (pref_hz_hz == 0U || pref_hz_hz > cap_rate)
        {
            pref_hz_hz = lhdc_highest_rate_le(cap_rate);
        }
        rate_byte = lhdc_hz_to_rate_bit(pref_hz_hz);
    }
    else
    {
        for (size_t i = 0U; i < LHDC_RATE_COUNT; ++i)
        {
            if (s_lhdc_rates[i].hz <= cap_rate)
            {
                rate_byte |= s_lhdc_rates[i].cap_bit;
            }
        }
    }

    uint8_t fmt_byte = 0U;
    if (pref_bits != 0U)
    {
        uint8_t bits = lhdc_bits_code_to_bits(pref_bits);
        if (bits > cap_bits) bits = lhdc_highest_bits_le(cap_bits);
        fmt_byte = (bits == 24U) ? 0x02U : 0x04U;
        /* 96k 的 16-bit 不在调校 profile 内：同时公告 24-bit，
           configure 优先选 24-bit；若耳机只有 16-bit，则降级到 48k/16。
           不能只公告 24-bit，否则 16-bit-only 耳机连不上、无法回退。 */
        if (pref_hz_hz >= 96000U && bits == 16U && cap_bits >= 24U)
        {
            fmt_byte |= 0x02U;
        }
    }
    else
    {
        if (cap_bits >= 16U) fmt_byte |= 0x04U;
        if (cap_bits >= 24U) fmt_byte |= 0x02U;
    }
    media_lhdc_codec_capabilities[6] = rate_byte;
    media_lhdc_codec_capabilities[7] = fmt_byte;
}

/* 选择采样率：用户显式选择作为“上限”，实际取 sink 支持且不超过上限的
   最高值。只支持 96/48/44.1 的 LHDC 耳机能正常连接。 */
static uint32_t lhdc_choose_rate(uint8_t sink_rates)
{
    uint32_t cap_rate;
    uint8_t  cap_bits;
    lhdc_host_cap(&cap_rate, &cap_bits);
    const uint8_t pref = lhdc_pref_hz_code();
    uint32_t max_hz = cap_rate;
    if (pref != 0U)
    {
        const uint32_t pref_hz = lhdc_hz_code_to_hz(pref);
        if (pref_hz != 0U && pref_hz < max_hz) max_hz = pref_hz;
    }
    for (size_t i = LHDC_RATE_COUNT; i > 0U; --i)
    {
        const lhdc_rate_desc_t *r = &s_lhdc_rates[i - 1U];
        if (r->hz <= max_hz && (sink_rates & r->cap_bit) != 0U)
        {
            return r->hz;
        }
    }
    return 0U;
}

static uint8_t lhdc_choose_bits(uint32_t rate, uint8_t sink_fmt)
{
    /* LHDC 的 16-bit 量化表只调到 48k（AOSP Rust 与 Savitech C 一致）。
       96k 的 profile 是 24-bit：耳机支持 24-bit 就用 24-bit；只报
       16-bit 时返回 16，让 lhdc_configure() 把源降到 48k/16（主机负责
       重采样；主机若仍以同采样率 16-bit 送 PCM，USB 回调会做 S16→S24
       位深扩展兜底，但编码协商本身不为高采样率启用 16-bit 表）。 */
    if (rate >= 96000U)
    {
        if ((sink_fmt & 0x02U) != 0U) return 24U;
        return (sink_fmt & 0x04U) != 0U ? 16U : 0U;
    }

    uint32_t cap_rate;
    uint8_t  cap_bits;
    lhdc_host_cap(&cap_rate, &cap_bits);
    const uint8_t pref = lhdc_pref_bits_code();
    uint8_t max_bits = cap_bits;
    if (pref != 0U)
    {
        const uint8_t pref_bits = lhdc_bits_code_to_bits(pref);
        if (pref_bits != 0U && pref_bits < max_bits) max_bits = pref_bits;
    }

    if (max_bits >= 24U && (sink_fmt & 0x02U)) return 24U;
    if (sink_fmt & 0x04U) return 16U;
    return 0U;
}

static uint8_t lhdc_configure(void){
    lhdc_update_capabilities();
    if (stream_endpoint_lhdc == NULL) {
        stream_endpoint_lhdc = a2dp_source_create_stream_endpoint(
            AVDTP_AUDIO, AVDTP_CODEC_NON_A2DP,
            (uint8_t *) media_lhdc_codec_capabilities, sizeof(media_lhdc_codec_capabilities),
            (uint8_t *) local_stream_endpoint_lhdc_media_codec_configuration,
            sizeof(local_stream_endpoint_lhdc_media_codec_configuration));
        if (stream_endpoint_lhdc == NULL) {
            ULOG_ERR("LHDC: stream endpoint pool exhausted\n");
            return ERROR_CODE_MEMORY_CAPACITY_EXCEEDED;
        }
        btstack_assert(stream_endpoint_lhdc != NULL);
        stream_endpoint_lhdc->media_codec_configuration_info = local_stream_endpoint_lhdc_media_codec_configuration;
        stream_endpoint_lhdc->media_codec_configuration_len  = sizeof(local_stream_endpoint_lhdc_media_codec_configuration);
        avdtp_source_register_delay_reporting_category(avdtp_local_seid(stream_endpoint_lhdc));
    }

    /* Use the seid captured at scan time — see codec_lhdc_note_capability
       for why the stored capability pointers cannot be trusted here. */
    if (!have_lhdc || lhdc_remote_seid == 0) {
        ULOG_LITE("LHDC: no scanned V5 endpoint (seid %u) — skipping\n", lhdc_remote_seid);
        return ERROR_CODE_UNSUPPORTED_FEATURE_OR_PARAMETER_VALUE;
    }
    int lhdc_sep = -1;
    for (int i = 0; i < num_remote_seps; i++){
        if (remote_seps[i].sep.seid == lhdc_remote_seid) { lhdc_sep = i; break; }
    }
    if (lhdc_sep < 0) {
        ULOG_LITE("LHDC: scanned seid %u not in remote_seps — skipping\n", lhdc_remote_seid);
        return ERROR_CODE_UNSUPPORTED_FEATURE_OR_PARAMETER_VALUE;
    }

    uint32_t rate = lhdc_choose_rate(remote_caps[6]);
    uint8_t bits = lhdc_choose_bits(rate, remote_caps[7]);
    if (rate == 0U || bits == 0U) {
        /* 没有可用的 LHDC 组合：跳过 LHDC，交给 AAC/SBC。 */
        ULOG_LITE("LHDC: sink rates 0x%02x fmt 0x%02x — no usable profile, skipping\n",
               remote_caps[6], remote_caps[7]);
        return ERROR_CODE_UNSUPPORTED_FEATURE_OR_PARAMETER_VALUE;
    }
    /* 耳机只在高采样率报 16-bit、且不支持 24-bit：按 LHDC 48k/16
       profile 连接，源侧由主机重采样到 48k（EVT USBREQ 48k/16）。
       固件不在 LHDC 编码器内重采样；同采样率 16-bit 主机输入仅在 USB
       回调层做 S16→S24 扩展兜底。 */
    if (rate >= 96000U && bits == 16U) {
        if ((remote_caps[6] & 0x10U) != 0U) {
            rate = 48000U;
        } else if ((remote_caps[6] & 0x20U) != 0U) {
            rate = 44100U;
        } else {
            ULOG_LITE("LHDC: high-rate 16-bit sink has no 48k/44.1k fallback — skipping\n");
            return ERROR_CODE_UNSUPPORTED_FEATURE_OR_PARAMETER_VALUE;
        }
        ULOG_LITE("LHDC: high-rate 16-bit sink — source downgrades to %lu Hz/16-bit\n",
                  (unsigned long)rate);
    }

    const lhdc_rate_desc_t *rd = lhdc_rate_by_hz(rate);
    lhdc_rate_hz       = rate;
    lhdc_slot_bytes    = (bits == 24U) ? 3U : 2U;
    lhdc_frame_samples = (rd != NULL) ? rd->frame_samples : LHDC_DEFAULT_FRAME_SAMPLES;

    ULOG_LITE("found LHDC V5!!! seid %u: %lu Hz / %u-bit (PC will resample)\n",
           lhdc_remote_seid, (unsigned long)rate, (unsigned)bits);

    selected_remote_sep_index = lhdc_sep;

    sc.local_stream_endpoint  = stream_endpoint_lhdc;
    media_tracker.local_seid  = avdtp_local_seid(stream_endpoint_lhdc);
    media_tracker.remote_seid = lhdc_remote_seid;

    memcpy(media_codec_config_data_lhdc, media_lhdc_codec_capabilities, 6);
    media_codec_config_data_lhdc[6]  = lhdc_hz_to_rate_bit(rate);
    media_codec_config_data_lhdc[7]  = (bits == 24U ? 0x02U : 0x04U) |
        (remote_caps[7] & 0x30U) |                                  /* echo max-BR */
        (remote_caps[7] & 0xC0U);                                   /* echo min-BR */
    media_codec_config_data_lhdc[8]  = 0x11;                        /* V1 | 5 ms */
    media_codec_config_data_lhdc[9]  = 0x00;                        /* no features */
    media_codec_config_data_lhdc[10] = 0x00;

    avdtp_capabilities_t new_configuration;
    new_configuration.media_codec.media_type = AVDTP_AUDIO;
    new_configuration.media_codec.media_codec_type = AVDTP_CODEC_NON_A2DP;
    new_configuration.media_codec.media_codec_information_len = sizeof(media_codec_config_data_lhdc);
    new_configuration.media_codec.media_codec_information = media_codec_config_data_lhdc;
    uint8_t status = avdtp_source_set_configuration(media_tracker.avdtp_cid,
        media_tracker.local_seid, media_tracker.remote_seid,
        1 << AVDTP_MEDIA_CODEC, new_configuration);
    ULOG_LITE("Set LHDC Connection Result is %d\n", status);
    return status;
}

/* ---- encoder queue helpers ---------------------------------------------- */

static uint8_t s_enc_out[LHDC_PKT_MAX] __attribute__((aligned(4)));

static void lhdc_clear_xfer(void)
{
    media_tracker.codec_xfer_active   = 0U;
    media_tracker.codec_xfer_data     = NULL;
    media_tracker.codec_xfer_len      = 0U;
    media_tracker.codec_xfer_frames   = 0U;
    media_tracker.codec_storage_count = 0U;
    media_tracker.codec_num_frames    = 0U;
    media_tracker.codec_ready_to_send = 0U;
}

/* reset_timeline=true: new encoder/stream; reset RTP timestamp and the
   LHDC media-header sequence.
   reset_timeline=false: pause/resume flush on the same stream; drop queued
   packets but keep the timeline continuous. The BTstack RTP sequence keeps
   running across SUSPEND/START, so resetting only our timestamp here makes
   the sink see a huge backward jump. */
/* 调用方必须确保编码任务不会再写包队列：持有 s_lhdc_lock、已退休任务，
   或任务尚未创建。 */
static void lhdc_pkt_reset(bool reset_timeline)
{
    taskENTER_CRITICAL(&s_pkt_mux);
    s_pkt_head  = 0U;
    s_pkt_tail  = 0U;
    s_pkt_count = 0U;
    taskEXIT_CRITICAL(&s_pkt_mux);
    if (reset_timeline) {
        s_enc_ts = 0U;
        s_tx_seq = 0U;
    }
    lhdc_clear_xfer();
    s_send_retries = 0U;
    s_send_retry_pending = false;
    if (s_enc_waiting_space) {
        codec_lhdc_wake_encoder();
    }
}

/* 发送侧零拷贝：peek 只返回队首指针，不推进 tail。同步 VHCI 在
   a2dp_source_stream_send_media_payload_rtp() 返回前已经把 payload
   复制进 HCI 包缓冲，所以指针只需在本次 send 期间有效。生产者
   只有在 count < LHDC_PKT_QUEUE 时才写 head，而 tail 槽计入 count，
   因此在 pop 之前不会被覆盖。 */
static lhdc_pkt_t *lhdc_pkt_peek(void)
{
    lhdc_pkt_t *pkt = NULL;
    taskENTER_CRITICAL(&s_pkt_mux);
    if (s_pktq != NULL && s_pkt_count > 0U) {
        pkt = &s_pktq[s_pkt_tail];
    }
    taskEXIT_CRITICAL(&s_pkt_mux);
    return pkt;
}

static void lhdc_pkt_pop(void)
{
    taskENTER_CRITICAL(&s_pkt_mux);
    if (s_pkt_count > 0U) {
        s_pkt_tail = (uint16_t)((s_pkt_tail + 1U) % LHDC_PKT_QUEUE);
        --s_pkt_count;
    }
    taskEXIT_CRITICAL(&s_pkt_mux);
    /* pop 释放了包队列空位；编码任务如果正等空间，立即唤醒。 */
    if (s_enc_waiting_space) {
        codec_lhdc_wake_encoder();
    }
}

uint16_t codec_lhdc_pktq_depth(void)
{
    uint16_t n;
    taskENTER_CRITICAL(&s_pkt_mux);
    n = s_pkt_count;
    taskEXIT_CRITICAL(&s_pkt_mux);
    return n;
}

/* 媒体 L2CAP 建立后 MTU 才可知：默认把 LHDC wrapper 的打包预算设为 656 B
   （加 2 B LHDC 媒体头后适配常见 660 B payload）。若 sink 协商的 payload
   更小，就按 payload - LHDC_HDR_BYTES 重配，避免每一包都超过 L2CAP MTU。 */
void codec_lhdc_on_media_open(void)
{
    if (cur_codec != CODEC_ID_LHDC) {
        return;
    }
    if (s_lhdc_lock != NULL) {
        xSemaphoreTake(s_lhdc_lock, portMAX_DELAY);
    }
    if (handleLHDC != NULL) {
        const int raw_payload = avdtp_max_media_payload_size(media_tracker.avdtp_cid,
                                                             media_tracker.local_seid);
        int payload = raw_payload;
        if (payload < 64 || payload > 1024) {
            payload = 660;
        }
        uint32_t mtu = LHDC_MTU_FOR_PACKING;
        if ((uint32_t)payload < mtu + LHDC_HDR_BYTES) {
            if (payload > LHDC_HDR_BYTES && (uint32_t)(payload - LHDC_HDR_BYTES) >= 300U) {
                mtu = (uint32_t)(payload - LHDC_HDR_BYTES);
            } else {
                ULOG_ERR("LHDC: negotiated payload %d B too small for encoder MTU\n", payload);
            }
        }
        audio_trace_add(AUDIO_TRACE_PKT_TYPE, 0x0005U,
                        (uint32_t)((raw_payload < 0) ? 0xFFFFFFFFU : (uint32_t)raw_payload),
                        mtu);
        ULOG_LITE("LHDC: media payload raw=%d used=%d encoder_mtu=%lu\n",
                  raw_payload, payload, (unsigned long)mtu);
        if (mtu != LHDC_MTU_FOR_PACKING) {
            const int32_t rc = lhdcv5BT_init_encoder(
                handleLHDC, lhdc_rate_hz,
                (lhdc_slot_bytes == 3U) ? LHDCBT_SMPL_FMT_S24 : LHDCBT_SMPL_FMT_S16,
                lhdc_bitrate_index_for(lhdc_rate_hz), mtu,
                LHDC_ENC_INTERVAL_10MS, 0);
            if (rc == LHDC_FRET_SUCCESS) {
                uint32_t kbps = 0U;
                if (lhdcv5BT_get_bitrate(handleLHDC, &kbps) == LHDC_FRET_SUCCESS) {
                    s_live_kbps = (int)kbps;
                }
                ULOG_LITE("LHDC: media MTU known — packing for %d B payload (encoder mtu %lu)\n",
                          payload, (unsigned long)mtu);
            } else {
                ULOG_ERR("LHDC: MTU re-init failed (%ld)\n", (long)rc);
            }
        }
        uint32_t block = 0U;
        if (lhdcv5BT_get_block_Size(handleLHDC, &block) == LHDC_FRET_SUCCESS &&
            block >= 64U && block <= LHDC_MAX_FRAME_SAMPLES) {
            lhdc_frame_samples = block;
        }
        lhdc_pkt_reset(true);
        s_enc_waiting_space = false;
    }
    if (s_lhdc_lock != NULL) {
        xSemaphoreGive(s_lhdc_lock);
    }
}

static void lhdc_encoder_task(void *arg)
{
    (void)arg;

    for (;;) {
        /* 只在 A2DP 真正 STREAMING 时编码。SUSPEND/暂停期间继续编码会把
           旧 PCM 灌满包队列，恢复时集中爆发，CPU1 瞬间打满并卡一下。 */
        if (!s_enc_active || handleLHDC == NULL || !check_is_streaming()) {
            /* 10 ms 兜底；slot 提交/stream 恢复会提前通知，避免暂停态 500 Hz 轮询。 */
            (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(10));
            continue;
        }
        if (s_pkt_count >= LHDC_PKT_QUEUE) {
            s_enc_waiting_space = true;
            static uint32_t s_last_pktq_trace_ms;
            const uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000LL);
            if (now_ms - s_last_pktq_trace_ms >= 500U) {
                s_last_pktq_trace_ms = now_ms;
                audio_trace_add(AUDIO_TRACE_PKTQ_FULL, (uint16_t)s_pkt_count,
                                audio_slot_ready_count(), 0U);
            }
            if (s_pkt_count < LHDC_PKT_QUEUE) {
                s_enc_waiting_space = false;
                continue;
            }
            /* 等待发送侧 pop 包后立刻 notify；10 ms 兜底避免 1 kHz 轮询
               在 CPU1 上与 BTstack/Controller 争用调度。 */
            (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(10));
            s_enc_waiting_space = false;
            continue;
        }

        uint32_t out_bytes = 0U, out_frames = 0U;
        int32_t rc = LHDC_FRET_ERROR;
        uint32_t enc_us = 0U;
        int64_t enc_t0 = 0;
        bool apply_pkt_type = false;
        /* 配置/释放路径持有 s_lhdc_lock 后再退休任务：任务在锁内完成
           pop -> encode -> release，绝不带着 LEASED slot 被 vTaskDelete。 */
        if (s_lhdc_lock != NULL) xSemaphoreTake(s_lhdc_lock, portMAX_DELAY);
        if (!s_enc_active || handleLHDC == NULL || !check_is_streaming()) {
            if (s_lhdc_lock != NULL) xSemaphoreGive(s_lhdc_lock);
            (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(10));
            continue;
        }
        /* 运行中改码率：只有拥有 handle 的任务可以动 encoder。 */
        if (lhdc_pending_rate != 0U) {
            lhdc_pending_rate = 0U;
            const uint8_t rate_idx = lhdc_bitrate_index_for(lhdc_rate_hz);
            rc = lhdcv5BT_set_bitrate(handleLHDC, rate_idx);
            if (rc == LHDC_FRET_SUCCESS) {
                uint32_t kbps = 0U;
                if (lhdcv5BT_get_bitrate(handleLHDC, &kbps) == LHDC_FRET_SUCCESS) {
                    s_live_kbps = (int)kbps;
                }
                /* 包型随码率/采样率切换；必须在释放锁后调用，避免
                   a2dp_source_force_lhdc_packet_type() 再取同一把锁死锁。 */
                apply_pkt_type = true;
            }
        }

        uint8_t slot_idx;
        if (!audio_slot_pop(&slot_idx)) {
            if (s_lhdc_lock != NULL) xSemaphoreGive(s_lhdc_lock);
            if (apply_pkt_type) {
                a2dp_source_force_lhdc_packet_type();
            }
            /* slot 提交由 codec_lhdc_wake_encoder() 立即唤醒；10 ms 仅兜底。 */
            (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(10));
            continue;
        }
        /* Use the handle/format protected by the same lock as configuration. */
        const uint32_t pcm_bytes = lhdc_frame_samples * 2U * lhdc_slot_bytes;
        enc_t0 = esp_timer_get_time();
        rc = lhdcv5BT_encode(handleLHDC,
                audio_slot_data_bytes(slot_idx), pcm_bytes,
                s_enc_out, sizeof(s_enc_out), &out_bytes, &out_frames);
        enc_us = (uint32_t)(esp_timer_get_time() - enc_t0);
        audio_slot_release(slot_idx);
        taskENTER_CRITICAL(&s_enc_stat_mux);
        ++s_enc_calls;
        s_enc_us_sum += (uint64_t)enc_us;
        if (enc_us > s_enc_us_max) {
            s_enc_us_max = enc_us;
        }
        if (enc_us > 4500U) {
            ++s_enc_over_4500;
        }
        if (enc_us > 5000U) {
            ++s_enc_over_5000;
        }
        taskEXIT_CRITICAL(&s_enc_stat_mux);
        if (enc_us > 4500U) {
            static uint32_t s_last_over_trace_ms;
            const uint32_t now_ms = (uint32_t)(enc_t0 / 1000LL);
            if (now_ms - s_last_over_trace_ms >= 100U) {
                s_last_over_trace_ms = now_ms;
                audio_trace_add(AUDIO_TRACE_ENC_OVER_BUDGET,
                                (uint16_t)(lhdc_slot_bytes == 3U ? 24U : 16U),
                                enc_us, out_bytes);
            }
        }
        const bool out_valid =
            (rc == LHDC_FRET_SUCCESS && out_bytes > 0U && out_frames > 0U &&
             out_bytes + LHDC_HDR_BYTES <= LHDC_PKT_DATA && out_frames <= 63U);

        /* PSRAM 包队列写入放在自旋锁外，但仍持有 s_lhdc_lock：flush/
           resync/config 也拿这把锁，因此不会在写 payload 时重置队列。
           自旋锁只用于发布 head/count/时间线，保持与 console 读取一致。 */
        if (out_valid && s_pktq != NULL && s_pkt_count < LHDC_PKT_QUEUE) {
            const uint16_t head = s_pkt_head;
            const uint8_t seq = s_tx_seq;
            const uint32_t ts = s_enc_ts;
            lhdc_pkt_t *pkt = &s_pktq[head];
            pkt->data[0] = (uint8_t)((out_frames << 2) | LHDC_LATENCY_BITS);
            pkt->data[1] = seq;
            memcpy(&pkt->data[LHDC_HDR_BYTES], s_enc_out, out_bytes);
            pkt->len    = (uint16_t)(out_bytes + LHDC_HDR_BYTES);
            pkt->frames = (uint16_t)out_frames;
            pkt->ts     = ts;
            __sync_synchronize();
            taskENTER_CRITICAL(&s_pkt_mux);
            if (s_pktq != NULL && s_pkt_count < LHDC_PKT_QUEUE) {
                s_pkt_head = (uint16_t)((head + 1U) % LHDC_PKT_QUEUE);
                s_tx_seq   = (uint8_t)(seq + 1U);
                s_enc_ts   = ts + out_frames * lhdc_frame_samples;
                ++s_pkt_count;
            }
            taskEXIT_CRITICAL(&s_pkt_mux);
        }

        if (s_lhdc_lock != NULL) xSemaphoreGive(s_lhdc_lock);
        if (apply_pkt_type) {
            a2dp_source_force_lhdc_packet_type();
        }

        if (rc != LHDC_FRET_SUCCESS) {
            /* 编码失败时立即 continue 会在高负载下把 CPU1 打满并饿死
               BTstack/HCI。限速记录并让出 1 tick。 */
            static uint32_t s_encode_errors;
            if ((s_encode_errors++ & 0x3FU) == 0U) {
                ULOG_LITE("LHDC encode error %ld (rate=%lu %u-bit)\n",
                          (long)rc, (unsigned long)lhdc_rate_hz,
                          (unsigned)(lhdc_slot_bytes == 3U ? 24U : 16U));
            }
            vTaskDelay(1);
            continue;
        }
        if (out_bytes == 0U || out_frames == 0U) {
            continue;   /* 编码器仍在攒帧，正常情况 */
        }
        if (out_bytes + LHDC_HDR_BYTES > LHDC_PKT_DATA || out_frames > 63U) {
            ULOG_LITE("LHDC: packet too large (%lu B, %lu frames)\n",
                   (unsigned long)out_bytes, (unsigned long)out_frames);
            continue;
        }
    }
}

/* ---- configuration accepted --------------------------------------------- */

void codec_lhdc_on_configuration(const uint8_t *packet){
    const uint8_t *codec_info =
        a2dp_subevent_signaling_media_codec_other_configuration_get_media_codec_information(packet);
    const uint16_t info_len =
        a2dp_subevent_signaling_media_codec_other_configuration_get_media_codec_information_len(packet);
    if (codec_info == NULL || info_len < 11U) {
        ULOG_LITE("LHDC: short configuration (%u bytes) — ignoring\n", (unsigned)info_len);
        return;
    }

    uint32_t rate = lhdc_rate_bit_to_hz(codec_info[6]);
    uint8_t  bits = (codec_info[7] & 0x02U) ? 24U : 16U;
    if (rate == 0U) {
        if ((codec_info[6] & 0x01U) != 0U) {
            ULOG_ERR("LHDC: 192k configuration is not supported (max 96k/24) — ignoring\n");
        } else {
            ULOG_LITE("LHDC: configuration has no usable rate (0x%02x) — ignoring\n", codec_info[6]);
        }
        return;
    }
    if (rate >= 96000U && bits == 16U) {
        /* 兜底：即使对端返回了 96k/16，也不进入未调校的量化表路径。 */
        ULOG_ERR("LHDC: refusing untuned 96k/16 configuration\n");
        return;
    }
    /* 以对端最终接受的配置为准：configure 可能已经按 sink 能力向下
       回退到 48k/16，不能再拿槽位里的 96k/24 首选项做严格比较。 */
    ULOG_LITE("A2DP Source: Received LHDC V5 configuration! rate 0x%02x fmt 0x%02x ver 0x%02x\n",
           codec_info[6], codec_info[7], codec_info[8]);

    /* 配置切换：先停旧任务，再在锁内完成句柄/格式切换。任务在锁内
       pop/encode/release，因此拿到 s_lhdc_lock 后旧任务不可能还持有
       slot，退休是安全的；不能再用固定 vTaskDelay(5) 碰运气。 */
    s_enc_active = false;
    codec_lhdc_lock_init();
    SemaphoreHandle_t lock = s_lhdc_lock;
    if (lock != NULL) {
        xSemaphoreTake(lock, portMAX_DELAY);
    }
    if (s_bench_active) {
        ULOG_ERR("LHDC: bench active — rejecting configuration\n");
        if (lock != NULL) xSemaphoreGive(lock);
        return;
    }
    lhdc_enc_task_retire();
    lhdc_rate_hz    = rate;
    lhdc_slot_bytes = (bits == 24U) ? 3U : 2U;
    if (handleLHDC != NULL) {          /* reconnect: no stale instance */
        lhdcv5BT_free_handle(handleLHDC);
        handleLHDC = NULL;
    }
    if (lhdcv5BT_get_handle(LHDC_VERSION_1, &handleLHDC) != LHDC_FRET_SUCCESS || handleLHDC == NULL) {
        ULOG_LITE("LHDC: failed to get encoder handle\n");
        if (s_lhdc_lock != NULL) xSemaphoreGive(s_lhdc_lock);
        return;
    }
    if (lhdcv5BT_init_encoder(handleLHDC, rate, bits == 24U ? LHDCBT_SMPL_FMT_S24 : LHDCBT_SMPL_FMT_S16,
                              lhdc_bitrate_index_for(rate), LHDC_MTU_FOR_PACKING,
                              LHDC_ENC_INTERVAL_10MS, 0) != LHDC_FRET_SUCCESS) {
        ULOG_LITE("LHDC: encoder init failed\n");
        lhdcv5BT_free_handle(handleLHDC);
        handleLHDC = NULL;
        if (s_lhdc_lock != NULL) xSemaphoreGive(s_lhdc_lock);
        return;
    }

    uint32_t block = 0U;
    if (lhdcv5BT_get_block_Size(handleLHDC, &block) != LHDC_FRET_SUCCESS ||
        block < 64U || block > LHDC_MAX_FRAME_SAMPLES) {
        ULOG_LITE("LHDC: bad block size %lu\n", (unsigned long)block);
        lhdcv5BT_free_handle(handleLHDC);
        handleLHDC = NULL;
        if (s_lhdc_lock != NULL) xSemaphoreGive(s_lhdc_lock);
        return;
    }
    lhdc_frame_samples = block;
    uint32_t kbps = 0;
    (void)lhdcv5BT_get_bitrate(handleLHDC, &kbps);
    s_live_kbps = (int)kbps;
    if (s_lhdc_lock != NULL) {
        xSemaphoreGive(s_lhdc_lock);
    }

    ULOG_LITE("LHDC V5 setup complete! rate=%lu, %u-bit, block=%lu, bitrate index %u (%lu kbps), 5 ms frames\n",
           (unsigned long)rate, (unsigned)bits, (unsigned long)block,
           (unsigned)lhdc_bitrate_index_for(rate), (unsigned long)kbps);
    ULOG_LITE("LHDC init stack HWM: %u words\n",
           (unsigned)uxTaskGetStackHighWaterMark(NULL));

    s_pktq = (lhdc_pkt_t *)codec_pkt_pool_acquire(
        CODEC_PKT_OWNER_LHDC, sizeof(lhdc_pkt_t) * (size_t)LHDC_PKT_QUEUE);
    if (s_pktq == NULL) {
        ULOG_ERR("LHDC: packet pool busy — aborting setup\n");
        if (s_lhdc_lock != NULL) xSemaphoreTake(s_lhdc_lock, portMAX_DELAY);
        if (handleLHDC != NULL) {
            lhdcv5BT_free_handle(handleLHDC);
            handleLHDC = NULL;
        }
        if (s_lhdc_lock != NULL) xSemaphoreGive(s_lhdc_lock);
        return;
    }
    lhdc_pkt_reset(true);
    s_enc_waiting_space = false;

    /* 统一双核基线：LHDC 编码任务放 CPU1（优先级 6），与 Controller/
       BTstack 同核；CPU0 只跑 USB/控制台/设置/状态灯。 */
    const uint8_t want_core = 1U;
    const UBaseType_t want_prio = 6U;
    if (!lhdc_enc_task_start(want_prio, want_core)) {
        ULOG_ERR("LHDC: encoder task create failed — aborting setup\n");
        if (s_lhdc_lock != NULL)
        {
            xSemaphoreTake(s_lhdc_lock, portMAX_DELAY);
        }
        if (handleLHDC != NULL)
        {
            lhdcv5BT_free_handle(handleLHDC);
            handleLHDC = NULL;
        }
        if (s_lhdc_lock != NULL)
        {
            xSemaphoreGive(s_lhdc_lock);
        }
        s_enc_active = false;
        codec_pkt_pool_release(CODEC_PKT_OWNER_LHDC);
        s_pktq = NULL;
        return;
    }
    ULOG_LITE("LHDC: encoder task on CPU%u prio %u (shared group)\n",
           (unsigned)want_core, (unsigned)want_prio);

    set_current_sample_rate((int)rate);
    /* LHDC 帧长固定 5 ms（44.1/48/96 都是），200 包/s 的发送由
       can-send-now 快路径逐包补发，周期性泵只做采样 credit/兜底/重试。
       5 ms 泵将 BTstack CPU1 定时器唤醒从 500 次/s 降到 200 次/s，
       减少与编码/Controller 的任务切换，同时保持 5 ms 帧粒度。 */
    audio_timer_interval = 5;
    /* 96k/24 slot 16 个约 46,080 B；arena 按 64 KiB 上限自动裁剪。 */
    if (!audio_slot_queue_configure_bytes((uint16_t)block, (rate >= 96000U) ? 16U : 32U,
                                          lhdc_slot_bytes)) {
        ULOG_ERR("LHDC: slot arena allocation failed — aborting setup\n");
        lhdc_release();
        return;
    }
    usb_audio_request_format(rate, bits);
    if (s_enc_task != NULL) {
        s_enc_active = true;
    }

    cur_codec = CODEC_ID_LHDC;

    avdtp_source_open_stream(media_tracker.avdtp_cid, media_tracker.local_seid, media_tracker.remote_seid);
}

/* 重建编码任务并放到指定核心；handle/格式保持有效。 */
static void lhdc_move_encoder_task(uint8_t core, UBaseType_t prio)
{
    if (s_enc_task == NULL || s_enc_core == core)
    {
        return;
    }
    const bool was_active = s_enc_active;
    s_enc_active = false;
    if (s_lhdc_lock != NULL)
    {
        xSemaphoreTake(s_lhdc_lock, portMAX_DELAY);
    }
    lhdc_enc_task_retire();
    if (s_lhdc_lock != NULL)
    {
        xSemaphoreGive(s_lhdc_lock);
    }
    if (lhdc_enc_task_start(prio, core))
    {
        s_enc_active = was_active;
        ULOG_LITE("LHDC: encoder moved to CPU%u prio %u\n",
               (unsigned)core, (unsigned)prio);
    }
    else
    {
        ULOG_ERR("LHDC: encoder task move failed\n");
    }
}

/* ---- lifecycle ---------------------------------------------------------- */

static void lhdc_release(void){
    s_enc_active = false;
    if (s_lhdc_lock != NULL) {
        xSemaphoreTake(s_lhdc_lock, portMAX_DELAY);
    }
    if (s_enc_task != NULL) {
        ULOG_LITE("lhdc_enc stack HWM: %u\n",
                  (unsigned)uxTaskGetStackHighWaterMark(s_enc_task));
    }
    lhdc_enc_task_retire();
    if (handleLHDC != NULL) {
        lhdcv5BT_free_handle(handleLHDC);
        handleLHDC = NULL;
    }
    s_live_kbps = 0;
    if (s_lhdc_lock != NULL) {
        xSemaphoreGive(s_lhdc_lock);
    }
    lhdc_pkt_reset(true);
    s_enc_waiting_space = false;
    codec_pkt_pool_release(CODEC_PKT_OWNER_LHDC);
    s_pktq = NULL;
}

void codec_lhdc_get_encode_stats(uint32_t *calls, uint32_t *avg_us,
                                 uint32_t *max_us, uint32_t *over_4500,
                                 uint32_t *over_5000)
{
    taskENTER_CRITICAL(&s_enc_stat_mux);
    const uint32_t n = s_enc_calls;
    const uint64_t us_sum = s_enc_us_sum;
    const uint32_t us_max = s_enc_us_max;
    const uint32_t over45 = s_enc_over_4500;
    const uint32_t over5 = s_enc_over_5000;
    taskEXIT_CRITICAL(&s_enc_stat_mux);
    if (calls != NULL) *calls = n;
    if (avg_us != NULL) *avg_us = (n != 0U) ? (uint32_t)(us_sum / n) : 0U;
    if (max_us != NULL) *max_us = us_max;
    if (over_4500 != NULL) *over_4500 = over45;
    if (over_5000 != NULL) *over_5000 = over5;
}

int codec_lhdc_live_kbps(void){
    /* 读路径（BTstack 包型选择/console status）不能取 s_lhdc_lock：
       encoder 编码期间持锁可达数毫秒，会阻塞 BTstack 发送。 */
    return s_live_kbps;
}

/* ---- streaming ---------------------------------------------------------- */

static int lhdc_fill(a2dp_media_sending_context_t *context) {
    if (handleLHDC == NULL) return 0;

    /* 发送失败后保留同一包；到重试时间就把 ready 清 0，让
       audio_pump 重新 request can-send-now。此期间不要取新包，
       否则会覆盖尚未发出的 codec_storage。 */
    if (s_send_retry_pending) {
        if (esp_timer_get_time() >= s_send_retry_at_us) {
            s_send_retry_pending = false;
            context->codec_ready_to_send = 0U;
        }
        return 0;
    }

    /* 编码任务已接管：BTstack 只从包队列取已编码包。 */
    if (s_enc_active) {
        if (context->codec_ready_to_send != 0U) {
            return 0;
        }
        lhdc_pkt_t *pkt = lhdc_pkt_peek();
        if (pkt == NULL) {
            return 0;
        }
        if (pkt->len == 0U || pkt->len > LHDC_PKT_DATA || pkt->frames == 0U) {
            /* 非法条目：出队丢弃，避免零长度包把发送泵永久卡在这一条。 */
            lhdc_pkt_pop();
            return 0;
        }
        context->codec_xfer_data     = pkt->data;
        context->codec_xfer_len      = pkt->len;
        context->codec_xfer_frames   = pkt->frames;
        context->codec_xfer_active   = 1U;
        context->codec_storage_count = pkt->len;
        context->codec_num_frames    = pkt->frames;
        context->rtp_timestamp       = pkt->ts;
    }
    /* 编码任务未运行（启动前/重建中/创建失败）：不要退回 BTstack 同步
       编码，避免把 BTstack 所在核心打满。 */
    return 0;
}

/* 流停止/重启：丢掉预编码包和暂存，恢复时从当前音频开始，不把
   SUSPEND 期间积累的旧包一次性灌给控制器。 */
static volatile bool s_rtp_marker_pending;

/* 启动排空：START 后链路可能只有 <190 包/s，生产的 200 帧/s 追不回来，
   slot 池会一直满并周期丢旧样本。发送率恢复到 200 包/s 后调用这里：
   丢掉启动积压的已编码包和 PCM slot，但保持 s_enc_ts/s_tx_seq 连续；
   下一包带 RTP marker，听感是一次有界跳变，而不是持续断音。 */
void codec_lhdc_resync_now(void)
{
    /* 编码任务持有 s_lhdc_lock 完成 PSRAM 包构建/发布；这里先拿同一把锁，
       再清空队列和暂存，避免 producer 在锁外写 payload 时被重置。 */
    if (s_lhdc_lock != NULL) xSemaphoreTake(s_lhdc_lock, portMAX_DELAY);
    taskENTER_CRITICAL(&s_pkt_mux);
    s_pkt_head  = 0U;
    s_pkt_tail  = 0U;
    s_pkt_count = 0U;
    taskEXIT_CRITICAL(&s_pkt_mux);
    if (s_enc_waiting_space) {
        s_enc_waiting_space = false;
        codec_lhdc_wake_encoder();
    }

    s_send_retries = 0U;
    s_send_retry_pending = false;
    media_tracker.codec_xfer_active   = 0U;
    media_tracker.codec_xfer_data     = NULL;
    media_tracker.codec_xfer_len      = 0U;
    media_tracker.codec_xfer_frames   = 0U;
    media_tracker.codec_storage_count = 0U;
    media_tracker.codec_num_frames    = 0U;
    media_tracker.codec_ready_to_send = 0U;
    s_rtp_marker_pending = true;

    uint8_t idx;
    while (audio_slot_pop(&idx))
    {
        audio_slot_release(idx);
    }
    if (s_lhdc_lock != NULL) xSemaphoreGive(s_lhdc_lock);
    ULOG_LITE("LHDC startup resync: pending packets/PCM dropped\n");
}

static void lhdc_flush(void)
{
    /* 与 encoder 的 PSRAM 包写入共用 s_lhdc_lock；保持同一 AVDTP 流的
       RTP 时间线/媒体序号连续，下一包打 RTP marker。 */
    if (s_lhdc_lock != NULL) xSemaphoreTake(s_lhdc_lock, portMAX_DELAY);
    s_send_retries = 0U;
    s_send_retry_pending = false;
    s_rtp_marker_pending = true;
    lhdc_pkt_reset(false);
    media_tracker.codec_xfer_active   = 0U;
    media_tracker.codec_xfer_data     = NULL;
    media_tracker.codec_xfer_len      = 0U;
    media_tracker.codec_xfer_frames   = 0U;
    media_tracker.codec_storage_count = 0U;
    media_tracker.codec_num_frames    = 0U;
    media_tracker.codec_ready_to_send = 0U;
    if (s_lhdc_lock != NULL) xSemaphoreGive(s_lhdc_lock);
}

static void lhdc_send(void) {
    const uint8_t num_frames = media_tracker.codec_num_frames;
    uint8_t *data = media_tracker.codec_xfer_active
                        ? media_tracker.codec_xfer_data
                        : &media_tracker.codec_storage[0];
    const uint16_t len = media_tracker.codec_xfer_active
                             ? media_tracker.codec_xfer_len
                             : media_tracker.codec_storage_count;

    const uint8_t marker = s_rtp_marker_pending ? 1U : 0U;
    const uint8_t rc = a2dp_source_stream_send_media_payload_rtp(
        media_tracker.avdtp_cid, media_tracker.local_seid, marker,
        media_tracker.rtp_timestamp, data, len);

    if (rc != 0U) {
        a2dp_source_note_send(rc);
        if (++s_send_retries <= LHDC_SEND_RETRY_MAX) {
            /* ACL 忙：包、时间戳和 ready 都保持不动，等到下一个
               audio_pump(5 ms) tick 由 fill 重新 request can-send-now。 */
            s_send_retry_pending = true;
            s_send_retry_at_us =
                esp_timer_get_time() + (int64_t)audio_timer_interval * 1000LL;
            return;
        }
        /* 连续失败：这一包不要了，时间戳照常前进，避免永久卡死。 */
        s_send_retries = 0U;
        s_send_retry_pending = false;
        media_tracker.rtp_timestamp +=
            (uint32_t)num_frames * lhdc_frame_samples;
        if (media_tracker.codec_xfer_active) {
            lhdc_pkt_pop();   /* 最终放弃才出队 */
        }
        lhdc_clear_xfer();
        return;
    }

    s_send_retries = 0U;
    s_send_retry_pending = false;
    s_rtp_marker_pending = false;
    a2dp_source_note_send(0U);
    media_tracker.rtp_timestamp += (uint32_t)num_frames * lhdc_frame_samples;
    if (media_tracker.codec_xfer_active) {
        lhdc_pkt_pop();       /* 发送成功才出队 */
    }
    lhdc_clear_xfer();
}

/* ---- offline throughput benchmark (console: lhdcbench rate bits index) --- */

typedef struct {
    uint32_t rate;
    uint8_t  bits;
    uint8_t  bitrate_inx;
} lhdc_bench_args_t;

static void lhdc_bench_task(void *arg)
{
    lhdc_bench_args_t *a = (lhdc_bench_args_t *)arg;
    const uint32_t rate = a->rate;
    const uint8_t  bits = a->bits;
    const uint8_t  inx  = a->bitrate_inx;
    free(a);

    HANDLE_LHDC_BT h = NULL;
    ULOG_LITE("LHDC bench: intfree before=%u largest=%u\n",
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    if (lhdcv5BT_get_handle(LHDC_VERSION_1, &h) != LHDC_FRET_SUCCESS || h == NULL) {
        ULOG_LITE("LHDC bench: get_handle failed\n");
        s_bench_active = false;
        vTaskDelete(NULL);
        return;
    }
    ULOG_LITE("LHDC bench: handle=%p intfree=%u psramfree=%u\n", (void *)h,
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    if (lhdcv5BT_init_encoder(h, rate, bits == 24U ? LHDCBT_SMPL_FMT_S24 : LHDCBT_SMPL_FMT_S16,
                              inx, LHDC_MTU_FOR_PACKING, LHDC_ENC_INTERVAL_10MS, 0) !=
        LHDC_FRET_SUCCESS) {
        ULOG_LITE("LHDC bench: init failed\n");
        lhdcv5BT_free_handle(h);
        s_bench_active = false;
        vTaskDelete(NULL);
        return;
    }

    uint32_t block = 0U;
    if (lhdcv5BT_get_block_Size(h, &block) != LHDC_FRET_SUCCESS ||
        block == 0U || block > LHDC_MAX_FRAME_SAMPLES) {
        ULOG_LITE("LHDC bench: bad block\n");
        lhdcv5BT_free_handle(h);
        s_bench_active = false;
        vTaskDelete(NULL);
        return;
    }

    const uint8_t bps = (bits == 24U) ? 3U : 2U;
    uint8_t *pcm = (uint8_t *)malloc(block * 2U * bps);
    uint8_t out[LHDC_PKT_MAX] __attribute__((aligned(4)));
    if (pcm == NULL) {
        ULOG_LITE("LHDC bench: pcm malloc failed\n");
        lhdcv5BT_free_handle(h);
        s_bench_active = false;
        vTaskDelete(NULL);
        return;
    }
    /* 200 frames = one second at every supported rate.  Regenerate the PCM
       with a moving phase for each frame: reusing one identical frame made
       the entropy coder look ~2x faster than real streaming data. */
    const uint32_t frames = 200U;
    uint32_t out_pkts = 0U, out_frames = 0U, out_total = 0U;
    int64_t dt = 0;
    for (uint32_t fi = 0U; fi < frames; ++fi) {
        for (uint32_t i = 0U; i < block; ++i) {
            const double t = (double)(fi * block + i) / (double)rate;
            const int32_t v = (int32_t)(0.30 * 8388607.0 *
                              sin(2.0 * 3.14159265358979 * 440.0 * t));
            if (bps == 3U) {
                pcm[i * 6U + 0U] = (uint8_t)(v & 0xFF);
                pcm[i * 6U + 1U] = (uint8_t)((v >> 8) & 0xFF);
                pcm[i * 6U + 2U] = (uint8_t)((v >> 16) & 0xFF);
                pcm[i * 6U + 3U] = pcm[i * 6U + 0U];
                pcm[i * 6U + 4U] = pcm[i * 6U + 1U];
                pcm[i * 6U + 5U] = pcm[i * 6U + 2U];
            } else {
                const int16_t v16 = (int16_t)(v >> 8);
                pcm[i * 4U + 0U] = (uint8_t)(v16 & 0xFF);
                pcm[i * 4U + 1U] = (uint8_t)((v16 >> 8) & 0xFF);
                pcm[i * 4U + 2U] = pcm[i * 4U + 0U];
                pcm[i * 4U + 3U] = pcm[i * 4U + 1U];
            }
        }

        uint32_t bytes = 0U, nframes = 0U;
        const int64_t t0 = esp_timer_get_time();
        const int32_t rc = lhdcv5BT_encode(h, pcm, block * 2U * bps,
                                           out, sizeof(out), &bytes, &nframes);
        dt += esp_timer_get_time() - t0;
        if (rc != LHDC_FRET_SUCCESS) {
            ULOG_LITE("LHDC bench: encode error %ld\n", (long)rc);
            break;
        }
        if (bytes > 0U) {
            ++out_pkts;
            out_frames += nframes;
            out_total  += bytes;
        }
    }
    ULOG_LITE("LHDC bench: %lu Hz / %u-bit / inx %u / block %lu -> %lu frames in %lld us, %lu pkts, %lu frame-out, %lu B (%.0f fps)\n",
           (unsigned long)rate, (unsigned)bits, (unsigned)inx, (unsigned long)block,
           (unsigned long)frames, (long long)dt, (unsigned long)out_pkts,
           (unsigned long)out_frames, (unsigned long)out_total,
           1000000.0 * (double)frames / (double)(dt ? dt : 1));
    ULOG_LITE("LHDC bench stack HWM: %u words\n",
           (unsigned)uxTaskGetStackHighWaterMark(NULL));

    free(pcm);
    lhdcv5BT_free_handle(h);
    s_bench_active = false;
    vTaskDelete(NULL);
}

bool codec_lhdc_bench(uint32_t rate, uint8_t bits, uint8_t bitrate_inx)
{
    if (rate != 44100U && rate != 48000U && rate != 96000U) {
        ULOG_LITE("LHDC bench: rate must be 44100/48000/96000\n");
        return false;
    }
    if (bits != 16U && bits != 24U) {
        ULOG_LITE("LHDC bench: bits must be 16/24\n");
        return false;
    }
    if (bitrate_inx > 8U) {
        ULOG_LITE("LHDC bench: bitrate index 0..8\n");
        return false;
    }
    SemaphoreHandle_t lock = s_lhdc_lock;
    if (lock != NULL) xSemaphoreTake(lock, portMAX_DELAY);
    const bool busy = (handleLHDC != NULL || s_enc_active || s_bench_active ||
                       cur_codec != CODEC_ID_NONE || check_is_streaming());
    if (!busy)
    {
        s_bench_active = true;
    }
    if (lock != NULL) xSemaphoreGive(lock);
    if (busy) {
        ULOG_LITE("LHDC bench: stream/bench active — disconnect first\n");
        return false;
    }
    lhdc_bench_args_t *a = (lhdc_bench_args_t *)malloc(sizeof(*a));
    if (a == NULL) {
        ULOG_LITE("LHDC bench: args malloc failed\n");
        if (lock != NULL) xSemaphoreTake(lock, portMAX_DELAY);
        s_bench_active = false;
        if (lock != NULL) xSemaphoreGive(lock);
        return false;
    }
    a->rate = rate;
    a->bits = bits;
    a->bitrate_inx = bitrate_inx;
    if (xTaskCreatePinnedToCore(lhdc_bench_task, "lhdc_bench", 32768, a, 5, NULL, 1) != pdPASS) {
        ULOG_LITE("LHDC bench: task create failed\n");
        free(a);
        if (lock != NULL) xSemaphoreTake(lock, portMAX_DELAY);
        s_bench_active = false;
        if (lock != NULL) xSemaphoreGive(lock);
        return false;
    }
    return true;
}

/* ---- ops ---------------------------------------------------------------- */

const codec_ops_t codec_lhdc_ops = {
    .id        = CODEC_ID_LHDC,
    .name      = "LHDC",
    .available = lhdc_available,
    .configure = lhdc_configure,
    .release   = lhdc_release,
    .fill      = lhdc_fill,
    .send      = lhdc_send,
    .flush     = lhdc_flush,
};
