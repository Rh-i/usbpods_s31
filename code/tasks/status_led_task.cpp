/**
 * @file status_led_task.cpp
 * @brief 状态灯任务 — M0 颜色循环
 */

#include "tasks/task.hpp"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "esp_log.h"

#include "bsp/bsp_led.hpp"

extern "C" void status_led_task(void *arg)
{
  BspLed *led = static_cast<BspLed *>(arg);
  if (led == nullptr)
  {
    vTaskDelete(nullptr);
    return;
  }

  ESP_LOGI("status_led", "task start core=%d prio=%u",
           (int)xPortGetCoreID(), (unsigned)uxTaskPriorityGet(nullptr));

  const TickType_t period = pdMS_TO_TICKS(CONFIG_USBPODS_LED_PERIOD_MS);
  uint32_t         phase  = 0U;

  while (true)
  {
    switch (phase % 4U)
    {
      case 0U:
        led->fill(0U, 0U, 0U);
        break;
      case 1U:
        led->fill(8U, 0U, 0U);
        break;
      case 2U:
        led->fill(0U, 8U, 0U);
        break;
      default:
        led->fill(0U, 0U, 8U);
        break;
    }

    led->refresh();
    ++phase;
    vTaskDelay(period);
  }
}
