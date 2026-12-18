/**
 * @file codec_pkt_pool.c
 * @brief Shared PSRAM pool for per-codec encoded-packet queues.
 */

#include "codec_pkt_pool.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "codec_pkt_pool";

_Static_assert(CODEC_PKT_POOL_BYTES % 8U == 0U,
               "packet pool must stay 8-byte aligned");

/* The queues are written by the encoder task and read by BTstack, never by
   an ISR or DMA.  Keeping the 91,136-byte pool (LDAC 100 packets / LHDC 100
   packets) in PSRAM keeps it out of internal SRAM; the access rate is one
   packet per 5-10 ms, so cache latency is negligible.  Fall back to internal
   SRAM on boards without PSRAM. */
static uint8_t *s_pool;
static portMUX_TYPE s_pool_mux = portMUX_INITIALIZER_UNLOCKED;
static codec_pkt_owner_t s_owner = CODEC_PKT_OWNER_NONE;
static int64_t s_owner_since_us;

static const char *owner_name(codec_pkt_owner_t owner)
{
    switch (owner) {
        case CODEC_PKT_OWNER_SBC: return "SBC";
        case CODEC_PKT_OWNER_AAC: return "AAC";
        case CODEC_PKT_OWNER_LDAC: return "LDAC";
        case CODEC_PKT_OWNER_AACELD: return "AAC-ELD";
        case CODEC_PKT_OWNER_LHDC: return "LHDC";
        default: return "none";
    }
}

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
    codec_pkt_owner_t busy_owner = CODEC_PKT_OWNER_NONE;
    int64_t busy_since_us = 0;
    const int64_t now_us = esp_timer_get_time();
    taskENTER_CRITICAL(&s_pool_mux);
    if (s_owner == CODEC_PKT_OWNER_NONE || s_owner == owner) {
        if (s_owner != owner) {
            s_owner_since_us = now_us;
        }
        s_owner = owner;
        ptr = s_pool;
    } else {
        busy_owner = s_owner;
        busy_since_us = s_owner_since_us;
    }
    taskEXIT_CRITICAL(&s_pool_mux);
    if (ptr == NULL && busy_owner != CODEC_PKT_OWNER_NONE) {
        const int64_t age_ms = (now_us > busy_since_us)
                                   ? (now_us - busy_since_us) / 1000LL
                                   : 0LL;
        ESP_LOGW(TAG, "pool busy: requested by %s, held by %s for %lld ms",
                 owner_name(owner), owner_name(busy_owner), (long long)age_ms);
    }
    return ptr;
}

void codec_pkt_pool_release(codec_pkt_owner_t owner)
{
    codec_pkt_owner_t stray = CODEC_PKT_OWNER_NONE;
    taskENTER_CRITICAL(&s_pool_mux);
    if (s_owner == owner) {
        s_owner = CODEC_PKT_OWNER_NONE;
        s_owner_since_us = 0;
    } else if (s_owner != CODEC_PKT_OWNER_NONE) {
        stray = s_owner;
    }
    taskEXIT_CRITICAL(&s_pool_mux);
    if (stray != CODEC_PKT_OWNER_NONE) {
        ESP_LOGW(TAG, "release(%s) ignored: held by %s",
                 owner_name(owner), owner_name(stray));
    }
}

void codec_pkt_pool_reclaim_orphan(void)
{
    codec_pkt_owner_t owner = CODEC_PKT_OWNER_NONE;
    int64_t since_us = 0;
    const int64_t now_us = esp_timer_get_time();
    taskENTER_CRITICAL(&s_pool_mux);
    if (s_owner != CODEC_PKT_OWNER_NONE) {
        owner = s_owner;
        since_us = s_owner_since_us;
        s_owner = CODEC_PKT_OWNER_NONE;
        s_owner_since_us = 0;
    }
    taskEXIT_CRITICAL(&s_pool_mux);
    if (owner != CODEC_PKT_OWNER_NONE) {
        const int64_t age_ms = (now_us > since_us) ? (now_us - since_us) / 1000LL : 0LL;
        ESP_LOGW(TAG, "reclaimed orphaned pool owner %s (age %lld ms)",
                 owner_name(owner), (long long)age_ms);
    }
}
