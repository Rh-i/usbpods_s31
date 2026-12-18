/*
 * codec_ldac.c — Sony LDAC (vendor 0x012D, codec 0xAA) A2DP source codec.
 *
 * Encoder: libldacBT (3rd-party/ldacBT), SQ quality, 256-sample LSU.
 * Packet: [num_frames] byte + concatenated LDAC frames; RTP clock advances
 * by frames * LDACBT_ENC_LSU (sample count).
 */

#include <stdio.h>
#include <string.h>
#include <ldacBT.h>
#include <ldacBT_abr.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_timer.h"

#include "codec.h"
#include "codec_pkt_pool.h"
#include "../a2dp_engine.h"
#include "../btstack_avdtp_source.h"   /* AUDIO_SLOT_COUNT_* */
#include "device/usb/uac2.h"
#include "service/log/usbpods_log.h"
#include "service/settings/settings.h"
#include "service/settings/pair_slots.h"

#define A2DP_CODEC_VENDOR_ID_SONY 0x12d
#define A2DP_SONY_CODEC_LDAC      0xaa

#define LDAC_TX_OVERHEAD      18   /* LDACBT_TX_HEADER_SIZE (libldac internal) */
#define LDAC_PAYLOAD_HDR       1   /* our frame-count byte, prepended in send  */
#define LDAC_FALLBACK_PAYLOAD 656  /* used until the media MTU is known        */

/* libldac mtu that makes it pack at most (payload - our header) bytes */
static int ldac_mtu_for_payload(int payload){
    return payload - LDAC_PAYLOAD_HDR + LDAC_TX_OVERHEAD;
}

static HANDLE_LDAC_BT handleLDAC;
static HANDLE_LDAC_ABR handleABR;
static avdtp_stream_endpoint_t *stream_endpoint_ldac;
static bool have_ldac;
static uint8_t ldac_sink_rates;
static uint32_t s_abr_next_ms;

/* ---- core1 独立编码任务 + 已编码包队列 -------------------------------- */
/* 100 包约 530 ms（188 包/s），与 LHDC 统一使用共享 PSRAM 包池；100×908 B
   仍在 91,136 B 池容量内，不增加内部 RAM。 */
#define LDAC_PKT_QUEUE  100
#define LDAC_PKT_MAX    900
#define LDAC_SEND_RETRY_MAX 20U

typedef struct {
    uint16_t len;
    uint16_t frames;
    uint32_t ts;
    uint8_t  data[LDAC_PKT_MAX];
} ldac_pkt_t;

static ldac_pkt_t      *s_pktq;
static volatile uint8_t s_pkt_head;
static volatile uint8_t s_pkt_tail;
static volatile uint8_t s_pkt_count;
static portMUX_TYPE    s_pkt_mux = portMUX_INITIALIZER_UNLOCKED;

static TaskHandle_t      s_enc_task;
static SemaphoreHandle_t s_ldac_lock;

void codec_ldac_lock_init(void)
{
    if (s_ldac_lock == NULL)
    {
        s_ldac_lock = xSemaphoreCreateMutex();
    }
}
static volatile bool     s_enc_active;
static uint32_t          s_enc_ts;
static uint8_t           s_build[LDAC_PKT_MAX];
static uint16_t          s_build_len;
static uint16_t          s_build_frames;
static uint32_t          s_build_ts;
static uint8_t           s_enc_idle;
static volatile uint8_t  s_send_retries;
static volatile bool     s_send_retry_pending;
static volatile int64_t  s_send_retry_at_us;

static int ldac_rtp_samples_per_frame(void);
static void ldac_encoder_task(void *arg);
static void ldac_release(void);

/* libldac 的定点输出按 32-bit 字打包；RISC-V 不允许非对齐访问。
   codec_storage 前面要留 1 字节帧数头，不能直接让编码器写 +1 地址。
   这里用 4 字节对齐的临时 buffer，编码完再 memcpy。 */
static uint8_t s_ldac_out[1500] __attribute__((aligned(4)));

static uint8_t media_ldac_codec_capabilities[] = {
        0x2D, 0x1, 0x0, 0x0,
        0xAA, 0,
        0x3C,  // 0x20 (44100) | 0x10 (48000) | 0x08 (88200) | 0x04 (96000)
        0x01,
        0x1
};
static uint8_t local_stream_endpoint_ldac_media_codec_configuration[9];

typedef struct {
    int reconfigure;
    int channel_mode;
    int num_channels;
    int num_samples;
    int sampling_frequency;
    uint8_t pcm_bytes;   /* 2 = S16, 3 = S24 */
} avdtp_media_codec_configuration_ldac_t;
static avdtp_media_codec_configuration_ldac_t ldac_configuration;

static uint8_t ldac_pref_hz_code(void)
{
    pair_slot_audio_t cfg;
    const uint8_t slot = pair_slots_cur();
    if (slot != 0U && pair_slots_audio_get(slot, &cfg)) return cfg.ldac_hz;
    return 0U;
}

static uint8_t ldac_pref_bits_code(void)
{
    pair_slot_audio_t cfg;
    const uint8_t slot = pair_slots_cur();
    if (slot != 0U && pair_slots_audio_get(slot, &cfg)) return cfg.ldac_bits;
    return 0U;
}

static uint32_t ldac_hz_code_to_hz(uint8_t code)
{
    switch (code)
    {
        case 1: return 44100U;
        case 2: return 48000U;
        case 3: return 88200U;
        case 4: return 96000U;
        default: return 0U;
    }
}

static uint8_t ldac_hz_to_rate_bit(uint32_t hz)
{
    switch (hz)
    {
        case 44100U: return 0x20U;
        case 48000U: return 0x10U;
        case 88200U: return 0x08U;
        case 96000U: return 0x04U;
        default: return 0U;
    }
}

static void ldac_host_cap(uint32_t *rate, uint8_t *bits)
{
    /* 不做主机源流自适应：LDAC 理论上限 96k/24。 */
    *rate = 96000U;
    *bits = 24U;
}

static uint32_t ldac_highest_rate_le(uint32_t cap)
{
    if (cap == 0U || cap >= 96000U) return 96000U;
    if (cap >= 88200U) return 88200U;
    if (cap >= 48000U) return 48000U;
    if (cap >= 44100U) return 44100U;
    return 0U;
}

static uint8_t ldac_highest_bits_le(uint8_t cap)
{
    return (cap >= 24U) ? 24U : 16U;
}

static uint8_t ldac_expected_bits(void)
{
    uint32_t cap_rate;
    uint8_t  cap_bits;
    ldac_host_cap(&cap_rate, &cap_bits);
    const uint8_t pref = ldac_pref_bits_code();
    uint8_t bits = (pref != 0U) ? ((pref == 1U) ? 16U : 24U) : 24U;
    if (bits > cap_bits) bits = ldac_highest_bits_le(cap_bits);
    return bits;
}

static uint32_t ldac_choose_rate(uint8_t sink_rates)
{
    uint32_t cap_rate;
    uint8_t  cap_bits;
    ldac_host_cap(&cap_rate, &cap_bits);
    const uint8_t pref = ldac_pref_hz_code();

    if (pref != 0U)
    {
        uint32_t hz = ldac_hz_code_to_hz(pref);
        if (hz > cap_rate) hz = ldac_highest_rate_le(cap_rate);
        const uint8_t bit = ldac_hz_to_rate_bit(hz);
        return (bit != 0U && (sink_rates & bit) != 0U) ? hz : 0U;
    }

    if (cap_rate >= 96000U && (sink_rates & 0x04U)) return 96000U;
    if (cap_rate >= 88200U && (sink_rates & 0x08U)) return 88200U;
    if (cap_rate >= 48000U && (sink_rates & 0x10U)) return 48000U;
    if (cap_rate >= 44100U && (sink_rates & 0x20U)) return 44100U;
    return 0U;
}

static uint8_t ldac_choose_bits(void)
{
    return ldac_expected_bits();
}

static void ldac_update_capabilities(void)
{
    uint32_t cap_rate;
    uint8_t  cap_bits;
    ldac_host_cap(&cap_rate, &cap_bits);
    const uint8_t pref = ldac_pref_hz_code();

    uint8_t rate_byte = 0U;
    if (pref != 0U)
    {
        uint32_t hz = ldac_hz_code_to_hz(pref);
        if (hz > cap_rate) hz = ldac_highest_rate_le(cap_rate);
        rate_byte = ldac_hz_to_rate_bit(hz);
    }
    else
    {
        if (cap_rate >= 44100U) rate_byte |= 0x20U;
        if (cap_rate >= 48000U) rate_byte |= 0x10U;
        if (cap_rate >= 88200U) rate_byte |= 0x08U;
        if (cap_rate >= 96000U) rate_byte |= 0x04U;
    }
    media_ldac_codec_capabilities[6] = rate_byte;
}

/* ---- capability scan ---------------------------------------------------- */

void codec_ldac_note_capability(bool present, uint8_t sink_rates)
{
    have_ldac = present;
    ldac_sink_rates = present ? sink_rates : 0U;
}
static bool ldac_available(void){ return have_ldac; }

bool codec_ldac_matches(uint32_t vendor_id, uint16_t codec_id){
    return vendor_id == A2DP_CODEC_VENDOR_ID_SONY && codec_id == A2DP_SONY_CODEC_LDAC;
}

/* ---- quality (persisted: settings()->ldac_quality) ----------------------
   LDAC EQMIDs: HQ = 990 kbps, SQ = 660 (default), MQ = 330. Applied at
   encoder init, i.e. the next LDAC connection/stream setup. */

static int ldac_eqmid(void){
    switch (settings()->ldac_quality){
        case 1:  return LDACBT_EQMID_MQ;   /* 330 kbps */
        case 3:  return LDACBT_EQMID_HQ;   /* 990 kbps */
        case 4:  return LDACBT_EQMID_SQ;   /* ABR 起点，随后由 ldac_ABR_Proc 调整 */
        default: return LDACBT_EQMID_SQ;   /* 660 kbps (0/2 = zero-fill default) */
    }
}

int codec_ldac_setting_kbps(void){
    switch (settings()->ldac_quality){
        case 1:  return 330;
        case 3:  return 990;
        case 4:  return 0;                 /* 0 = AUTO/ABR */
        default: return 660;
    }
}

int codec_ldac_quality_kbps(void){
    return codec_ldac_setting_kbps();
}

/* EQMID -> kbps. The two middle entries are the unofficial rungs Sony's ABR
   governor used; the encoder can still report them, so keep the mapping
   complete even though only HQ/SQ/MQ are selectable here. */
static const int ldac_eqmid_kbps[] = { 990, 660, 330, 492, 396 };  /* by EQMID */

int codec_ldac_live_kbps(void){
    SemaphoreHandle_t lock = s_ldac_lock;
    if (lock != NULL) {
        xSemaphoreTake(lock, portMAX_DELAY);
    }
    int kbps = 0;
    if (s_enc_active && handleLDAC != NULL) {
        const int e = ldacBT_get_eqmid(handleLDAC);
        if (e >= 0 && e < (int)(sizeof(ldac_eqmid_kbps)/sizeof(ldac_eqmid_kbps[0]))) {
            kbps = ldac_eqmid_kbps[e];
        }
    }
    if (lock != NULL) {
        xSemaphoreGive(lock);
    }
    return kbps;
}

/* ---- live quality change (no replug) ------------------------------------
   The EQMID rides in every LDAC frame header, so ldacBT_set_eqmid() retunes
   a RUNNING stream and the sink just follows — the same mechanism Sony's own
   governor uses. The web/console only REQUEST a value; it is applied from
   the pump tick, i.e. the very context that owns the encoder (the fill/
   encode call sites are serialized with it), so no lock is needed and there
   is never a set in flight against an encode. Requests while nothing is
   streaming are dropped — encoder init reads the setting anyway. */
static volatile uint8_t ldac_pending_quality;   /* 0 = nothing requested */

void codec_ldac_request_quality(uint8_t q){
    if (q >= 1 && q <= 4) ldac_pending_quality = q;
}

void codec_ldac_tick(void){
    if (s_enc_active) {
        return;   /* 质量/ABR 由编码任务处理 */
    }
    uint8_t q = ldac_pending_quality;
    if (q != 0) {
        ldac_pending_quality = 0;
        if (handleLDAC != NULL) {
            if (ldacBT_set_eqmid(handleLDAC, ldac_eqmid()) == 0)
                ULOG_LITE("LDAC quality: %s — applied live\n",
                       (codec_ldac_setting_kbps() == 0) ? "AUTO" :
                       (codec_ldac_setting_kbps() == 330) ? "330 kbps" :
                       (codec_ldac_setting_kbps() == 990) ? "990 kbps" : "660 kbps");
            else
                ULOG_LITE("LDAC quality: live retune refused (%d) — applies at the next connection\n",
                       ldacBT_get_error_code(handleLDAC));
        }
    }

    /* ABR: 根据发送队列深度自动在 990/660/492/396/330 之间调整。 */
    if (settings()->ldac_quality == 4U && handleLDAC != NULL && handleABR != NULL) {
        const uint32_t now = btstack_run_loop_get_time_ms();
        if ((int32_t)(now - s_abr_next_ms) >= 0) {
            unsigned depth = audio_slot_ready_count();
            if (media_tracker.codec_ready_to_send != 0U) {
                ++depth;
            }
            const int eq = ldac_ABR_Proc(handleLDAC, handleABR, depth, 1U);
            (void)eq;
            s_abr_next_ms = now + 100U;
        }
    }
}

/* ---- helpers ------------------------------------------------------------ */

static int convert_ldac_sampling_frequency(uint8_t frequency_bitmap) {
    switch (frequency_bitmap) {
        case 0x20: return 44100;
        case 0x10: return 48000;
        case 0x08: return 88200;
        case 0x04: return 96000;
        default:
            ULOG_LITE("invalid ldac sampling frequency %d\n", frequency_bitmap);
            return 0;
    }
}

/* ---- negotiation -------------------------------------------------------- */

static uint8_t ldac_configure(void){
    ldac_update_capabilities();
    int ladc_num = -1;
    if (num_remote_seps == 0){
        ULOG_LITE("Remote Stream Endpoints not discovered yet, please discover stream endpoints first\n");
        return 1;
    }
    for (int i = 0; i < num_remote_seps; i++){
        if (codec_ldac_matches(remote_seps[i].vendor_id, remote_seps[i].codec_id)){
            PLOG("found LDAC!!! Remote Stream Endpoints ID is %d\n", i);
            selected_remote_sep_index = i;
            ladc_num = i;
            break;
        }
    }
    if (ladc_num < 0){
        ULOG_LITE("not found LDAC!!!\n");
        return 1;
    }

    avdtp_media_codec_type_t codec_type = remote_seps[ladc_num].sep.capabilities.media_codec.media_codec_type;
    if (codec_type != AVDTP_CODEC_NON_A2DP) {
        ULOG_LITE("LDAC codec unmatch!!!\n");
        return 1;
    }

    // - LDAC endpoint (create ONCE — recreating leaked an endpoint-pool slot
    //   per connect until the btstack_assert fired; the other codecs guard)
    if (stream_endpoint_ldac == NULL) {
        stream_endpoint_ldac = a2dp_source_create_stream_endpoint(AVDTP_AUDIO, AVDTP_CODEC_NON_A2DP, (uint8_t *) media_ldac_codec_capabilities, sizeof(media_ldac_codec_capabilities), (uint8_t*) local_stream_endpoint_ldac_media_codec_configuration, sizeof(local_stream_endpoint_ldac_media_codec_configuration));
        if (stream_endpoint_ldac == NULL) {
            ULOG_ERR("LDAC: stream endpoint pool exhausted\n");
            return ERROR_CODE_MEMORY_CAPACITY_EXCEEDED;
        }
        btstack_assert(stream_endpoint_ldac != NULL);
        stream_endpoint_ldac->media_codec_configuration_info = local_stream_endpoint_ldac_media_codec_configuration;
        stream_endpoint_ldac->media_codec_configuration_len  = sizeof(local_stream_endpoint_ldac_media_codec_configuration);
        avdtp_source_register_delay_reporting_category(avdtp_local_seid(stream_endpoint_ldac));
    }

    sc.local_stream_endpoint = stream_endpoint_ldac;
    media_tracker.local_seid  = avdtp_local_seid(sc.local_stream_endpoint);
    media_tracker.remote_seid = remote_seps[ladc_num].sep.seid;

    sc.local_stream_endpoint->remote_configuration_bitmap = store_bit16(sc.local_stream_endpoint->remote_configuration_bitmap, AVDTP_MEDIA_CODEC, 1);
    sc.local_stream_endpoint->remote_configuration.media_codec.media_type = AVDTP_AUDIO;
    sc.local_stream_endpoint->remote_configuration.media_codec.media_codec_type = codec_type;

    media_codec_config_data[0] = 0x2D;
    media_codec_config_data[1] = 0x1;
    media_codec_config_data[2] = 0x0;
    media_codec_config_data[3] = 0x0;  // A2DP_LDAC_VENDOR_ID 0x0000012D
    media_codec_config_data[4] = 0xAA;
    media_codec_config_data[5] = 0x0;  // A2DP_LDAC_CODEC_ID 0x00AA
    /* 采样率不超过 TUI 报告的 USB 源上限；未手动选择时取 sink 支持的最高值。 */
    const uint32_t ldac_rate = ldac_choose_rate(ldac_sink_rates);
    if (ldac_rate == 0U) {
        ULOG_LITE("LDAC: no usable rate for sink 0x%02x\n", ldac_sink_rates);
        return 1;
    }
    media_codec_config_data[6] = ldac_hz_to_rate_bit(ldac_rate);
    ldac_configuration.pcm_bytes = (ldac_choose_bits() == 24U) ? 3U : 2U;
    media_codec_config_data[7] = 0x01; // A2DP_LDAC_CHANNEL_MODE_STEREO
    media_codec_config_len = 8;

    avdtp_capabilities_t new_configuration;
    new_configuration.media_codec.media_type = AVDTP_AUDIO;
    new_configuration.media_codec.media_codec_type = remote_seps[selected_remote_sep_index].sep.capabilities.media_codec.media_codec_type;
    new_configuration.media_codec.media_codec_information_len = media_codec_config_len;
    new_configuration.media_codec.media_codec_information = media_codec_config_data;
    int status = avdtp_source_set_configuration(media_tracker.avdtp_cid, media_tracker.local_seid, media_tracker.remote_seid, 1 << AVDTP_MEDIA_CODEC, new_configuration);

    ULOG_LITE("Set LADC Connection Result is %d\n", status);
    return (uint8_t)status;
}

/* ---- configuration accepted -> encoder init ----------------------------- */

void codec_ldac_on_configuration(const uint8_t *packet){
    const uint8_t *codec_info =
        a2dp_subevent_signaling_media_codec_other_configuration_get_media_codec_information(packet);

    ldac_configuration.reconfigure = a2dp_subevent_signaling_media_codec_other_configuration_get_reconfigure(packet);
    ldac_configuration.sampling_frequency = convert_ldac_sampling_frequency(codec_info[6]);
    ldac_configuration.channel_mode = codec_info[7];
    ldac_configuration.num_channels = 2;
    /* 位深在 configure 阶段按用户设置/USB 上限确定，A2DP 配置里没有位深字段。 */

    ULOG_LITE("A2DP Source: Received LDAC configuration! Sampling frequency: %d, %u-bit, channel mode: %d channels: %d\n",
            ldac_configuration.sampling_frequency,
            (unsigned)(ldac_configuration.pcm_bytes * 8U),
            ldac_configuration.channel_mode, ldac_configuration.num_channels);

    s_enc_active = false;
    codec_ldac_lock_init();
    SemaphoreHandle_t lock = s_ldac_lock;
    if (lock != NULL) {
        xSemaphoreTake(lock, portMAX_DELAY);
    }

    /* 已经拿到 s_ldac_lock：旧 encoder task 不可能还在 encode/pop，
       因此可以安全地切换 handle 和格式。 */
    if (handleLDAC != NULL) {
        ldacBT_free_handle(handleLDAC);
        handleLDAC = NULL;
    }
    handleLDAC = ldacBT_get_handle();
    if (handleLDAC == NULL) {
        ULOG_LITE("Failed to get LDAC handle\n");
        if (s_ldac_lock != NULL) xSemaphoreGive(s_ldac_lock);
        return;
    }

    int mtu = ldac_mtu_for_payload(LDAC_FALLBACK_PAYLOAD);
    const LDACBT_SMPL_FMT_T ldac_fmt =
        (ldac_configuration.pcm_bytes == 3U) ? LDACBT_SMPL_FMT_S24 : LDACBT_SMPL_FMT_S16;
    if (ldacBT_init_handle_encode(handleLDAC, mtu, ldac_eqmid(), ldac_configuration.channel_mode,
                ldac_fmt, ldac_configuration.sampling_frequency) == -1) {
        ULOG_LITE("Couldn't initialize LDAC encoder: %d\n", ldacBT_get_error_code(handleLDAC));
        ldacBT_free_handle(handleLDAC);
        handleLDAC = NULL;
        if (s_ldac_lock != NULL) xSemaphoreGive(s_ldac_lock);
        return;
    }
    if (handleABR == NULL) {
        handleABR = ldac_ABR_get_handle();
    }
    if (handleABR != NULL) {
        (void)ldac_ABR_Init(handleABR, 100U);
        s_abr_next_ms = 0U;
    }

    s_pktq = (ldac_pkt_t *)codec_pkt_pool_acquire(
        CODEC_PKT_OWNER_LDAC, sizeof(ldac_pkt_t) * (size_t)LDAC_PKT_QUEUE);
    if (s_pktq == NULL) {
        ULOG_ERR("LDAC: packet pool busy — aborting setup\n");
        ldacBT_free_handle(handleLDAC);
        handleLDAC = NULL;
        if (s_ldac_lock != NULL) xSemaphoreGive(s_ldac_lock);
        return;
    }
    taskENTER_CRITICAL(&s_pkt_mux);
    s_pkt_head = 0;
    s_pkt_tail = 0;
    s_pkt_count = 0;
    taskEXIT_CRITICAL(&s_pkt_mux);
    s_build_len = 0U;
    s_build_frames = 0U;
    s_enc_ts = 0U;
    s_enc_idle = 0U;
    s_send_retries = 0U;
    s_send_retry_pending = false;

    if (s_enc_task == NULL) {
        if (xTaskCreatePinnedToCore(ldac_encoder_task, "ldac_enc", 4096, NULL, 6,
                                    &s_enc_task, 1) != pdPASS) {
            s_enc_task = NULL;
            ULOG_ERR("LDAC: encoder task create failed\n");
            codec_pkt_pool_release(CODEC_PKT_OWNER_LDAC);
            s_pktq = NULL;
            ldacBT_free_handle(handleLDAC);
            handleLDAC = NULL;
            if (s_ldac_lock != NULL) xSemaphoreGive(s_ldac_lock);
            return;
        }
    }
    if (s_ldac_lock != NULL) {
        xSemaphoreGive(s_ldac_lock);
    }

    audio_timer_interval = 1;
    set_current_sample_rate(ldac_configuration.sampling_frequency);
    usb_audio_request_format((uint32_t)ldac_configuration.sampling_frequency,
                             (ldac_configuration.pcm_bytes == 3U) ? 24U : 16U);
    ULOG_LITE("current LDAC sampling rate is %d \n", get_current_sample_rate());

    /* 每 slot 128 sample/ch；位深跟随 USB 16/24-bit。 */
    if (!audio_slot_queue_configure_bytes(LDACBT_ENC_LSU, AUDIO_SLOT_COUNT_LDAC,
                                          ldac_configuration.pcm_bytes)) {
        ULOG_ERR("LDAC: slot arena allocation failed — aborting setup\n");
        ldac_release();
        return;
    }

    cur_codec = CODEC_ID_LDAC;

    avdtp_source_open_stream(media_tracker.avdtp_cid, media_tracker.local_seid, media_tracker.remote_seid);
}

/* ---- lifecycle ---------------------------------------------------------- */

static void ldac_release(void){
    s_enc_active = false;
    if (s_ldac_lock != NULL) {
        xSemaphoreTake(s_ldac_lock, portMAX_DELAY);
    }
    /* 先删除编码任务，再释放句柄；任务在锁内完成 encode/release，
       不会带着 LEASED slot 被删除。 */
    if (s_enc_task != NULL)
    {
        ULOG_LITE("ldac_enc stack HWM: %u\n",
                  (unsigned)uxTaskGetStackHighWaterMark(s_enc_task));
        vTaskDelete(s_enc_task);
        s_enc_task = NULL;
    }
    if (handleABR != NULL) {
        ldac_ABR_free_handle(handleABR);
        handleABR = NULL;
    }
    if (handleLDAC != NULL) {
        ldacBT_free_handle(handleLDAC);
        handleLDAC = NULL;
    }
    if (s_ldac_lock != NULL) {
        xSemaphoreGive(s_ldac_lock);
    }
    taskENTER_CRITICAL(&s_pkt_mux);
    s_pkt_head = 0;
    s_pkt_tail = 0;
    s_pkt_count = 0;
    taskEXIT_CRITICAL(&s_pkt_mux);
    s_build_len = 0;
    s_build_frames = 0;
    s_send_retries = 0U;
    s_send_retry_pending = false;
    codec_pkt_pool_release(CODEC_PKT_OWNER_LDAC);
    s_pktq = NULL;
}

/* ---- 已编码包队列 + core1 编码任务 ------------------------------------- */

/* 调用方（BTstack fill）只读取队首指针，拷贝 payload 在自旋锁外完成；
   producer 只在 count < QUEUE 时写 head，因此 tail 槽在 consume 前不会被覆盖。 */
static ldac_pkt_t *ldac_pkt_peek(void)
{
    ldac_pkt_t *pkt = NULL;
    taskENTER_CRITICAL(&s_pkt_mux);
    if (s_pktq != NULL && s_pkt_count > 0U) {
        pkt = &s_pktq[s_pkt_tail];
    }
    taskEXIT_CRITICAL(&s_pkt_mux);
    return pkt;
}

static void ldac_pkt_consume(void)
{
    taskENTER_CRITICAL(&s_pkt_mux);
    if (s_pkt_count > 0U) {
        s_pkt_tail = (uint8_t)((s_pkt_tail + 1U) % LDAC_PKT_QUEUE);
        --s_pkt_count;
    }
    taskEXIT_CRITICAL(&s_pkt_mux);
}

static void ldac_flush_build(void)
{
    if (s_build_len <= 1U || s_build_frames == 0U) {
        s_build_len = 0U;
        s_build_frames = 0U;
        return;
    }

    s_build[0] = (uint8_t)s_build_frames;

    /* 单生产者/单消费者 PSRAM 队列：payload/metadata 先在锁外写入 head 槽，
       再用自旋锁发布 head/count。编码任务持有 s_ldac_lock，flush/config
       持同一把锁，因此 reset 不会与 payload 写入并发。 */
    if (s_pktq != NULL && s_pkt_count < LDAC_PKT_QUEUE) {
        const uint8_t head = s_pkt_head;
        ldac_pkt_t *pkt = &s_pktq[head];
        pkt->len = s_build_len;
        pkt->frames = s_build_frames;
        pkt->ts = s_build_ts;
        memcpy(pkt->data, s_build, s_build_len);
        __sync_synchronize();
        taskENTER_CRITICAL(&s_pkt_mux);
        if (s_pktq != NULL && s_pkt_count < LDAC_PKT_QUEUE) {
            s_pkt_head = (uint8_t)((head + 1U) % LDAC_PKT_QUEUE);
            ++s_pkt_count;
        }
        taskEXIT_CRITICAL(&s_pkt_mux);
    }

    s_enc_ts += (uint32_t)s_build_frames * (uint32_t)ldac_rtp_samples_per_frame();
    s_build_len = 0U;
    s_build_frames = 0U;
}

static void ldac_encoder_task(void *arg)
{
    (void)arg;

    for (;;) {
        if (!s_enc_active || handleLDAC == NULL || !check_is_streaming()) {
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }

        if (s_pkt_count >= LDAC_PKT_QUEUE) {
            vTaskDelay(1);
            continue;
        }

        if (s_ldac_lock != NULL) {
            xSemaphoreTake(s_ldac_lock, portMAX_DELAY);
        }
        if (!s_enc_active || handleLDAC == NULL || !check_is_streaming()) {
            if (s_ldac_lock != NULL) {
                xSemaphoreGive(s_ldac_lock);
            }
            vTaskDelay(1);
            continue;
        }

        uint8_t q = ldac_pending_quality;
        if (q != 0U) {
            ldac_pending_quality = 0U;
            (void)ldacBT_set_eqmid(handleLDAC, ldac_eqmid());
        }
        if (settings()->ldac_quality == 4U && handleABR != NULL) {
            const uint32_t now = btstack_run_loop_get_time_ms();
            if ((int32_t)(now - s_abr_next_ms) >= 0) {
                unsigned depth = audio_slot_ready_count();
                if (s_pkt_count > 0U) {
                    depth += s_pkt_count;
                }
                (void)ldac_ABR_Proc(handleLDAC, handleABR, depth, 1U);
                s_abr_next_ms = now + 100U;
            }
        }

        uint8_t slot_idx;
        if (!audio_slot_pop(&slot_idx)) {
            if (s_build_len > 1U) {
                if (++s_enc_idle >= 3U) {
                    ldac_flush_build();
                    s_enc_idle = 0U;
                }
            }
            if (s_ldac_lock != NULL) {
                xSemaphoreGive(s_ldac_lock);
            }
            vTaskDelay(1);
            continue;
        }
        s_enc_idle = 0U;

        int consumed = 0;
        int encoded = 0;
        int frames = 0;
        const int rc = ldacBT_encode(handleLDAC, audio_slot_data_bytes(slot_idx),
                                     &consumed, s_ldac_out, &encoded, &frames);
        audio_slot_release(slot_idx);

        if (rc == 0 && encoded > 0) {
            const int max_payload =
                (media_tracker.max_media_payload_size > 0 && media_tracker.max_media_payload_size <= 1024)
                    ? media_tracker.max_media_payload_size : 883;

            if (s_build_len == 0U) {
                s_build_len = 1U;
                s_build_frames = 0U;
                s_build_ts = s_enc_ts;
            }
            if ((int)s_build_len + encoded > max_payload ||
                (uint32_t)s_build_len + (uint32_t)encoded > sizeof(s_build)) {
                ldac_flush_build();
                s_build_len = 1U;
                s_build_frames = 0U;
                s_build_ts = s_enc_ts;
            }
            memcpy(&s_build[s_build_len], s_ldac_out, (size_t)encoded);
            s_build_len = (uint16_t)(s_build_len + encoded);
            s_build_frames = (uint16_t)(s_build_frames + frames);

            if ((int)s_build_len + 1 + encoded > max_payload) {
                ldac_flush_build();
            }
        }
        if (s_ldac_lock != NULL) {
            xSemaphoreGive(s_ldac_lock);
        }
    }
}

/* ---- streaming ---------------------------------------------------------- */

static int ldac_fill(a2dp_media_sending_context_t *context) {
    if (s_send_retry_pending) {
        if (esp_timer_get_time() >= s_send_retry_at_us) {
            s_send_retry_pending = false;
            context->codec_ready_to_send = 0U;
        }
        return 0;
    }
    int          total_samples_read                = 0;
    unsigned int num_audio_samples_per_ldac_buffer = LDACBT_ENC_LSU;
    int          consumed;
    int          encoded;
    int          frames;
    int          total_frames = 0;
    int          last_frame_size = 0;
    uint16_t     count = 0;

    /* core1 编码任务已接管：BTstack 只从包队列取已编码包。 */
    if (s_enc_active) {
        if (context->codec_ready_to_send != 0U) {
            return 0;
        }
        ldac_pkt_t *pkt = ldac_pkt_peek();
        if (pkt == NULL) {
            return 0;
        }
        const uint16_t len = pkt->len;
        if (len == 0U || len > sizeof(context->codec_storage)) {
            ldac_pkt_consume();
            return 0;
        }
        /* payload 拷贝在自旋锁外做：LHDC 风格零拷贝队列的 tail 槽在
           consume 前不会被生产者覆盖。 */
        const uint16_t frames = pkt->frames;
        const uint32_t ts = pkt->ts;
        memcpy(context->codec_storage, pkt->data, len);
        ldac_pkt_consume();
        context->codec_storage_count = len;
        context->codec_num_frames = frames;
        context->rtp_timestamp = ts;
        return 0;
    }

    /* 上一包还在等 CAN_SEND 时不能再编码，否则会把多个 LDAC 包
       拼进同一个 codec_storage，超过 MTU 后耳机只解出单声道/断链。 */
    if (context->codec_ready_to_send != 0U) {
        return 0;
    }

    const int max_payload =
        (context->max_media_payload_size > 0 && context->max_media_payload_size <= 1024)
            ? context->max_media_payload_size : 883;

    /* 尽量把多个 LDAC 帧打进一个 A2DP 包：96k/990 下每帧约 330 B，
       一包 2 帧可把包率从 ~375/s 降到 ~188/s，避开控制器/空口包率上限。 */
    while (context->samples_ready >= num_audio_samples_per_ldac_buffer) {
        if (count > 0U && (int)count + 1 + last_frame_size > max_payload) {
            break;
        }

        uint8_t slot_idx;
        if (!audio_slot_pop(&slot_idx)) {
            break;
        }

        encoded = 0;
        frames  = 0;
        if (ldacBT_encode(handleLDAC, audio_slot_data_bytes(slot_idx), &consumed,
                          s_ldac_out, &encoded, &frames) != 0) {
            ULOG_LITE("LDAC encoding error: %d\n", ldacBT_get_error_code(handleLDAC));
            audio_slot_release(slot_idx);
            break;
        }
        consumed = consumed / ((int)ldac_configuration.pcm_bytes * ldac_configuration.num_channels);
        total_samples_read += consumed;
        context->samples_ready -= consumed;

        if (encoded > 0) {
            if (count == 0U) {
                count = 1U; /* 1 字节帧数头 */
            }
            if ((int)count + encoded > max_payload ||
                (uint32_t)count + (uint32_t)encoded > sizeof(context->codec_storage)) {
                ULOG_LITE("LDAC: payload overflow (%u + %d > %d)\n",
                       (unsigned)count, encoded, max_payload);
                audio_slot_release(slot_idx);
                break;
            }
            memcpy(&context->codec_storage[count], s_ldac_out, (size_t)encoded);
            count = (uint16_t)(count + encoded);
            total_frames += frames;
            last_frame_size = encoded;
        }

        audio_slot_release(slot_idx);
    }

    if (count > 0U) {
        context->codec_storage_count = count;
        context->codec_num_frames = (uint16_t)total_frames;
    }

    return total_samples_read;
}

static uint32_t s_ldac_dbg_tx;

static int ldac_rtp_samples_per_frame(void)
{
    /* 44.1/48k: 128 samples/frame；88.2/96k: 256 samples/frame。 */
    return (ldac_configuration.sampling_frequency >= 88200) ? 256 : 128;
}

static void ldac_send(void) {
    /* 防御：没有编码帧就不要发只有头的空包。 */
    if (media_tracker.codec_num_frames == 0U ||
        media_tracker.codec_storage_count <= 1U) {
        media_tracker.codec_storage_count = 0;
        media_tracker.codec_ready_to_send = 0;
        media_tracker.codec_num_frames = 0;
        return;
    }

    uint8_t num_frames = media_tracker.codec_num_frames;
    media_tracker.codec_storage[0] = num_frames; // frames in first byte

    const int rc = a2dp_source_stream_send_media_payload_rtp(
        media_tracker.avdtp_cid, media_tracker.local_seid, 0, media_tracker.rtp_timestamp,
        &media_tracker.codec_storage[0], media_tracker.codec_storage_count);
    a2dp_source_note_send((uint8_t)rc);

    if (s_ldac_dbg_tx < 12U) {
        if (rc == 0) {
            ULOG_FULL("LDAC tx frames=%u len=%u ts=%lu\n",
                   (unsigned)num_frames,
                   (unsigned)media_tracker.codec_storage_count,
                   (unsigned long)media_tracker.rtp_timestamp);
            ++s_ldac_dbg_tx;
        } else {
            ULOG_ERR("LDAC send failed rc=%d len=%u\n", rc,
                   (unsigned)media_tracker.codec_storage_count);
            ++s_ldac_dbg_tx;
        }
    }

    if (rc != 0) {
        if (++s_send_retries <= LDAC_SEND_RETRY_MAX) {
            /* ACL 忙：保留已编码包和 RTP 时间戳，2 ms 后 fill 重新
               请求 can-send-now 重试，不再静默丢整包。 */
            s_send_retry_pending = true;
            s_send_retry_at_us = esp_timer_get_time() + 2000;
            return;
        }
        s_send_retries = 0U;
        s_send_retry_pending = false;
    } else {
        s_send_retries = 0U;
        s_send_retry_pending = false;
    }

    media_tracker.rtp_timestamp += num_frames * ldac_rtp_samples_per_frame();

    media_tracker.codec_storage_count = 0;
    media_tracker.codec_ready_to_send = 0;
    media_tracker.codec_num_frames = 0;
}

static void ldac_flush(void)
{
    if (s_ldac_lock != NULL) {
        xSemaphoreTake(s_ldac_lock, portMAX_DELAY);
    }
    taskENTER_CRITICAL(&s_pkt_mux);
    s_pkt_head = 0;
    s_pkt_tail = 0;
    s_pkt_count = 0;
    taskEXIT_CRITICAL(&s_pkt_mux);
    s_build_len = 0U;
    s_build_frames = 0U;
    s_enc_idle = 0U;
    s_send_retries = 0U;
    s_send_retry_pending = false;
    media_tracker.codec_xfer_active   = 0U;
    media_tracker.codec_xfer_data     = NULL;
    media_tracker.codec_xfer_len      = 0U;
    media_tracker.codec_xfer_frames   = 0U;
    media_tracker.codec_storage_count = 0U;
    media_tracker.codec_num_frames    = 0U;
    media_tracker.codec_ready_to_send = 0U;
    if (s_ldac_lock != NULL) {
        xSemaphoreGive(s_ldac_lock);
    }
}

/* The media MTU only exists once the media channel is open, and the encoder
   is configured from the config-accepted event before that. Re-derive the
   packing budget here; nothing has been encoded yet, so a re-init is free. */
void codec_ldac_on_media_open(void){
    if (cur_codec != CODEC_ID_LDAC || handleLDAC == NULL) return;

    s_enc_active = false;
    if (s_ldac_lock != NULL) {
        xSemaphoreTake(s_ldac_lock, portMAX_DELAY);
    }
    if (handleLDAC == NULL) {
        if (s_ldac_lock != NULL) xSemaphoreGive(s_ldac_lock);
        return;
    }

    int payload = avdtp_max_media_payload_size(media_tracker.avdtp_cid, media_tracker.local_seid);
    if (payload < 160 || payload > 1024) payload = LDAC_FALLBACK_PAYLOAD;

    if (payload != LDAC_FALLBACK_PAYLOAD) {
        const LDACBT_SMPL_FMT_T fmt =
            (ldac_configuration.pcm_bytes == 3U) ? LDACBT_SMPL_FMT_S24 : LDACBT_SMPL_FMT_S16;
        if (ldacBT_init_handle_encode(handleLDAC, ldac_mtu_for_payload(payload), ldac_eqmid(),
                                      ldac_configuration.channel_mode, fmt,
                                      ldac_configuration.sampling_frequency) == -1) {
            ULOG_LITE("LDAC: re-init for %d B payload failed (%d) — keeping the safe packing\n",
                   payload, ldacBT_get_error_code(handleLDAC));
        } else {
            ULOG_LITE("LDAC: media MTU known — packing for %d B payload\n", payload);
        }
    }

    taskENTER_CRITICAL(&s_pkt_mux);
    s_pkt_head = 0;
    s_pkt_tail = 0;
    s_pkt_count = 0;
    taskEXIT_CRITICAL(&s_pkt_mux);
    s_build_len = 0;
    s_build_frames = 0;
    s_enc_ts = 0;
    s_enc_idle = 0;
    s_send_retries = 0U;
    s_send_retry_pending = false;
    media_tracker.codec_xfer_active   = 0U;
    media_tracker.codec_xfer_data     = NULL;
    media_tracker.codec_xfer_len      = 0U;
    media_tracker.codec_xfer_frames   = 0U;
    media_tracker.codec_storage_count = 0U;
    media_tracker.codec_num_frames    = 0U;
    media_tracker.codec_ready_to_send = 0U;
    s_enc_active = (s_enc_task != NULL && handleLDAC != NULL);
    if (!s_enc_active) {
        ULOG_ERR("LDAC: encoder unavailable after media open\n");
    }
    if (s_ldac_lock != NULL) {
        xSemaphoreGive(s_ldac_lock);
    }
}

/* ---- ops ---------------------------------------------------------------- */

const codec_ops_t codec_ldac_ops = {
    .id        = CODEC_ID_LDAC,
    .name      = "LDAC",
    .available = ldac_available,
    .configure = ldac_configure,
    .release   = ldac_release,
    .fill      = ldac_fill,
    .send      = ldac_send,
    .flush     = ldac_flush,
};
