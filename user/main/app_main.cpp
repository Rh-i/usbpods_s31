/**
 * @file app_main.cpp
 * @brief ESP-IDF 宿主入口
 *
 *   system_init → settings/pair_slots/tx_power/cpu_stats → board_init
 *   → app_init → system_start
 */

#include "esp_log.h"
#include "sdkconfig.h"

#include "app/app.hpp"
#include "board/board_init.hpp"
#include "service/settings/pair_slots.h"
#include "service/settings/settings.h"
#include "service/settings/tx_power.h"
#include "service/mode/bt_core_mode.h"
#include "service/system/cpu_stats.h"
#include "service/system/audio_trace.h"
#include "service/system/system.hpp"

namespace
{

const char *TAG = "main";

} // namespace

extern "C" void app_main(void)
{
  Status status = system_init();
  if (status != Status::OK)
  {
    ESP_LOGE(TAG, "system_init failed (status=%d)", static_cast<int>(status));
    return;
  }

  settings_init();
  pair_slots_init();
  
  /* 在任务启动前加载核心模式缓存（当前为统一布局），避免 codec 热路径读 NVS。 */
  (void)bt_core_mode_load();
  tx_power_init();
  cpu_stats_init();
  audio_trace_init();

  status = board_init();
  if (status != Status::OK)
  {
    ESP_LOGE(TAG, "board_init failed (status=%d)", static_cast<int>(status));
    return;
  }

  status = app_init();
  if (status != Status::OK)
  {
    ESP_LOGE(TAG, "app_init failed (status=%d)", static_cast<int>(status));
    return;
  }

  system_start();
}
