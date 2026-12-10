/**
 * @file bsp_led.hpp
 * @brief ESP32-S31 BspLed — 板载 WS2812 状态灯（RMT 后端）
 *
 * @note 只负责“写像素 + 刷新”，不做灯效状态机；灯效由 tasks 层决定。
 *
 * 使用示例:
 * @code
 *   bsp_led.init({.gpio_num = 37, .max_leds = 1});
 *   bsp_led.fill(0, 0, 0);
 *   bsp_led.set_rgb(0, 8, 0, 0);
 *   bsp_led.refresh();
 * @endcode
 */

#ifndef __USBPODS_BSP_LED_HPP__
#define __USBPODS_BSP_LED_HPP__

#include <stdint.h>

#include "led_strip.h"
#include "service/system/status_code.hpp"

class BspLed final
{
public:
  /** WS2812 配置。两路数据引脚驱动相同的颜色，兼容不同板子的 LED 引脚。 */
  struct Config
  {
    int      gpio_num      = -1;                 ///< 主数据引脚
    int      gpio_num_alt  = -1;                 ///< 第二数据引脚；-1 表示不启用
    uint32_t max_leds      = 1U;                 ///< 每路灯珠数量
    uint32_t resolution_hz = 10U * 1000U * 1000U; ///< RMT 分辨率，WS2812 用 10 MHz
  };

  BspLed()  = default;
  ~BspLed() = default;

  /**
   * @brief 初始化 RMT 通道并清空灯珠
   * @param cfg GPIO / 灯珠数量
   * @return Status::OK 成功；BAD_ARG 参数非法；IO_ERROR RMT 创建失败
   */
  Status init(const Config &cfg);

  /**
   * @brief 设置单个像素（只写内存，不刷新）
   * @param index 像素下标
   * @param red   红色 0–255
   * @param green 绿色 0–255
   * @param blue  蓝色 0–255
   */
  Status set_rgb(uint32_t index, uint8_t red, uint8_t green, uint8_t blue);

  /** @brief 所有像素写同一颜色（只写内存，不刷新） */
  Status fill(uint8_t red, uint8_t green, uint8_t blue);

  /** @brief 把内存颜色刷新到灯珠 */
  Status refresh();

  /** @brief 全部熄灭并立即刷新 */
  Status off();

private:
  static constexpr uint8_t kMaxStrips = 2U;

  led_strip_handle_t _strips[kMaxStrips] = {};
  uint8_t            _strip_count        = 0U;
  uint32_t           _max_leds           = 0U;
};

#endif /* __USBPODS_BSP_LED_HPP__ */
