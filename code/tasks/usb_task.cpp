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

namespace
{

const char *TAG = "usb_task";

} // namespace

extern "C" void usb_task(void *arg)
{
    (void)arg;

    uint32_t last_packets = 0;
    TickType_t last_log   = 0;

    while (true)
    {
        /* 1 ms 超时：即使没有 USB 事件，也保证 CDC TX 环被及时排空 */
        tud_task_ext(1, false);
        usb_serial_task();
        usb_hid_media_task();

        /* 统计每秒最多一次；只在有变化时打印，避免空载刷屏 */
        const TickType_t now = xTaskGetTickCount();
        if ((now - last_log) >= pdMS_TO_TICKS(1000))
        {
            uint32_t bytes   = 0;
            uint32_t packets = 0;
            usb_audio_get_rx_stats(&bytes, &packets);
            if (packets != last_packets)
            {
                ESP_LOGI(TAG, "uac rx %lu B / %lu pkts",
                         (unsigned long)bytes, (unsigned long)packets);
                last_packets = packets;
            }
            last_log = now;
        }
    }
}
