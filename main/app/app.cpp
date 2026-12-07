/**
 * @file app.cpp
 * @brief 宿主应用入口 — 任务创建
 */

#include "app/app.hpp"

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "board/board_cfg.hpp"
#include "tasks/task.hpp"

namespace
{

const char *TAG = "app";

} // namespace

Status app_init(void)
{
  const BaseType_t created = xTaskCreate(status_led_task, "status_led", 4096, &bsp_led, 3, nullptr);
  if (created != pdPASS)
  {
    ESP_LOGE(TAG, "create status_led task failed");
    return Status::IO_ERROR;
  }

  const BaseType_t usb_created = xTaskCreate(usb_task, "usb", 4096, nullptr, 6, nullptr);
  if (usb_created != pdPASS)
  {
    ESP_LOGE(TAG, "create usb task failed");
    return Status::IO_ERROR;
  }

  /* BTstack run loop 固定在 core 1，优先级高于 USB/控制台 */
  const BaseType_t bt_created = xTaskCreatePinnedToCore(
      btstack_task, "btstack", 16384, nullptr, 10, nullptr, 1);
  if (bt_created != pdPASS)
  {
    ESP_LOGE(TAG, "create btstack task failed");
    return Status::IO_ERROR;
  }

  const BaseType_t console_created = xTaskCreate(console_task, "console", 4096, nullptr, 3, nullptr);
  if (console_created != pdPASS)
  {
    ESP_LOGE(TAG, "create console task failed");
    return Status::IO_ERROR;
  }

  const BaseType_t settings_created = xTaskCreate(settings_task, "settings", 4096, nullptr, 2, nullptr);
  if (settings_created != pdPASS)
  {
    ESP_LOGE(TAG, "create settings task failed");
    return Status::IO_ERROR;
  }

  return Status::OK;
}
