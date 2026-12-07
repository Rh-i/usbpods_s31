/* Per-core CPU usage from FreeRTOS idle run-time counters. */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

void    cpu_stats_init(void);
void    cpu_stats_tick(void);       /* call every ~50 ms; updates every 1 s */
uint8_t cpu_stats_core0(void);      /* 0..100 % */
uint8_t cpu_stats_core1(void);

#ifdef __cplusplus
}
#endif
