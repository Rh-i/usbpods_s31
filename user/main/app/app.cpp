/**
 * @file app.cpp
 * @brief 宿主应用入口 — 任务创建
 */

#include "app/app.hpp"

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "board/board_cfg.hpp"
#include "device/usb/usb_serial.h"
#include "service/mode/input_mode.h"
#include "service/mode/bt_core_mode.h"
#include "tasks/task.hpp"

namespace
{

const char *TAG = "app";

} // namespace

Status app_init(void)
{
  /* CDC rings are task-context only; allocate them from PSRAM before any
     task can write console output. */
  usb_serial_init();

  const input_mode_t boot_mode = input_mode_load();
  const bool use_i2s = (boot_mode == INPUT_MODE_I2S_UART) && input_mode_i2s_available();
  ESP_LOGI(TAG, "input mode=%s%s", input_mode_name(boot_mode),
           use_i2s ? "" : " (USB backend)");

  /* 统一双核基线：
     - CPU0：USB/I2S/串口、控制台、设置、状态灯
     - CPU1：Controller、BTstack 与全部编码任务（SBC/AAC/AAC-ELD/
       LDAC/LHDC，含 LHDC 192k 所有码率） */
  const BaseType_t created = xTaskCreatePinnedToCore(
      status_led_task, "status_led", 2048, &bsp_led, 2, nullptr, 0);
  if (created != pdPASS)
  {
    ESP_LOGE(TAG, "create status_led task failed");
    return Status::IO_ERROR;
  }

  if (!use_i2s)
  {
    const BaseType_t usb_created = xTaskCreatePinnedToCore(
        usb_task, "usb", 4096, nullptr, 7, nullptr, 0);
    if (usb_created != pdPASS)
    {
      ESP_LOGE(TAG, "create usb task failed");
      return Status::IO_ERROR;
    }
  }

  const bt_core_mode_t bt_mode = bt_core_mode_load();
  ESP_LOGI(TAG, "BT core mode=%s (controller core=%u, BTstack core=%u)",
           bt_core_mode_name(bt_mode),
           (unsigned)bt_core_mode_controller_core(bt_mode),
           (unsigned)bt_core_mode_btstack_core(bt_mode));
  const BaseType_t bt_created = xTaskCreatePinnedToCore(
      btstack_task, "btstack", 16384, nullptr, 10, nullptr,
      bt_core_mode_btstack_core(bt_mode));
  if (bt_created != pdPASS)
  {
    ESP_LOGE(TAG, "create btstack task failed");
    return Status::IO_ERROR;
  }

  const BaseType_t console_created = xTaskCreatePinnedToCore(
      console_task, "console", 4096, nullptr, 3, nullptr, 0);
  if (console_created != pdPASS)
  {
    ESP_LOGE(TAG, "create console task failed");
    return Status::IO_ERROR;
  }

  const BaseType_t settings_created = xTaskCreatePinnedToCore(
      settings_task, "settings", 4096, nullptr, 2, nullptr, 0);
  if (settings_created != pdPASS)
  {
    ESP_LOGE(TAG, "create settings task failed");
    return Status::IO_ERROR;
  }

  return Status::OK;
}
