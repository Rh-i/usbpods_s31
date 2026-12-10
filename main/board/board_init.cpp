/**
 * @file board_init.cpp
 * @brief 宿主板级初始化 — WROOM-3 N32R16 小板
 */

#include "board/board_init.hpp"

#include "esp_log.h"
#include "sdkconfig.h"

#include "board/board_cfg.hpp"
#include "device/usb/uac2.h"

namespace
{

const char *TAG = "board";

} // namespace

Status board_init(void)
{
  BspLed::Config led_config = {};
  led_config.gpio_num       = CONFIG_USBPODS_LED_GPIO;
  led_config.gpio_num_alt   = CONFIG_USBPODS_LED_GPIO_ALT;
  led_config.max_leds       = CONFIG_USBPODS_LED_COUNT;

  /* LED 只用于状态显示，初始化失败不能阻断 USB 声卡和蓝牙启动。 */
  const Status led_status = bsp_led.init(led_config);
  if (led_status != Status::OK)
  {
    ESP_LOGW(TAG, "WS2812 unavailable on GPIO%d/GPIO%d (status=%d); continuing",
             led_config.gpio_num, led_config.gpio_num_alt,
             static_cast<int>(led_status));
  }
  else
  {
    ESP_LOGI(TAG, "WS2812 ready on GPIO%d + GPIO%d, %u pixel(s) each",
             led_config.gpio_num, led_config.gpio_num_alt,
             static_cast<unsigned>(led_config.max_leds));
  }

  if (usb_device_init() != 0)
  {
    ESP_LOGE(TAG, "USB device init failed");
    return Status::IO_ERROR;
  }

  return Status::OK;
}
