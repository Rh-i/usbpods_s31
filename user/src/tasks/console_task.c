/**
 * @file console_task.c
 * @brief CDC 控制台任务 — 从 USB RX 环取字符，交给 usbpods_console 解析
 */

#include "tasks/task.hpp"

#include "device/usb/usb_serial.h"
#include "usbpods_console/console.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"

void console_task(void *arg)
{
    (void)arg;

    ESP_LOGI("console", "task start core=%d prio=%u",
             (int)xPortGetCoreID(), (unsigned)uxTaskPriorityGet(NULL));
    console_init();

    char buf[64];
    uint32_t burst = 0U;

    while (true)
    {
        const size_t n = usb_serial_read(buf, sizeof(buf));
        for (size_t i = 0U; i < n; ++i)
        {
            console_key(buf[i]);
        }

        if (n == 0U)
        {
            burst = 0U;
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        else
        {
            ++burst;
            /* 主机连续灌输入（包括每次不足 64 B 的碎片）时让出 1 tick，
               避免 CPU0 上低优先级的 settings/status_led 任务长期饥饿。 */
            if (n >= sizeof(buf) || burst >= 16U)
            {
                burst = 0U;
                vTaskDelay(1);
            }
        }
    }
}
