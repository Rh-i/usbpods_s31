/**
 * @file bsp_led.cpp
 * @brief ESP32-S31 BspLed 实现 — WS2812 / RMT
 */

#include "bsp/bsp_led.hpp"

#include "esp_log.h"

namespace
{

const char *TAG = "bsp_led";

/** @brief 把 esp_err_t 收敛成库内 Status，避免上层直接依赖 ESP-IDF 错误码 */
Status from_esp_err(esp_err_t err)
{
  return (err == ESP_OK) ? Status::OK : Status::IO_ERROR;
}

} // namespace

Status BspLed::init(const Config &cfg)
{
  if (cfg.gpio_num < 0 || cfg.max_leds == 0U)
  {
    return Status::BAD_ARG;
  }

  led_strip_config_t strip_config   = {};
  strip_config.strip_gpio_num       = cfg.gpio_num;
  strip_config.max_leds             = cfg.max_leds;
  strip_config.led_model            = LED_MODEL_WS2812;

  led_strip_rmt_config_t rmt_config = {};
  rmt_config.resolution_hz          = cfg.resolution_hz;
  rmt_config.flags.with_dma         = false;

  const esp_err_t err = led_strip_new_rmt_device(&strip_config, &rmt_config, &_strip);
  if (err != ESP_OK)
  {
    ESP_LOGE(TAG, "RMT init failed on GPIO%d: %s", cfg.gpio_num, esp_err_to_name(err));
    _strip = nullptr;
    return Status::IO_ERROR;
  }

  _max_leds = cfg.max_leds;
  return off();
}

Status BspLed::set_rgb(uint32_t index, uint8_t red, uint8_t green, uint8_t blue)
{
  if (_strip == nullptr)
  {
    return Status::NOT_INIT;
  }
  if (index >= _max_leds)
  {
    return Status::BAD_ARG;
  }
  return from_esp_err(led_strip_set_pixel(_strip, index, red, green, blue));
}

Status BspLed::fill(uint8_t red, uint8_t green, uint8_t blue)
{
  if (_strip == nullptr)
  {
    return Status::NOT_INIT;
  }

  for (uint32_t index = 0U; index < _max_leds; ++index)
  {
    const Status status = set_rgb(index, red, green, blue);
    if (status != Status::OK)
    {
      return status;
    }
  }
  return Status::OK;
}

Status BspLed::refresh()
{
  if (_strip == nullptr)
  {
    return Status::NOT_INIT;
  }
  return from_esp_err(led_strip_refresh(_strip));
}

Status BspLed::off()
{
  if (_strip == nullptr)
  {
    return Status::NOT_INIT;
  }
  return from_esp_err(led_strip_clear(_strip));
}
