/**
 * @file codec_pkt_pool.h
 * @brief Shared PSRAM pool for the per-codec encoded-packet queues.
 *
 * Only one A2DP codec is active at a time, but each codec keeps its own
 * packet queue.  Keeping all five queues in .bss would waste tens of KiB of
 * internal SRAM; the largest queue alone (LHDC, 128 x 712 B = ~640 ms at
 * 200 packets/s) is 91,136 B.  This module
 * provides one pool (the size of the largest queue, LHDC 128 packets) that
 * the active codec borrows.  The queues are task-context only, never
 * touched by an ISR or DMA, so the pool lives in PSRAM and falls back to
 * internal SRAM on boards without PSRAM.
 *
 * Ownership is explicit: acquire() fails if another codec still owns the
 * pool, which turns a codec-switch ordering bug into a clean configuration
 * failure instead of silent packet corruption.  release() is idempotent.
 */
#ifndef USBPODS_CODEC_PKT_POOL_H
#define USBPODS_CODEC_PKT_POOL_H

#include <stddef.h>

/* Pool size: one LHDC queue (128 * sizeof(lhdc_pkt_t) = 128 * 712 B, ~640 ms). */
#define CODEC_PKT_POOL_BYTES 91136U

typedef enum {
    CODEC_PKT_OWNER_NONE = 0,
    CODEC_PKT_OWNER_SBC,
    CODEC_PKT_OWNER_AAC,
    CODEC_PKT_OWNER_LDAC,
    CODEC_PKT_OWNER_AACELD,
    CODEC_PKT_OWNER_LHDC,
} codec_pkt_owner_t;

/* Returns the pool pointer, or NULL if bytes is too large or another codec
 * owns the pool.  Re-acquiring by the same owner returns the same pointer. */
void *codec_pkt_pool_acquire(codec_pkt_owner_t owner, size_t bytes);

/* Clears ownership only when owner matches.  Safe to call when not owned. */
void codec_pkt_pool_release(codec_pkt_owner_t owner);

/* Drops any leftover owner; only call when no codec is active
 * (cur_codec == CODEC_ID_NONE).  Logs a warning with the lease age. */
void codec_pkt_pool_reclaim_orphan(void);

#endif /* USBPODS_CODEC_PKT_POOL_H */
