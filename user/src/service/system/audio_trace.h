/**
 * @file audio_trace.h
 * @brief Small always-on audio state/event ring for post-mortem diagnosis.
 *
 * Records only compact entries; formatting is done by the console task.
 * Safe to call from USB/BT/encoder contexts. No heap allocation.
 */

#ifndef __USBPODS_AUDIO_TRACE_H__
#define __USBPODS_AUDIO_TRACE_H__

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AUDIO_TRACE_ENTRIES 64U

typedef enum
{
    AUDIO_TRACE_BOOT = 0,
    AUDIO_TRACE_USB_MOUNT,
    AUDIO_TRACE_USB_UMOUNT,
    AUDIO_TRACE_USB_SUSPEND,
    AUDIO_TRACE_USB_RESUME,
    AUDIO_TRACE_USB_ALT,
    AUDIO_TRACE_USB_START,
    AUDIO_TRACE_USB_STOP,
    AUDIO_TRACE_PUMP_START,
    AUDIO_TRACE_PUMP_STOP,
    AUDIO_TRACE_SILENCE_ON,
    AUDIO_TRACE_SILENCE_OFF,
    AUDIO_TRACE_AVDTP_START,
    AUDIO_TRACE_AVDTP_START_OK,
    AUDIO_TRACE_AVDTP_SUSPEND,
    AUDIO_TRACE_AVDTP_RELEASE,
    AUDIO_TRACE_ENC_OVER_BUDGET,
    AUDIO_TRACE_SLOT_DROP,
    AUDIO_TRACE_PKTQ_FULL,
    AUDIO_TRACE_SEND_FAIL,
    AUDIO_TRACE_RESUME_ATTEMPT,
    AUDIO_TRACE_MARK,
    AUDIO_TRACE_HEARTBEAT,
    AUDIO_TRACE_PKT_TYPE,
    AUDIO_TRACE_EVENT_MAX
} audio_trace_event_t;

typedef struct
{
    uint32_t seq;
    uint32_t t_ms;
    uint16_t ev;
    uint16_t a;
    uint32_t b;
    uint32_t c;
} audio_trace_entry_t;

void audio_trace_init(void);
void audio_trace_add(audio_trace_event_t ev, uint16_t a, uint32_t b, uint32_t c);
void audio_trace_clear(void);
uint32_t audio_trace_count(void);
bool audio_trace_get(uint32_t index, audio_trace_entry_t *out);
const char *audio_trace_name(uint16_t ev);

#ifdef __cplusplus
}
#endif

#endif /* __USBPODS_AUDIO_TRACE_H__ */
