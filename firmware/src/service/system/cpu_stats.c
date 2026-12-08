/**
 * @file cpu_stats.c
 * @brief 双核 CPU 占用率（FreeRTOS idle run-time counter）
 *
 * 需要 CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS=y，时钟为 ESP_TIMER（1 MHz）。
 * idle 计数器是每核独立的微秒数：busy = 100 - idle_delta / elapsed。
 */

#include "cpu_stats.h"

#include <stdbool.h>

#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"

#include "esp_timer.h"

#define CPU_STATS_INTERVAL_US 1000000LL

static bool     s_primed;
static int64_t  s_last_us;
static uint32_t s_last_idle0;
static uint32_t s_last_idle1;
static uint8_t  s_usage0;
static uint8_t  s_usage1;

void cpu_stats_init(void)
{
    s_primed    = false;
    s_last_us   = 0;
    s_last_idle0 = 0;
    s_last_idle1 = 0;
    s_usage0    = 0;
    s_usage1    = 0;
}

void cpu_stats_tick(void)
{
    const int64_t now = esp_timer_get_time();
    const uint32_t idle0 = ulTaskGetIdleRunTimeCounterForCore(0);
    const uint32_t idle1 = ulTaskGetIdleRunTimeCounterForCore(1);

    if (!s_primed)
    {
        s_primed    = true;
        s_last_us   = now;
        s_last_idle0 = idle0;
        s_last_idle1 = idle1;
        return;
    }

    const int64_t delta_us = now - s_last_us;
    if (delta_us < CPU_STATS_INTERVAL_US)
    {
        return;
    }

    const uint32_t elapsed = (uint32_t)delta_us;
    const uint32_t idle_delta0 = idle0 - s_last_idle0;
    const uint32_t idle_delta1 = idle1 - s_last_idle1;

    uint32_t busy0 = 0;
    uint32_t busy1 = 0;
    if (idle_delta0 < elapsed)
    {
        busy0 = 100U - (idle_delta0 * 100U) / elapsed;
    }
    if (idle_delta1 < elapsed)
    {
        busy1 = 100U - (idle_delta1 * 100U) / elapsed;
    }

    s_usage0 = (uint8_t)(busy0 > 100U ? 100U : busy0);
    s_usage1 = (uint8_t)(busy1 > 100U ? 100U : busy1);

    s_last_us    = now;
    s_last_idle0 = idle0;
    s_last_idle1 = idle1;
}

uint8_t cpu_stats_core0(void)
{
    return s_usage0;
}

uint8_t cpu_stats_core1(void)
{
    return s_usage1;
}
