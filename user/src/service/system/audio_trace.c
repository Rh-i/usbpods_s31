/**
 * @file audio_trace.c
 * @brief Fixed-ring audio event trace.
 */

#include "service/system/audio_trace.h"

#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

static audio_trace_entry_t s_entries[AUDIO_TRACE_ENTRIES];
static volatile uint32_t    s_head;   /* next write index */
static volatile uint32_t    s_seq;    /* next sequence */
static portMUX_TYPE         s_mux = portMUX_INITIALIZER_UNLOCKED;

void audio_trace_init(void)
{
    portENTER_CRITICAL_SAFE(&s_mux);
    s_head = 0U;
    s_seq  = 0U;
    portEXIT_CRITICAL_SAFE(&s_mux);
}

void audio_trace_add(audio_trace_event_t ev, uint16_t a, uint32_t b, uint32_t c)
{
    portENTER_CRITICAL_SAFE(&s_mux);
    audio_trace_entry_t *e = &s_entries[s_head % AUDIO_TRACE_ENTRIES];
    e->seq  = s_seq++;
    e->t_ms = (uint32_t)(esp_timer_get_time() / 1000LL);
    e->ev   = (uint16_t)ev;
    e->a    = a;
    e->b    = b;
    e->c    = c;
    ++s_head;
    portEXIT_CRITICAL_SAFE(&s_mux);
}

void audio_trace_clear(void)
{
    portENTER_CRITICAL_SAFE(&s_mux);
    s_head = 0U;
    s_seq  = 0U;
    portEXIT_CRITICAL_SAFE(&s_mux);
}

uint32_t audio_trace_count(void)
{
    return (s_seq < AUDIO_TRACE_ENTRIES) ? s_seq : AUDIO_TRACE_ENTRIES;
}

bool audio_trace_get(uint32_t index, audio_trace_entry_t *out)
{
    if (out == NULL)
    {
        return false;
    }
    bool ok = false;
    portENTER_CRITICAL_SAFE(&s_mux);
    const uint32_t total = (s_seq < AUDIO_TRACE_ENTRIES) ? s_seq : AUDIO_TRACE_ENTRIES;
    if (index < total)
    {
        const uint32_t oldest = (s_head + AUDIO_TRACE_ENTRIES - total) % AUDIO_TRACE_ENTRIES;
        *out = s_entries[(oldest + index) % AUDIO_TRACE_ENTRIES];
        ok = true;
    }
    portEXIT_CRITICAL_SAFE(&s_mux);
    return ok;
}

const char *audio_trace_name(uint16_t ev)
{
    static const char *const names[AUDIO_TRACE_EVENT_MAX] = {
        "BOOT", "USB_MOUNT", "USB_UMOUNT", "USB_SUSPEND", "USB_RESUME",
        "USB_ALT", "USB_START", "USB_STOP", "PUMP_START", "PUMP_STOP",
        "SILENCE_ON", "SILENCE_OFF", "AVDTP_START", "AVDTP_START_OK",
        "AVDTP_SUSPEND", "AVDTP_RELEASE", "ENC_OVER_BUDGET", "SLOT_DROP",
        "PKTQ_FULL", "SEND_FAIL", "RESUME_ATTEMPT", "MARK", "HEARTBEAT",
        "PKT_TYPE",
    };
    return (ev < AUDIO_TRACE_EVENT_MAX) ? names[ev] : "?";
}
