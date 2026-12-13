/**
 * @file codec_pkt_pool.c
 * @brief Shared internal-SRAM pool for per-codec encoded-packet queues.
 */

#include "codec_pkt_pool.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

_Static_assert(CODEC_PKT_POOL_BYTES % 8U == 0U,
               "packet pool must stay 8-byte aligned");

static uint8_t s_pool[CODEC_PKT_POOL_BYTES] __attribute__((aligned(8)));
static portMUX_TYPE s_pool_mux = portMUX_INITIALIZER_UNLOCKED;
static codec_pkt_owner_t s_owner = CODEC_PKT_OWNER_NONE;

void *codec_pkt_pool_acquire(codec_pkt_owner_t owner, size_t bytes)
{
    if (owner == CODEC_PKT_OWNER_NONE || bytes > sizeof(s_pool)) {
        return NULL;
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
