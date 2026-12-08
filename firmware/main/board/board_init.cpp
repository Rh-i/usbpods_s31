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
  led_config.max_leds       = CONFIG_USBPODS_LED_COUNT;

  const Status status = bsp_led.init(led_config);
  if (status != Status::OK)
  {
    ESP_LOGE(TAG, "WS2812 init failed on GPIO%d (status=%d)",
             led_config.gpio_num, static_cast<int>(status));
    return status;
  }

  ESP_LOGI(TAG, "WS2812 ready on GPIO%d, %u pixel(s)",
           led_config.gpio_num, static_cast<unsigned>(led_config.max_leds));

  if (usb_device_init() != 0)
  {
    ESP_LOGE(TAG, "USB device init failed");
    return Status::IO_ERROR;
  }

  return Status::OK;
}
