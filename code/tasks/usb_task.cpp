/**
 * @file usb_task.cpp
 * @brief TinyUSB 设备任务 — core 0
 *
 * 只运行 tud_task()、CDC 环形缓冲排空和 HID 报告泵；不调用 BTstack、
 * 不编码、不打印大段日志。
 */

#include "tasks/task.hpp"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "tusb.h"

#include "esp_log.h"

#include "device/usb/uac2.h"
#include "device/usb/usb_serial.h"

extern "C" void usb_task(void *arg)
{
    (void)arg;

    ESP_LOGI("usb", "task start core=%d prio=%u",
             (int)xPortGetCoreID(), (unsigned)uxTaskPriorityGet(nullptr));

    while (true)
    {
        /* 1 ms 超时：即使没有 USB 事件，也保证 CDC TX 环被及时排空 */
        tud_task_ext(1, false);
        usb_serial_task();
        usb_hid_media_task();
        /* 不在这里周期性 printf：192k 播放时每秒一次 CDC 日志会抢占
           core0 并阻塞 USB 任务；需要统计时由控制台 metrics 主动查询。 */
    }
}
