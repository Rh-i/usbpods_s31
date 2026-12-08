/*
 * codec_lhdc.c — Savitech LHDC V5 (vendor 0x053A, codec 0x4C35) A2DP source.
 *
 * Encoder: the Rust lhdcv5 crate (third_party/lhdcv5, no_std port, staticlib)
 * behind its C wrapper lhdcv5BT_enc.c.  One encode call consumes exactly one
 * 5 ms frame (240/480/960 samples at 48/96/192 k); the wrapper's internal
 * circular buffer flushes a complete multi-frame payload when enough frames
 * have accumulated.  We prepend the 2-byte LHDC media header
 * [frames<<2|latency][seq] and ship it as one RTP payload.
 *
 * Capability layout (11-byte media_codec_information, after NON_A2DP):
 *   [0..3] vendor 3A 05 00 00   [4..5] codec 35 4C
 *   [6] rates: 0x20=44.1k 0x10=48k 0x04=96k 0x01=192k
 *   [7] bit fmt 0x04=16/0x02=24/0x01=32 | max-BR bits(0x30) | min-BR (0xC0)
 *   [8] version 0x01 = V1 | 0x10 = 5 ms frame
 *   [9] features (JAS/AR/META/LL/LLESS*) — none supported here
 *   [10] LLESS raw flag
 *
 * The pipeline rate is the USB rate when the sink supports it exactly;
 * otherwise an integer divider (192→96/48, 96→48, 88.2/176.4→44.1) keeps the
 * existing slot downsampler correct.  LHDC has no resampler of its own.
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
#include "../a2dp_engine.h"
#include "../btstack_avdtp_source.h"
#include "device/usb/uac2.h"
#include "service/log/usbpods_log.h"
#include "service/mode/bt_core_mode.h"
#include "service/settings/settings.h"
#include "service/settings/pair_slots.h"

#define LHDC_VENDOR_ID  0x0000053A
#define LHDC_CODEC_ID   0x4C35

#define LHDC_DEFAULT_FRAME_SAMPLES 240   /* 5 ms at 48/44.1 k */
#define LHDC_MAX_FRAME_SAMPLES     960   /* 5 ms at 192 k     */

/* payload prefix: [hdr][seq] — hdr = frame_count << 2 | latency(2 bits) */
#define LHDC_HDR_BYTES     2
#define LHDC_LATENCY_BITS  0x00       /* low-latency hint; buds only display it */

/* Wrapper packs frames up to this; keep below max_media_payload_size minus
   our 2-byte prefix.  900 kbps / 5 ms = 562 B, so high-rate streams use one
   frame per packet and still fit. */
#define LHDC_MTU_FOR_PACKING 656   /* 1000 kbps / 5 ms = 625 B + 2 B header */

static HANDLE_LHDC_BT handleLHDC;
static avdtp_stream_endpoint_t *stream_endpoint_lhdc;
static bool    have_lhdc;
static uint8_t remote_caps[11];       /* sink's capability bytes (see layout) */
static uint8_t lhdc_seq;              /* packet sequence for the media header */

/* Negotiated stream shape, filled by lhdc_configure() and confirmed by
   codec_lhdc_on_configuration(). */
static uint32_t lhdc_frame_samples = LHDC_DEFAULT_FRAME_SAMPLES;
static uint32_t lhdc_rate_hz       = 48000U;
static uint8_t  lhdc_slot_bytes    = 2U;   /* 2 = S16, 3 = S24 */

static bool lhdc_high_mode(void)
{
    return bt_core_mode_is_high(bt_core_mode_load());
}

static uint8_t lhdc_pref_hz_code(void)
{
    pair_slot_audio_t cfg;
    const uint8_t slot = pair_slots_cur();
    if (slot != 0U && pair_slots_audio_get(slot, &cfg)) return cfg.lhdc_hz;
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
    switch (code)
    {
        case 1: return 44100U;
        case 2: return 48000U;
        case 3: return 96000U;
        case 4: return 192000U;
        default: return 0U;
    }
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
    /* 不做主机源流自适应：LHDC 理论上限 192k/24。 */
    *rate = 192000U;
    *bits = 24U;
}

static uint32_t lhdc_highest_rate_le(uint32_t cap)
{
    if (cap == 0U || cap >= 192000U) return 192000U;
    if (cap >= 96000U) return 96000U;
    if (cap >= 48000U) return 48000U;
    if (cap >= 44100U) return 44100U;
    return 0U;
}

static uint8_t lhdc_highest_bits_le(uint8_t cap)
{
    return (cap >= 24U) ? 24U : 16U;
}

static uint32_t lhdc_expected_hz(void)
{
    uint32_t cap_rate;
    uint8_t  cap_bits;
    lhdc_host_cap(&cap_rate, &cap_bits);
    const uint8_t pref = lhdc_pref_hz_code();
    uint32_t hz = (pref != 0U) ? lhdc_hz_code_to_hz(pref) :
                  (lhdc_high_mode() ? 192000U : 0U);
    if (hz != 0U && hz > cap_rate) hz = lhdc_highest_rate_le(cap_rate);
    if (hz == 0U && lhdc_high_mode()) hz = lhdc_highest_rate_le(cap_rate);
    return hz;
}

static uint8_t lhdc_expected_bits(void)
{
    uint32_t cap_rate;
    uint8_t  cap_bits;
    lhdc_host_cap(&cap_rate, &cap_bits);
    const uint8_t pref = lhdc_pref_bits_code();
    uint8_t bits = (pref != 0U) ? lhdc_bits_code_to_bits(pref) :
                   (lhdc_high_mode() ? 24U : 0U);
    if (bits != 0U && bits > cap_bits) bits = lhdc_highest_bits_le(cap_bits);
    if (bits == 0U && lhdc_high_mode()) bits = lhdc_highest_bits_le(cap_bits);
    return bits;
}


/* ---- core1 独立编码任务 + 已编码包队列 --------------------------------
 * 192k/900kbps 的 FFT 在 BTstack 任务里会把 CPU 跑满并饿死 HCI，USB
 * slot 随之溢出。编码固定在 core1，Controller/BTstack 固定在 core0，
 * BTstack 只从包队列取包发送。 */
#define LHDC_PKT_QUEUE  8
#define LHDC_PKT_MAX    1200

typedef struct {
    uint16_t len;
    uint16_t frames;
    uint32_t ts;
    uint8_t  data[LHDC_PKT_MAX];
} lhdc_pkt_t;

static lhdc_pkt_t       s_pktq[LHDC_PKT_QUEUE];
static volatile uint8_t s_pkt_head;
static volatile uint8_t s_pkt_tail;
static volatile uint8_t s_pkt_count;
static portMUX_TYPE     s_pkt_mux = portMUX_INITIALIZER_UNLOCKED;

static TaskHandle_t      s_enc_task;
static SemaphoreHandle_t s_lhdc_lock;
static volatile bool     s_enc_active;
static uint8_t           s_enc_core = 1U;   /* 当前任务所在核心（1=与 BTstack 同核） */
static uint32_t          s_enc_ts;
static uint8_t           s_tx_seq;

static void lhdc_pkt_reset(void);
static void lhdc_encoder_task(void *arg);
static void lhdc_move_encoder_task(uint8_t core, UBaseType_t prio);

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
    (void)rate;
    switch (settings()->lhdc_rate)
    {
        case 1:  return 3;    /* 256 kbps */
        case 2:  return 5;    /* 400 kbps */
        case 3:  return 6;    /* 500 kbps */
        case 5:  return 8;    /* 1000 kbps */
        case 4:
        default: return 7;    /* auto / 900 kbps */
    }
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
    /* LHDC 192k 的全部码率固定 CPU0；96k/48k（含 900/1000）与
       Controller/BTstack 同在 CPU1。
       采样率变化需要重连并在 on_configuration 重建；这里兜底处理
       核心不一致的情况（任务不能热迁移，只能停-删-重建，handle 不变）。 */
    if (s_enc_task != NULL) {
        const bool isolate = (lhdc_rate_hz >= 192000U);
        const uint8_t want_core = isolate ? 0U : 1U;
        if (s_enc_core != want_core) {
            lhdc_move_encoder_task(want_core, isolate ? 8U : 6U);
        }
    }
    if (s_enc_active) {
        return;   /* 编码任务拥有 handle，由它在空闲时应用 */
    }
    uint8_t r = lhdc_pending_rate;
    if (r == 0) return;
    lhdc_pending_rate = 0;
    if (handleLHDC == NULL) return;      /* not streaming: init reads the setting */
    if (s_lhdc_lock != NULL) xSemaphoreTake(s_lhdc_lock, portMAX_DELAY);
    const bool ok = lhdcv5BT_set_bitrate(handleLHDC, lhdc_bitrate_index_for(lhdc_rate_hz)) ==
                    LHDC_FRET_SUCCESS;
    if (s_lhdc_lock != NULL) xSemaphoreGive(s_lhdc_lock);
    if (ok)
        ULOG_LITE("LHDC bitrate: %d kbps — applied live\n", codec_lhdc_setting_kbps());
    else
        ULOG_LITE("LHDC bitrate: live retune refused — applies at the next connection\n");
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
    0x35,                             /* rates: 44.1 + 48 + 96 + 192 k */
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
    if (b & 0x20U) return 44100U;
    if (b & 0x10U) return 48000U;
    if (b & 0x04U) return 96000U;
    if (b & 0x01U) return 192000U;
    return 0U;
}

static uint8_t lhdc_hz_to_rate_bit(uint32_t hz){
    switch (hz){
        case 44100: return 0x20;
        case 48000: return 0x10;
        case 96000: return 0x04;
        case 192000:return 0x01;
        default:    return 0;
    }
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
    uint8_t rate_byte = 0U;
    if (pref_hz != 0U)
    {
        uint32_t hz = lhdc_hz_code_to_hz(pref_hz);
        if (hz > cap_rate) hz = lhdc_highest_rate_le(cap_rate);
        rate_byte = lhdc_hz_to_rate_bit(hz);
    }
    else
    {
        if (cap_rate >= 44100U) rate_byte |= 0x20U;
        if (cap_rate >= 48000U) rate_byte |= 0x10U;
        if (cap_rate >= 96000U) rate_byte |= 0x04U;
        if (cap_rate >= 192000U) rate_byte |= 0x01U;
    }

    uint8_t fmt_byte = 0U;
    if (pref_bits != 0U)
    {
        uint8_t bits = lhdc_bits_code_to_bits(pref_bits);
        if (bits > cap_bits) bits = lhdc_highest_bits_le(cap_bits);
        fmt_byte = (bits == 24U) ? 0x02U : 0x04U;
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
   最高值。统一模式后不再要求 192k；只支持 96/48/44.1 的 LHDC 耳机
   也能正常连接。 */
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

    if (max_hz >= 192000U && (sink_rates & 0x01U)) return 192000U;
    if (max_hz >= 96000U && (sink_rates & 0x04U)) return 96000U;
    if (max_hz >= 48000U && (sink_rates & 0x10U)) return 48000U;
    if (max_hz >= 44100U && (sink_rates & 0x20U)) return 44100U;
    return 0U;
}

static uint8_t lhdc_choose_bits(uint8_t sink_fmt)
{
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

    const uint32_t rate = lhdc_choose_rate(remote_caps[6]);
    const uint8_t  bits = lhdc_choose_bits(remote_caps[7]);
    if (rate == 0U || bits == 0U) {
        ULOG_LITE("LHDC: sink rates 0x%02x fmt 0x%02x — no usable rate/depth, skipping\n",
               remote_caps[6], remote_caps[7]);
        return ERROR_CODE_UNSUPPORTED_FEATURE_OR_PARAMETER_VALUE;
    }

    lhdc_rate_hz       = rate;
    lhdc_slot_bytes    = (bits == 24U) ? 3U : 2U;
    lhdc_frame_samples = (rate >= 192000U) ? 960U :
                         (rate >= 96000U)  ? 480U : 240U;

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

/* ---- core1 encoder queue helpers ---------------------------------------- */

static uint8_t s_enc_out[LHDC_PKT_MAX] __attribute__((aligned(4)));

static void lhdc_pkt_reset(void)
{
    taskENTER_CRITICAL(&s_pkt_mux);
    s_pkt_head  = 0U;
    s_pkt_tail  = 0U;
    s_pkt_count = 0U;
    taskEXIT_CRITICAL(&s_pkt_mux);
    s_enc_ts = 0U;
    s_tx_seq = 0U;
}

/* 直接把队首包的 payload 复制到目标缓冲区并出队：避免先把整个
   lhdc_pkt_t（1.2 KB）拷到栈上再拷一次。CPU1 的 BTstack 上下文
   每个包少一次 memcpy。 */
static bool lhdc_pkt_take(uint8_t *dst, uint16_t cap,
                          uint16_t *out_len, uint8_t *out_frames, uint32_t *out_ts)
{
    bool ok = false;
    taskENTER_CRITICAL(&s_pkt_mux);
    if (s_pkt_count > 0U) {
        lhdc_pkt_t *p = &s_pktq[s_pkt_tail];
        const uint16_t len = p->len;
        if (len > 0U && len <= cap) {
            memcpy(dst, p->data, len);
            *out_len    = len;
            *out_frames = p->frames;
            *out_ts     = p->ts;
            ok = true;
        }
        s_pkt_tail = (uint8_t)((s_pkt_tail + 1U) % LHDC_PKT_QUEUE);
        --s_pkt_count;
    }
    taskEXIT_CRITICAL(&s_pkt_mux);
    return ok;
}

static void lhdc_encoder_task(void *arg)
{
    (void)arg;

    for (;;) {
        /* 只在 A2DP 真正 STREAMING 时编码。SUSPEND/暂停期间继续编码会把
           旧 PCM 灌满包队列，恢复时集中爆发，CPU1 瞬间打满并卡一下。 */
        if (!s_enc_active || handleLHDC == NULL || !check_is_streaming()) {
            /* 2 ms: stream start 后尽快醒来，避免第一包额外延迟 5 ms；
               空闲时 500 次/秒的轮询开销可以忽略。 */
            vTaskDelay(pdMS_TO_TICKS(2));
            continue;
        }
        if (s_pkt_count >= LHDC_PKT_QUEUE) {
            vTaskDelay(1);
            continue;
        }

        /* 运行中改码率：只有拥有 handle 的任务可以动 encoder。 */
        if (lhdc_pending_rate != 0U) {
            lhdc_pending_rate = 0U;
            if (s_lhdc_lock != NULL) xSemaphoreTake(s_lhdc_lock, portMAX_DELAY);
            (void)lhdcv5BT_set_bitrate(handleLHDC, lhdc_bitrate_index_for(lhdc_rate_hz));
            if (s_lhdc_lock != NULL) xSemaphoreGive(s_lhdc_lock);
        }

        uint8_t slot_idx;
        if (!audio_slot_pop(&slot_idx)) {
            vTaskDelay(1);
            continue;
        }

        uint32_t out_bytes = 0U, out_frames = 0U;
        if (s_lhdc_lock != NULL) xSemaphoreTake(s_lhdc_lock, portMAX_DELAY);
        if (!s_enc_active || handleLHDC == NULL) {
            if (s_lhdc_lock != NULL) xSemaphoreGive(s_lhdc_lock);
            audio_slot_release(slot_idx);
            continue;
        }
        /* Use the handle/format protected by the same lock as configuration. */
        const uint32_t pcm_bytes = lhdc_frame_samples * 2U * lhdc_slot_bytes;
        const int32_t rc = lhdcv5BT_encode(handleLHDC,
                audio_slot_data_bytes(slot_idx), pcm_bytes,
                s_enc_out, sizeof(s_enc_out), &out_bytes, &out_frames);
        if (s_lhdc_lock != NULL) xSemaphoreGive(s_lhdc_lock);
        audio_slot_release(slot_idx);

        if (rc != LHDC_FRET_SUCCESS || out_bytes == 0U || out_frames == 0U) {
            continue;
        }
        if (out_bytes + LHDC_HDR_BYTES > LHDC_PKT_MAX || out_frames > 63U) {
            ULOG_LITE("LHDC: packet too large (%lu B, %lu frames)\n",
                   (unsigned long)out_bytes, (unsigned long)out_frames);
            continue;
        }

        taskENTER_CRITICAL(&s_pkt_mux);
        if (s_pkt_count < LHDC_PKT_QUEUE) {
            lhdc_pkt_t *pkt = &s_pktq[s_pkt_head];
            pkt->data[0] = (uint8_t)((out_frames << 2) | LHDC_LATENCY_BITS);
            pkt->data[1] = s_tx_seq++;
            memcpy(&pkt->data[LHDC_HDR_BYTES], s_enc_out, out_bytes);
            pkt->len    = (uint16_t)(out_bytes + LHDC_HDR_BYTES);
            pkt->frames = (uint16_t)out_frames;
            pkt->ts     = s_enc_ts;
            s_enc_ts   += out_frames * lhdc_frame_samples;
            s_pkt_head  = (uint8_t)((s_pkt_head + 1U) % LHDC_PKT_QUEUE);
            ++s_pkt_count;
        }
        taskEXIT_CRITICAL(&s_pkt_mux);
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
        ULOG_LITE("LHDC: configuration has no usable rate (0x%02x) — ignoring\n", codec_info[6]);
        return;
    }
    /* 以对端最终接受的配置为准：configure 可能已经按 sink 能力向下
       回退到 96k/16，不能再拿槽位里的 192k/24 首选项做严格比较。 */
    ULOG_LITE("A2DP Source: Received LHDC V5 configuration! rate 0x%02x fmt 0x%02x ver 0x%02x\n",
           codec_info[6], codec_info[7], codec_info[8]);

    /* Stop the old core1 task before touching the handle.  The mutex makes
       the free wait for an encode already in flight. */
    s_enc_active = false;
    vTaskDelay(pdMS_TO_TICKS(5));
    if (s_lhdc_lock == NULL) {
        s_lhdc_lock = xSemaphoreCreateMutex();
    }
    if (s_lhdc_lock != NULL) {
        xSemaphoreTake(s_lhdc_lock, portMAX_DELAY);
    }
    /* 任务已停且持有锁，才允许切换帧长/位深；避免旧 slot 用新参数编码。 */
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
    if (s_lhdc_lock != NULL) {
        xSemaphoreGive(s_lhdc_lock);
    }

    uint32_t kbps = 0;
    lhdcv5BT_get_bitrate(handleLHDC, &kbps);
    ULOG_LITE("LHDC V5 setup complete! rate=%lu, %u-bit, block=%lu, bitrate index %u (%lu kbps), 5 ms frames\n",
           (unsigned long)rate, (unsigned)bits, (unsigned long)block,
           (unsigned)lhdc_bitrate_index_for(rate), (unsigned long)kbps);
    ULOG_LITE("LHDC init stack HWM: %u words\n",
           (unsigned)uxTaskGetStackHighWaterMark(NULL));

    lhdc_seq = 0;
    lhdc_pkt_reset();

    /* 调度分组（按协商后的实际格式自动选择，无需重启/模式）：
       - LHDC @192k（16/24bit，所有码率）：编码任务放 CPU0，优先级 8
         （高于 USB/控制台），单独占一个核。Controller、BTstack 与其他
         编码都在 CPU1。
       - LHDC 96k/48k（含 900/1000）：编码器与 Controller、BTstack
         同在 CPU1；CPU0 只留业务任务。
       核心变化时重建任务；同核复用。 */
    const bool isolate = (rate >= 192000U);
    const uint8_t want_core = isolate ? 0U : 1U;
    const UBaseType_t want_prio = isolate ? 8U : 6U;

    if (s_enc_task != NULL && s_enc_core != want_core) {
        s_enc_active = false;
        vTaskDelay(pdMS_TO_TICKS(5));
        if (s_lhdc_lock != NULL) {
            xSemaphoreTake(s_lhdc_lock, portMAX_DELAY);
        }
        vTaskDelete(s_enc_task);
        s_enc_task = NULL;
        if (s_lhdc_lock != NULL) {
            xSemaphoreGive(s_lhdc_lock);
        }
    }
    if (s_enc_task == NULL) {
        if (xTaskCreatePinnedToCore(lhdc_encoder_task, "lhdc_enc", 16384, NULL,
                                    want_prio, &s_enc_task, want_core) != pdPASS) {
            s_enc_task = NULL;
        } else {
            s_enc_core = want_core;
            ULOG_LITE("LHDC: encoder task on CPU%u prio %u (%s)\n",
                   (unsigned)want_core, (unsigned)want_prio,
                   isolate ? "LHDC 192k isolated" : "normal group");
        }
    }
    if (s_enc_task == NULL) {
        ULOG_LITE("LHDC: encoder task create failed — synchronous fallback\n");
    }

    set_current_sample_rate((int)rate);
    /* 5 ms frames: 2 ms pump at 44.1/48/96, 1 ms when the encoder is hot. */
    /* LHDC 帧长固定 5 ms（44.1/48/96/192 都是），2 ms 泵足够覆盖
       200 包/s；1 ms 泵只会让 BTstack 在 CPU1 上多做无用的定时器
       唤醒。can-send-now 里已有发完立刻补包的快路径。 */
    audio_timer_interval = 2;
    /* 96k/192k slots are large; the arena clamps this to what fits (48 KB). */
    audio_slot_queue_configure_bytes((uint16_t)block, (rate >= 96000U) ? 16U : 32U,
                                     lhdc_slot_bytes);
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
    vTaskDelay(pdMS_TO_TICKS(5));
    if (s_lhdc_lock != NULL)
    {
        xSemaphoreTake(s_lhdc_lock, portMAX_DELAY);
    }
    if (s_enc_task != NULL)
    {
        vTaskDelete(s_enc_task);
        s_enc_task = NULL;
    }
    if (s_lhdc_lock != NULL)
    {
        xSemaphoreGive(s_lhdc_lock);
    }
    if (xTaskCreatePinnedToCore(lhdc_encoder_task, "lhdc_enc", 16384, NULL,
                                prio, &s_enc_task, core) == pdPASS)
    {
        s_enc_core = core;
        s_enc_active = was_active;
        ULOG_LITE("LHDC: encoder moved to CPU%u prio %u\n",
               (unsigned)core, (unsigned)prio);
    }
    else
    {
        s_enc_task = NULL;
        ULOG_ERR("LHDC: encoder task move failed\n");
    }
}

/* ---- lifecycle ---------------------------------------------------------- */

static void lhdc_release(void){
    s_enc_active = false;
    vTaskDelay(pdMS_TO_TICKS(5));
    if (s_lhdc_lock != NULL) {
        xSemaphoreTake(s_lhdc_lock, portMAX_DELAY);
    }
    if (s_enc_task != NULL)
    {
        vTaskDelete(s_enc_task);
        s_enc_task = NULL;
    }
    if (handleLHDC != NULL) {
        lhdcv5BT_free_handle(handleLHDC);
        handleLHDC = NULL;
    }
    if (s_lhdc_lock != NULL) {
        xSemaphoreGive(s_lhdc_lock);
    }
    lhdc_pkt_reset();
}

int codec_lhdc_live_kbps(void){
    if (handleLHDC == NULL) return 0;
    uint32_t kbps = 0;
    if (s_lhdc_lock != NULL) xSemaphoreTake(s_lhdc_lock, portMAX_DELAY);
    const int32_t rc = lhdcv5BT_get_bitrate(handleLHDC, &kbps);
    if (s_lhdc_lock != NULL) xSemaphoreGive(s_lhdc_lock);
    if (rc != LHDC_FRET_SUCCESS) return 0;
    return (int) kbps;
}

/* ---- streaming ---------------------------------------------------------- */

static int lhdc_fill(a2dp_media_sending_context_t *context) {
    int total_samples_read = 0;
    if (handleLHDC == NULL) return 0;

    /* core1 编码任务已接管：BTstack 只从包队列取已编码包。 */
    if (s_enc_active) {
        if (context->codec_ready_to_send != 0U) {
            return 0;
        }
        uint16_t len = 0U;
        uint8_t  frames = 0U;
        uint32_t ts = 0U;
        if (!lhdc_pkt_take(context->codec_storage, sizeof(context->codec_storage),
                           &len, &frames, &ts)) {
            return 0;
        }
        context->codec_storage_count = len;
        context->codec_num_frames    = frames;
        context->rtp_timestamp       = ts;
        return 0;
    }

    /* one staged packet at a time: once the wrapper flushes a payload into
       codec_storage (after the 2-byte header slot), stop encoding until it
       has been sent — LDAC-style single-packet staging */
    while (context->samples_ready >= lhdc_frame_samples &&
           context->codec_storage_count == 0) {

        uint8_t slot_idx;
        if (!audio_slot_pop(&slot_idx)) break;

        uint32_t out_bytes = 0, out_frames = 0;
        const uint32_t pcm_bytes = lhdc_frame_samples * 2U * lhdc_slot_bytes;
        int32_t rc = lhdcv5BT_encode(handleLHDC,
                audio_slot_data_bytes(slot_idx),
                pcm_bytes,
                &context->codec_storage[LHDC_HDR_BYTES],
                sizeof(context->codec_storage) - LHDC_HDR_BYTES,
                &out_bytes, &out_frames);

        audio_slot_release(slot_idx);

        if (rc != LHDC_FRET_SUCCESS) {
            ULOG_LITE("LHDC encode error %ld\n", (long) rc);
            break;
        }
        total_samples_read       += (int)lhdc_frame_samples;
        context->samples_ready   -= lhdc_frame_samples;

        if (out_bytes > 0) {           /* wrapper flushed a full packet */
            context->codec_storage[0] = (uint8_t)((out_frames << 2) | LHDC_LATENCY_BITS);
            context->codec_storage[1] = lhdc_seq++;
            context->codec_storage_count = (uint16_t)(out_bytes + LHDC_HDR_BYTES);
            context->codec_num_frames    = (uint8_t) out_frames;
        }
    }
    return total_samples_read;
}

/* 流停止/重启：丢掉预编码包和暂存，恢复时从当前音频开始，不把
   SUSPEND 期间积累的旧包一次性灌给控制器。 */
static void lhdc_flush(void)
{
    lhdc_pkt_reset();
    media_tracker.codec_xfer_active   = 0U;
    media_tracker.codec_xfer_data     = NULL;
    media_tracker.codec_xfer_len      = 0U;
    media_tracker.codec_xfer_frames   = 0U;
    media_tracker.codec_storage_count = 0U;
    media_tracker.codec_num_frames    = 0U;
    media_tracker.codec_ready_to_send = 0U;
}

static void lhdc_send(void) {
    uint8_t num_frames = media_tracker.codec_num_frames;

    src_tx_pkts++;
    a2dp_source_stream_send_media_payload_rtp(media_tracker.avdtp_cid,
        media_tracker.local_seid, 0, media_tracker.rtp_timestamp,
        &media_tracker.codec_storage[0], media_tracker.codec_storage_count);
    media_tracker.rtp_timestamp += (uint32_t) num_frames * lhdc_frame_samples;

    media_tracker.codec_storage_count = 0;
    media_tracker.codec_ready_to_send = 0;
    media_tracker.codec_num_frames = 0;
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
        vTaskDelete(NULL);
        return;
    }

    uint32_t block = 0U;
    if (lhdcv5BT_get_block_Size(h, &block) != LHDC_FRET_SUCCESS ||
        block == 0U || block > LHDC_MAX_FRAME_SAMPLES) {
        ULOG_LITE("LHDC bench: bad block\n");
        lhdcv5BT_free_handle(h);
        vTaskDelete(NULL);
        return;
    }

    const uint8_t bps = (bits == 24U) ? 3U : 2U;
    uint8_t *pcm = (uint8_t *)malloc(block * 2U * bps);
    uint8_t out[LHDC_PKT_MAX] __attribute__((aligned(4)));
    if (pcm == NULL) {
        ULOG_LITE("LHDC bench: pcm malloc failed\n");
        lhdcv5BT_free_handle(h);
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
    vTaskDelete(NULL);
}

void codec_lhdc_bench(uint32_t rate, uint8_t bits, uint8_t bitrate_inx)
{
    if (handleLHDC != NULL || s_enc_active) {
        ULOG_LITE("LHDC bench: stream active — disconnect first\n");
        return;
    }
    if (rate != 44100U && rate != 48000U && rate != 96000U && rate != 192000U) {
        ULOG_LITE("LHDC bench: rate must be 44100/48000/96000/192000\n");
        return;
    }
    if (bits != 16U && bits != 24U) {
        ULOG_LITE("LHDC bench: bits must be 16/24\n");
        return;
    }
    lhdc_bench_args_t *a = (lhdc_bench_args_t *)malloc(sizeof(*a));
    if (a == NULL) {
        ULOG_LITE("LHDC bench: args malloc failed\n");
        return;
    }
    a->rate = rate;
    a->bits = bits;
    a->bitrate_inx = (bitrate_inx <= 8U) ? bitrate_inx : 5U;
    if (xTaskCreatePinnedToCore(lhdc_bench_task, "lhdc_bench", 32768, a, 5, NULL, 1) != pdPASS) {
        ULOG_LITE("LHDC bench: task create failed\n");
        free(a);
    }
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
