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

    while (true)
    {
        const size_t n = usb_serial_read(buf, sizeof(buf));
        for (size_t i = 0U; i < n; ++i)
        {
            console_key(buf[i]);
        }

        if (n == 0U)
        {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }
}
