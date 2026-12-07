/**
 * @file settings_task.c
 * @brief 设置防抖提交任务 — 只调用 settings_tick()
 */

#include "tasks/task.hpp"

#include "service/settings/settings.h"
#include "service/system/cpu_stats.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

void settings_task(void *arg)
{
    (void)arg;

    while (true)
    {
        settings_tick();
        cpu_stats_tick();
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}
