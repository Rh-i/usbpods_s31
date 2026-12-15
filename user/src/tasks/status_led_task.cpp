/**
 * @file status_led_task.cpp
 * @brief 状态灯任务 — 低亮度 10 ms 刷新连续彩虹渐变（红→橙→黄→绿→青→蓝→紫）
 */

#include "tasks/task.hpp"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "bsp/bsp_led.hpp"

namespace
{

struct ColorStop
{
  uint16_t hue;  ///< 0..360
  uint8_t  r;
  uint8_t  g;
  uint8_t  b;
};

constexpr ColorStop kStops[] = {
    {0U,   255U,   0U,   0U},  ///< 红
    {30U,  255U, 128U,   0U},  ///< 橙
    {60U,  255U, 255U,   0U},  ///< 黄
    {120U,   0U, 255U,   0U},  ///< 绿
    {180U,   0U, 255U, 255U},  ///< 青
    {240U,   0U,   0U, 255U},  ///< 蓝
    {280U, 128U,   0U, 255U},  ///< 紫
    {360U, 255U,   0U,   0U},  ///< 回到红
};
constexpr size_t  kStopCount    = sizeof(kStops) / sizeof(kStops[0]);
constexpr uint8_t kBrightness   = 10U;     ///< 峰值通道亮度（0..255），低亮度
constexpr uint32_t kHueFullMdeg = 360000U;
constexpr int64_t  kCycleUs     = 3000000LL;  ///< 3 s 一圈，按绝对时间计算避免刷新耗时拖慢速度

uint8_t scale_brightness(uint32_t value)
{
  return static_cast<uint8_t>((value * kBrightness + 127U) / 255U);
}

void hue_to_rgb(uint32_t hue_mdeg, uint8_t &red, uint8_t &green, uint8_t &blue)
{
  hue_mdeg %= kHueFullMdeg;
  size_t idx = 0U;
  while (idx + 1U < kStopCount &&
         hue_mdeg >= static_cast<uint32_t>(kStops[idx + 1U].hue) * 1000U)
  {
    ++idx;
  }
  const ColorStop &a = kStops[idx];
  const ColorStop &b = kStops[idx + 1U];
  const uint32_t a_mdeg = static_cast<uint32_t>(a.hue) * 1000U;
  const uint32_t span = static_cast<uint32_t>(b.hue - a.hue) * 1000U;
  const uint32_t off  = hue_mdeg - a_mdeg;
  const int32_t r = static_cast<int32_t>(a.r) +
                    ((static_cast<int32_t>(b.r) - static_cast<int32_t>(a.r)) * static_cast<int32_t>(off)) / static_cast<int32_t>(span);
  const int32_t g = static_cast<int32_t>(a.g) +
                    ((static_cast<int32_t>(b.g) - static_cast<int32_t>(a.g)) * static_cast<int32_t>(off)) / static_cast<int32_t>(span);
  const int32_t bl = static_cast<int32_t>(a.b) +
                     ((static_cast<int32_t>(b.b) - static_cast<int32_t>(a.b)) * static_cast<int32_t>(off)) / static_cast<int32_t>(span);
  red   = scale_brightness(static_cast<uint32_t>(r));
  green = scale_brightness(static_cast<uint32_t>(g));
  blue  = scale_brightness(static_cast<uint32_t>(bl));
}

} // namespace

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

  TickType_t last_wake = xTaskGetTickCount();
  while (true)
  {
    const int64_t now_us = esp_timer_get_time();
    const int64_t phase_us = now_us % kCycleUs;
    const uint32_t hue_mdeg =
        static_cast<uint32_t>((phase_us * static_cast<int64_t>(kHueFullMdeg)) / kCycleUs);
    uint8_t red = 0U, green = 0U, blue = 0U;
    hue_to_rgb(hue_mdeg, red, green, blue);
    led->fill(red, green, blue);
    led->refresh();
    /* 10 ms 节拍（100 Hz），色相仍按绝对时间计算，保持 3 s 一圈不变；
       双 RMT 灯条每次 refresh 约 0.6 ms，1 ms 刷新会占 CPU0 ~18%。 */
    vTaskDelayUntil(&last_wake, pdMS_TO_TICKS(10));
  }
}
