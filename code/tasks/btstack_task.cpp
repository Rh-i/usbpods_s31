/**
 * @file btstack_task.cpp
 * @brief BTstack run loop 任务 — core 0（与控制器/USB 同核）
 *
 * 所有 BTstack API 必须在这个任务里调用。M2 先完成 HCI up；M3 再挂
 * AVDTP/A2DP/AVRCP 事件和 5 ms 发送泵。
 */

#include "tasks/task.hpp"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_log.h"

#include "btstack_run_loop.h"
#include "device/bt/btstack_port.h"

namespace
{

const char *TAG = "btstack_task";

} // namespace

extern "C" void btstack_task(void *arg)
{
    (void)arg;

    ESP_LOGI(TAG, "task start core=%d prio=%u",
             (int)xPortGetCoreID(), (unsigned)uxTaskPriorityGet(nullptr));

    if (usbpods_btstack_init() != 0U)
    {
        ESP_LOGE(TAG, "BTstack platform init failed");
        vTaskDelete(nullptr);
        return;
    }

    ESP_LOGI(TAG, "platform init done, entering BTstack run loop");

    /* 进入 FreeRTOS run loop，永不返回 */
    ESP_LOGI(TAG, "entering btstack_run_loop_execute");
    btstack_run_loop_execute();
    ESP_LOGE(TAG, "btstack_run_loop_execute returned");
}
