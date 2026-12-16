/**
 * @file codec_wake.c
 * @brief PCM slot 提交事件分发到当前 codec 的编码任务。
 */
#include "codec_wake.h"
#include "codec.h"
#include "../a2dp_engine.h"

#include <stdatomic.h>

void codec_wake_task(portMUX_TYPE *mux, TaskHandle_t *task_handle)
{
    BaseType_t woken = pdFALSE;
    portENTER_CRITICAL_SAFE(mux);
    TaskHandle_t t = *task_handle;
    if (t != NULL) {
        if (xPortInIsrContext()) {
            vTaskNotifyGiveFromISR(t, &woken);
        } else {
            xTaskNotifyGive(t);
        }
    }
    portEXIT_CRITICAL_SAFE(mux);
    if (woken == pdTRUE) {
        portYIELD_FROM_ISR(woken);
    }
}

void a2dp_slot_committed_hook(void)
{
    switch (atomic_load_explicit(&cur_codec, memory_order_relaxed)) {
        case CODEC_ID_SBC:
            codec_sbc_wake();
            break;
        case CODEC_ID_AAC:
            codec_aac_wake();
            break;
        case CODEC_ID_AACELD:
            codec_aaceld_wake();
            break;
        case CODEC_ID_LHDC:
            codec_lhdc_wake();
            break;
        default:
            break;
    }
}
