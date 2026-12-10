/**
 * @file bsp_led.cpp
 * @brief ESP32-S31 BspLed 实现 — WS2812 / RMT
 */

#include "bsp/bsp_led.hpp"

#include "esp_log.h"

namespace
{

const char *TAG = "bsp_led";

} // namespace

Status BspLed::init(const Config &cfg)
{
  _strip_count = 0U;
  _max_leds    = 0U;
  for (uint8_t i = 0U; i < kMaxStrips; ++i)
  {
    _strips[i] = nullptr;
  }

  if (cfg.gpio_num < 0 || cfg.max_leds == 0U)
  {
    return Status::BAD_ARG;
  }

  const int gpios[kMaxStrips] = {cfg.gpio_num, cfg.gpio_num_alt};
  for (uint8_t i = 0U; i < kMaxStrips; ++i)
  {
    const int gpio = gpios[i];
    if (gpio < 0)
    {
      continue;
    }
    if (i > 0U && gpio == cfg.gpio_num)
    {
      ESP_LOGW(TAG, "second WS2812 GPIO%d duplicates the primary pin; skipped", gpio);
      continue;
    }

    led_strip_config_t strip_config = {};
    strip_config.strip_gpio_num     = gpio;
    strip_config.max_leds           = cfg.max_leds;
    strip_config.led_model          = LED_MODEL_WS2812;

    led_strip_rmt_config_t rmt_config = {};
    rmt_config.resolution_hz          = cfg.resolution_hz;
    rmt_config.flags.with_dma         = false;

    led_strip_handle_t strip = nullptr;
    const esp_err_t err = led_strip_new_rmt_device(&strip_config, &rmt_config, &strip);
    if (err != ESP_OK)
    {
      ESP_LOGE(TAG, "RMT init failed on GPIO%d: %s", gpio, esp_err_to_name(err));
      continue;
    }

    ESP_LOGI(TAG, "RMT ready on GPIO%d", gpio);
    _strips[_strip_count++] = strip;
  }

  if (_strip_count == 0U)
  {
    ESP_LOGE(TAG, "no WS2812 initialized (primary GPIO%d)", cfg.gpio_num);
    return Status::IO_ERROR;
  }

  _max_leds = cfg.max_leds;
  return off();
}

Status BspLed::set_rgb(uint32_t index, uint8_t red, uint8_t green, uint8_t blue)
{
  if (_strip_count == 0U)
  {
    return Status::NOT_INIT;
  }
  if (index >= _max_leds)
  {
    return Status::BAD_ARG;
  }

  Status status = Status::OK;
  for (uint8_t i = 0U; i < _strip_count; ++i)
  {
    if (led_strip_set_pixel(_strips[i], index, red, green, blue) != ESP_OK &&
        status == Status::OK)
    {
      status = Status::IO_ERROR;
    }
  }
  return status;
}

Status BspLed::fill(uint8_t red, uint8_t green, uint8_t blue)
{
  if (_strip_count == 0U)
  {
    return Status::NOT_INIT;
  }

  Status status = Status::OK;
  for (uint8_t i = 0U; i < _strip_count; ++i)
  {
    for (uint32_t index = 0U; index < _max_leds; ++index)
    {
      if (led_strip_set_pixel(_strips[i], index, red, green, blue) != ESP_OK &&
          status == Status::OK)
      {
        status = Status::IO_ERROR;
      }
    }
  }
  return status;
}

Status BspLed::refresh()
{
  if (_strip_count == 0U)
  {
    return Status::NOT_INIT;
  }

  Status status = Status::OK;
  for (uint8_t i = 0U; i < _strip_count; ++i)
  {
    if (led_strip_refresh(_strips[i]) != ESP_OK && status == Status::OK)
    {
      status = Status::IO_ERROR;
    }
  }
  return status;
}

Status BspLed::off()
{
  if (_strip_count == 0U)
  {
    return Status::NOT_INIT;
  }

  Status status = Status::OK;
  for (uint8_t i = 0U; i < _strip_count; ++i)
  {
    if (led_strip_clear(_strips[i]) != ESP_OK && status == Status::OK)
    {
      status = Status::IO_ERROR;
    }
  }
  return status;
}
