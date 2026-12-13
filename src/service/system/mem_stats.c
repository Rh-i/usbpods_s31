/**
 * @file mem_stats.c
 * @brief Linker-symbol + heap-cap memory snapshot.
 */

#include "service/system/mem_stats.h"

#include <stddef.h>

#include "esp_heap_caps.h"
#include "esp_psram.h"
#include "soc/soc.h"

/* These symbols are defined by the ESP-IDF linker script. */
extern char _iram_start[];
extern char _iram_text_start[];
extern char _iram_text_end[];
extern char _iram_data_start[];
extern char _iram_end[];
extern char _data_start[];
extern char _heap_start[];

static uint32_t ptr_delta(const char *from, const char *to)
{
    const uintptr_t a = (uintptr_t)from;
    const uintptr_t b = (uintptr_t)to;
    return (b > a) ? (uint32_t)(b - a) : 0U;
}

void mem_stats_get(mem_stats_t *out)
{
    if (out == NULL)
    {
        return;
    }

    out->sram_phys  = (uint32_t)(SOC_DRAM_HIGH - SOC_DRAM_LOW);
    /* S31 reserves 0x5040 bytes at the top of DIRAM for ROM. */
    out->sram_app = (out->sram_phys > 0x5040U) ? (out->sram_phys - 0x5040U) : out->sram_phys;
    out->sram_static = ptr_delta(_data_start, _heap_start);

    out->iram_total = (uint32_t)(SOC_IRAM_HIGH - SOC_IRAM_LOW);
    out->iram_text  = ptr_delta(_iram_text_start, _iram_text_end);
    out->iram_data  = ptr_delta(_iram_data_start, _iram_end);
    out->iram_used  = ptr_delta(_iram_start, _iram_end);

    multi_heap_info_t info = {0};
    heap_caps_get_info(&info, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    out->sram_heap_total   = (uint32_t)heap_caps_get_total_size(
        MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    out->sram_heap_used    = (uint32_t)info.total_allocated_bytes;
    out->sram_heap_free    = (uint32_t)info.total_free_bytes;
    out->sram_heap_largest = (uint32_t)info.largest_free_block;
    out->sram_heap_min_free = (uint32_t)info.minimum_free_bytes;

    out->psram_phys = (uint32_t)esp_psram_get_size();
    out->psram_total = (uint32_t)heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
    multi_heap_info_t ps = {0};
    heap_caps_get_info(&ps, MALLOC_CAP_SPIRAM);
    out->psram_used    = (uint32_t)ps.total_allocated_bytes;
    out->psram_free    = (uint32_t)ps.total_free_bytes;
    out->psram_largest = (uint32_t)ps.largest_free_block;
}
