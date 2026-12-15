#include "a2dp_internal.h"
#include "a2dp_engine.h"
#include "btstack_avdtp_source.h"
#include "codec/codec.h"
#include "device/usb/uac2.h"
#include "service/system/audio_trace.h"
#include "usbpods_asrc.h"

#include "btstack.h"
#include "btstack_run_loop.h"

static btstack_timer_source_t s_audio_timer;
static uint32_t               s_last_pump_ms;
static uint32_t               s_credit_remainder;
static uint32_t               s_credit_rate;
static bool                   s_silence_active;
static uint32_t               s_last_heartbeat_ms;
static uint32_t               s_tx_last_pkts;
static uint32_t               s_tx_last_progress_ms;

/* LHDC 启动期发送率跟踪：START 后链路要几秒才稳定到 200 包/s。
   连续 3 个 200 ms 窗口达到 >=198 包/s 时，排空启动积压的 PCM/包。 */
static bool     s_startup_track;
static uint32_t s_startup_t0_ms;
static uint32_t s_startup_last_ms;
static uint32_t s_startup_last_tx;
static uint32_t s_startup_last_push;
static uint32_t s_startup_last_trim_ms;
static uint8_t  s_startup_good;
static uint8_t  s_startup_trims;

#define LHDC_STARTUP_TRIM_MAX        3U
#define LHDC_STARTUP_TRIM_COOLDOWN   3000U

static void flush_codec_packets(void)
{
    const codec_ops_t *ops = codec_by_id(cur_codec);
    if (ops != NULL && ops->flush != NULL)
    {
        ops->flush();
    }
}

/* 主机暂停/关闭 USB alt 后继续喂编码静音，避免耳机 A2DP sink 空载
   触发 AVRCP release 风暴（WF-1000XM4/MIRAGE 实测都会）。
   最大声道帧为 96k/5ms=480，缓冲按此分块并循环拆分任意 frames。 */
static void push_silence(uint32_t frames)
{
    static const int16_t  z16[2U * 480U] = {0};
    static const uint8_t  z24[6U * 480U] = {0};
    while (frames > 0U)
    {
        const uint16_t n = (frames > 480U) ? 480U : (uint16_t)frames;
        if (audio_slot_is_24bit())
        {
            audio_slot_push_samples_s24(z24, n);
        }
        else
        {
            audio_slot_push_samples(z16, n);
        }
        frames -= n;
    }
}

static void audio_pump(btstack_timer_source_t *ts)
{
    const uint32_t now = btstack_run_loop_get_time_ms();
    uint32_t       elapsed = now - s_last_pump_ms;
    if (elapsed > 100U)
    {
        elapsed = 100U;
    }
    s_last_pump_ms = now;

    const uint32_t rate = (uint32_t)get_current_sample_rate();
    if (rate != s_credit_rate)
    {
        s_credit_rate      = rate;
        s_credit_remainder = 0U;
    }
    const uint64_t credit = (uint64_t)elapsed * rate + s_credit_remainder;
    const uint32_t add = (uint32_t)(credit / 1000U);
    s_credit_remainder = (uint32_t)(credit % 1000U);
    const uint32_t max_credit = rate / 10U; /* 100 ms 上限 */
    media_tracker.samples_ready += add;
    if (media_tracker.samples_ready > max_credit)
    {
        media_tracker.samples_ready = max_credit;
    }

    /* 主机没有 USB PCM（暂停/alt 关闭）时继续供静音，保持 A2DP 有包。
       注意主机暂停时 UAC2 alt 可能仍开着，所以用 PCM 空闲时间判断。 */
    const bool pcm_idle = (!usb_audio_is_streaming() ||
                           a2dp_source_usb_pcm_idle_ms() > 20U);
    if (s_streaming && pcm_idle && rate != 0U)
    {
        if (!s_silence_active)
        {
            s_silence_active = true;
            audio_trace_add(AUDIO_TRACE_SILENCE_ON, 0U, rate, 0U);
        }
        push_silence(add);
    }
    else if (s_silence_active)
    {
        s_silence_active = false;
        audio_trace_add(AUDIO_TRACE_SILENCE_OFF, 0U, rate, 0U);
    }

    if (now - s_last_heartbeat_ms >= 1000U)
    {
        s_last_heartbeat_ms = now;
        audio_trace_add(AUDIO_TRACE_HEARTBEAT,
                        (uint16_t)audio_slot_ready_count(),
                        a2dp_source_tx_packets(),
                        a2dp_source_push_drops());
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

    /* ready 与 storage 不一致时自动纠正，避免 flush/发送失败竞态把
       发送泵永久留在“有 ready 但没有 CAN_SEND 请求”的状态。 */
    if (media_tracker.codec_ready_to_send != 0U &&
        media_tracker.codec_storage_count == 0U)
    {
        media_tracker.codec_ready_to_send = 0U;
    }
    if (media_tracker.codec_storage_count > 0U && media_tracker.codec_ready_to_send == 0U)
    {
        media_tracker.codec_ready_to_send = 1U;
        const uint8_t req_rc =
            a2dp_source_stream_endpoint_request_can_send_now(media_tracker.avdtp_cid,
                                                             media_tracker.local_seid);
        if (req_rc != 0U)
        {
            /* 请求失败（如媒体 L2CAP CID 已失效）：不要留 ready=1 卡死，
               下一拍重试；长时间失败由连接层断开重拨。 */
            media_tracker.codec_ready_to_send = 0U;
            static uint32_t s_last_reqerr_trace_ms;
            if (now - s_last_reqerr_trace_ms >= 500U)
            {
                s_last_reqerr_trace_ms = now;
                audio_trace_add(AUDIO_TRACE_SEND_FAIL,
                                (uint16_t)(0x40U | cur_codec), req_rc, 0U);
            }
        }
    }
    else if (media_tracker.codec_ready_to_send != 0U && s_streaming)
    {
        /* TX 看门狗：CAN_SEND_NOW 丢失/被 BTstack 状态机吞掉或链路 credit
           耗尽时，ready 可能一直为 1 而泵不再请求。100 ms 无发送进展就重新
           请求一次，恢复发送并留下 trace 便于定位。 */
        const uint32_t tx_now = a2dp_source_tx_packets();
        if (tx_now != s_tx_last_pkts)
        {
            s_tx_last_pkts        = tx_now;
            s_tx_last_progress_ms = now;
        }
        else if ((now - s_tx_last_progress_ms) > 100U)
        {
            static uint32_t s_last_wd_trace_ms;
            const uint32_t stalled_ms = now - s_tx_last_progress_ms;
            if (now - s_last_wd_trace_ms >= 500U)
            {
                s_last_wd_trace_ms = now;
                audio_trace_add(AUDIO_TRACE_SEND_FAIL,
                                (uint16_t)(0x80U | cur_codec),
                                stalled_ms, media_tracker.codec_storage_count);
            }
            const uint8_t req_rc =
                a2dp_source_stream_endpoint_request_can_send_now(media_tracker.avdtp_cid,
                                                                 media_tracker.local_seid);
            s_tx_last_progress_ms = now;
            if (req_rc != 0U)
            {
                media_tracker.codec_ready_to_send = 0U;
            }
        }
    }
    else
    {
        s_tx_last_pkts        = a2dp_source_tx_packets();
        s_tx_last_progress_ms = now;
    }

    if (s_startup_track && s_streaming && cur_codec == CODEC_ID_LHDC)
    {
        const uint32_t now_ms = btstack_run_loop_get_time_ms();
        if (now_ms - s_startup_t0_ms > 30000U ||
            s_startup_trims >= LHDC_STARTUP_TRIM_MAX)
        {
            s_startup_track = false;
        }
        else if (s_startup_trims > 0U &&
                 now_ms - s_startup_last_trim_ms < LHDC_STARTUP_TRIM_COOLDOWN)
        {
            /* 刚排空过：重置窗口，避免把 trim 造成的空档当成低速率。 */
            s_startup_last_tx = a2dp_source_tx_packets();
            s_startup_last_push = a2dp_source_push_drops();
            s_startup_last_ms = now_ms;
            s_startup_good = 0;
        }
        else if (now_ms - s_startup_last_ms >= 200U)
        {
            const uint32_t tx = a2dp_source_tx_packets();
            const uint32_t push = a2dp_source_push_drops();
            const uint32_t elapsed = now_ms - s_startup_last_ms;
            const uint32_t rate = ((tx - s_startup_last_tx) * 1000U) / elapsed;
            const bool dropped = (push - s_startup_last_push) > 0U;
            const bool deep_backlog = (codec_lhdc_pktq_depth() >= 12U &&
                                       audio_slot_ready_count() >= 8U);
            s_startup_last_tx = tx;
            s_startup_last_push = push;
            s_startup_last_ms = now_ms;
            /* 只有链路真正接近 200 包/s 且确实有积压/丢样时才排空；
               900 稳态 slot_ready 高但没有 push 丢样，不会被误 trim。 */
            if (rate >= 198U && (dropped || deep_backlog))
            {
                if (++s_startup_good >= 3U)
                {
                    codec_lhdc_resync_now();
                    s_startup_good = 0;
                    s_startup_last_trim_ms = now_ms;
                    ++s_startup_trims;
                }
            }
            else
            {
                s_startup_good = 0;
            }
        }
    }

    btstack_run_loop_set_timer(ts, audio_timer_interval);
    btstack_run_loop_add_timer(ts);
}

void audio_pump_start(void)
{
    if (s_streaming)
    {
        return;
    }
    /* 重启流：丢掉 SUSPEND 期间积累的 PCM 和预编码包，从当前音频开始。 */
    usbpods_asrc_flush();
    audio_slot_request_flush(false);
    flush_codec_packets();
    s_streaming    = true;
    s_last_pump_ms = btstack_run_loop_get_time_ms();
    s_credit_remainder = 0U;
    s_credit_rate      = 0U;
    s_silence_active   = false;
    s_last_heartbeat_ms = s_last_pump_ms;
    s_tx_last_pkts = a2dp_source_tx_packets();
    s_tx_last_progress_ms = s_last_pump_ms;
    audio_trace_add(AUDIO_TRACE_PUMP_START, 0U,
                    (uint32_t)get_current_sample_rate(), 0U);
    /* live 是编码器句柄的当前值：改码率后编码任务可能还没机会应用，
       以持久设置为准，避免 1000 kbps 会话的启动排空没有武装。 */
    s_startup_track = (cur_codec == CODEC_ID_LHDC &&
                       (codec_lhdc_live_kbps() >= 900 ||
                        codec_lhdc_setting_kbps() >= 900));
    s_startup_t0_ms = s_last_pump_ms;
    s_startup_last_ms = s_startup_t0_ms;
    s_startup_last_tx = a2dp_source_tx_packets();
    s_startup_last_push = a2dp_source_push_drops();
    s_startup_last_trim_ms = 0U;
    s_startup_good = 0U;
    s_startup_trims = 0U;
    /* 播放期间关闭 page scan，避免控制器周期性监听寻呼抢占 ACL 时隙
       （96k/1000 的 200 包/s 接近 2-DH5 时隙预算上限）。 */
    gap_connectable_control(0);
    btstack_run_loop_set_timer_handler(&s_audio_timer, audio_pump);
    btstack_run_loop_set_timer(&s_audio_timer, audio_timer_interval);
    btstack_run_loop_add_timer(&s_audio_timer);
}

void audio_pump_stop(void)
{
    if (!s_streaming)
    {
        return;
    }
    s_streaming = false;
    s_silence_active = false;
    gap_connectable_control(1);
    usbpods_asrc_flush();
    audio_trace_add(AUDIO_TRACE_PUMP_STOP, 0U, 0U, 0U);
    btstack_run_loop_remove_timer(&s_audio_timer);
    flush_codec_packets();
}

