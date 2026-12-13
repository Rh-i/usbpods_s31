/**
 * @file mem_stats.h
 * @brief Runtime memory breakdown for diagnostics.
 *
 * IRAM is the static instruction/data region at the start of the S31
 * DIRAM. It is part of the same 512 KiB SRAM as the DRAM heap, so
 * iram_used and sram_heap_* must not be added together by the UI.
 */

#ifndef __USBPODS_MEM_STATS_H__
#define __USBPODS_MEM_STATS_H__

#include <stdint.h>

typedef struct
{
    uint32_t sram_phys;        ///< 512 KiB physical DIRAM
    uint32_t sram_app;         ///< physical DIRAM minus ROM-reserved top
    uint32_t sram_static;      ///< .data/.bss between _data_start and _heap_start
    uint32_t sram_heap_total;
    uint32_t sram_heap_used;
    uint32_t sram_heap_free;
    uint32_t sram_heap_largest;
    uint32_t sram_heap_min_free;

    uint32_t iram_total;       ///< 512 KiB address window
    uint32_t iram_text;        ///< executable code in IRAM
    uint32_t iram_data;        ///< IRAM data/bss
    uint32_t iram_used;        ///< _iram_end - _iram_start

    uint32_t psram_phys;
    uint32_t psram_total;
    uint32_t psram_used;
    uint32_t psram_free;
    uint32_t psram_largest;
} mem_stats_t;

/** @brief Snapshot current memory usage. Call from a task, not an ISR. */
void mem_stats_get(mem_stats_t *out);

#endif /* __USBPODS_MEM_STATS_H__ */
