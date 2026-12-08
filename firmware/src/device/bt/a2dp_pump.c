#include "a2dp_internal.h"
#include "a2dp_engine.h"
#include "btstack_avdtp_source.h"
#include "codec/codec.h"

#include "btstack.h"
#include "btstack_run_loop.h"

static btstack_timer_source_t s_audio_timer;
static uint32_t               s_last_pump_ms;

static void flush_codec_packets(void)
{
    const codec_ops_t *ops = codec_by_id(cur_codec);
    if (ops != NULL && ops->flush != NULL)
    {
        ops->flush();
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

    uint32_t add = (elapsed * (uint32_t)get_current_sample_rate()) / 1000U;
    const uint32_t max_credit = (uint32_t)get_current_sample_rate() / 10U; /* 100 ms 上限 */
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

void audio_pump_start(void)
{
    if (s_streaming)
    {
        return;
    }
    /* 重启流：丢掉 SUSPEND 期间积累的 PCM 和预编码包，从当前音频开始。 */
    audio_slot_request_flush(false);
    flush_codec_packets();
    s_streaming    = true;
    s_last_pump_ms = btstack_run_loop_get_time_ms();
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
    btstack_run_loop_remove_timer(&s_audio_timer);
    flush_codec_packets();
}

