/**
 * @file system.cpp
 * @brief 系统启动信息与运行状态
 */

#include "service/system/system.hpp"

#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "esp_system.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

namespace
{

const char *TAG = "system";
bool s_running = false;

/** @brief 复位原因转可读字符串，便于现场区分掉电、看门狗和 panic */
const char *reset_reason_name(esp_reset_reason_t reason)
{
  switch (reason)
  {
    case ESP_RST_POWERON:
      return "power-on";
    case ESP_RST_EXT:
      return "external";
    case ESP_RST_SW:
      return "software";
    case ESP_RST_PANIC:
      return "panic";
    case ESP_RST_INT_WDT:
      return "interrupt-watchdog";
    case ESP_RST_TASK_WDT:
      return "task-watchdog";
    case ESP_RST_WDT:
      return "watchdog";
    case ESP_RST_BROWNOUT:
      return "brownout";
    case ESP_RST_SDIO:
      return "sdio";
    default:
      return "unknown";
  }
}

} // namespace

Status system_init(void)
{
  esp_err_t nvs_err = nvs_flash_init();
  if (nvs_err == ESP_ERR_NVS_NO_FREE_PAGES || nvs_err == ESP_ERR_NVS_NEW_VERSION_FOUND)
  {
    ESP_LOGW(TAG, "NVS needs erase (%s), retrying", esp_err_to_name(nvs_err));
    nvs_err = nvs_flash_erase();
    if (nvs_err == ESP_OK)
    {
      nvs_err = nvs_flash_init();
    }
  }
  if (nvs_err != ESP_OK)
  {
    ESP_LOGE(TAG, "nvs_flash_init failed: %s", esp_err_to_name(nvs_err));
    return Status::IO_ERROR;
  }

  esp_chip_info_t chip = {};
  esp_chip_info(&chip);

  uint32_t flash_size = 0U;
  if (esp_flash_get_size(nullptr, &flash_size) != ESP_OK)
  {
    flash_size = 0U;
  }

  const size_t psram_size = esp_psram_is_initialized() ? esp_psram_get_size() : 0U;

  ESP_LOGI(TAG, "USBPods S31 starting");
  ESP_LOGI(TAG, "chip: %d core(s), revision %u, cpu %d MHz",
           chip.cores,
           static_cast<unsigned>(chip.revision),
           CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ);
  ESP_LOGI(TAG, "memory: flash %u MB, psram %u MB",
           static_cast<unsigned>(flash_size / (1024U * 1024U)),
           static_cast<unsigned>(psram_size / (1024U * 1024U)));
  ESP_LOGI(TAG, "reset reason: %s", reset_reason_name(esp_reset_reason()));

  return Status::OK;
}

void system_start(void)
{
  s_running = true;
  ESP_LOGI(TAG, "system running");
}

bool system_is_running(void)
{
  return s_running;
}
