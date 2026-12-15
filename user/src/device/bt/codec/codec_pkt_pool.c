/**
 * @file codec_pkt_pool.c
 * @brief Shared PSRAM pool for per-codec encoded-packet queues.
 */

#include "codec_pkt_pool.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "codec_pkt_pool";

_Static_assert(CODEC_PKT_POOL_BYTES % 8U == 0U,
               "packet pool must stay 8-byte aligned");

/* The queues are written by the encoder task and read by BTstack, never by
   an ISR or DMA.  Keeping the 91,136-byte pool (128 LHDC packets, ~640 ms)
   in PSRAM keeps it out of internal SRAM; the access rate is one packet per
   5-10 ms, so cache latency is negligible.  Fall back to internal SRAM on
   boards without PSRAM. */
static uint8_t *s_pool;
static portMUX_TYPE s_pool_mux = portMUX_INITIALIZER_UNLOCKED;
static codec_pkt_owner_t s_owner = CODEC_PKT_OWNER_NONE;

static uint8_t *pool_alloc(void)
{
    uint8_t *p = (uint8_t *)heap_caps_aligned_alloc(
        8U, CODEC_PKT_POOL_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p == NULL) {
        p = (uint8_t *)heap_caps_aligned_alloc(
            8U, CODEC_PKT_POOL_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (p == NULL) {
        ESP_LOGE(TAG, "packet pool allocation failed");
    }
    return p;
}

void *codec_pkt_pool_acquire(codec_pkt_owner_t owner, size_t bytes)
{
    if (owner == CODEC_PKT_OWNER_NONE || bytes > CODEC_PKT_POOL_BYTES) {
        return NULL;
    }

    if (s_pool == NULL) {
        uint8_t *p = pool_alloc();
        if (p == NULL) {
            return NULL;
        }
        taskENTER_CRITICAL(&s_pool_mux);
        if (s_pool == NULL) {
            s_pool = p;
            p = NULL;
        }
        taskEXIT_CRITICAL(&s_pool_mux);
        if (p != NULL) {
            heap_caps_free(p);
        }
    }

    void *ptr = NULL;
    taskENTER_CRITICAL(&s_pool_mux);
    if (s_owner == CODEC_PKT_OWNER_NONE || s_owner == owner) {
        s_owner = owner;
        ptr = s_pool;
    }
    taskEXIT_CRITICAL(&s_pool_mux);
    return ptr;
}

void codec_pkt_pool_release(codec_pkt_owner_t owner)
{
    taskENTER_CRITICAL(&s_pool_mux);
    if (s_owner == owner) {
        s_owner = CODEC_PKT_OWNER_NONE;
    }
    taskEXIT_CRITICAL(&s_pool_mux);
}
