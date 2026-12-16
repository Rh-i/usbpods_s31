/**
 * @file settings_task.c
 * @brief 设置防抖提交任务 — 只调用 settings_tick()
 */

#include "tasks/task.hpp"

#include "service/settings/settings.h"
#include "service/settings/bt_volume.h"
#include "service/settings/pair_slots.h"
#include "service/settings/tx_power.h"
#include "service/system/cpu_stats.h"
#include "service/system/chip_temp.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"

void settings_task(void *arg)
{
    (void)arg;

    ESP_LOGI("settings", "task start core=%d prio=%u",
             (int)xPortGetCoreID(), (unsigned)uxTaskPriorityGet(NULL));

    chip_temp_init();

    while (true)
    {
        settings_tick();
        bt_volume_tick();
        pair_slots_tick();
        tx_power_tick();
        cpu_stats_tick();
        chip_temp_tick();
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}
