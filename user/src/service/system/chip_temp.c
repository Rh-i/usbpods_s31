/**
 * @file chip_temp.c
 * @brief ESP32-S31 内部温度传感器（CPU0 settings_task 周期读取）
 *
 * 使用 ESP-IDF 6.1.1 的 esp_driver_tsens。选择 20..100 °C 档（误差 < 2 °C），
 * 覆盖正常室温到高负载芯片温度；安装/使能/读取都在 settings_task（CPU0）
 * 中执行，不占用 CPU1 音频/蓝牙实时路径。
 */

#include "service/system/chip_temp.h"

#include "driver/temperature_sensor.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "sdkconfig.h"

#include <math.h>

static const char *TAG = "chip_temp";

#define CHIP_TEMP_SAMPLE_INTERVAL_US 1000000LL
#define CHIP_TEMP_RANGE_MIN_C 20
#define CHIP_TEMP_RANGE_MAX_C 100

#if SOC_TEMP_SENSOR_SUPPORTED
static temperature_sensor_handle_t s_tsens;
static bool     s_init_attempted;
static int64_t  s_last_read_us;
static int16_t  s_last_celsius;
static bool     s_have_value;
static uint32_t s_error_count;
#endif

void chip_temp_init(void)
{
#if SOC_TEMP_SENSOR_SUPPORTED
    if (s_init_attempted)
    {
        return;
    }
    s_init_attempted = true;

    temperature_sensor_config_t cfg = TEMPERATURE_SENSOR_CONFIG_DEFAULT(
        CHIP_TEMP_RANGE_MIN_C, CHIP_TEMP_RANGE_MAX_C);
    esp_err_t err = temperature_sensor_install(&cfg, &s_tsens);
    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "temperature_sensor_install failed: %s", esp_err_to_name(err));
        s_tsens = NULL;
        return;
    }
    err = temperature_sensor_enable(s_tsens);
    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "temperature_sensor_enable failed: %s", esp_err_to_name(err));
        (void)temperature_sensor_uninstall(s_tsens);
        s_tsens = NULL;
        return;
    }
    ESP_LOGI(TAG, "internal temperature sensor ready (range %d..%d C)",
             CHIP_TEMP_RANGE_MIN_C, CHIP_TEMP_RANGE_MAX_C);
#endif
}

void chip_temp_tick(void)
{
#if SOC_TEMP_SENSOR_SUPPORTED
    if (s_tsens == NULL)
    {
        return;
    }
    const int64_t now_us = esp_timer_get_time();
    if (s_last_read_us != 0 && (now_us - s_last_read_us) < CHIP_TEMP_SAMPLE_INTERVAL_US)
    {
        return;
    }
    s_last_read_us = now_us;

    float celsius = 0.0f;
    const esp_err_t err = temperature_sensor_get_celsius(s_tsens, &celsius);
    if (err != ESP_OK)
    {
        ++s_error_count;
        if ((s_error_count & 0x1FU) == 1U)
        {
            ESP_LOGW(TAG, "temperature read failed: %s (errors=%lu)",
                     esp_err_to_name(err), (unsigned long)s_error_count);
        }
        return;
    }
    int32_t rounded = (int32_t)lroundf(celsius);
    if (rounded < -100)
    {
        rounded = -100;
    }
    else if (rounded > 150)
    {
        rounded = 150;
    }
    s_last_celsius = (int16_t)rounded;
    s_have_value = true;
#endif
}

bool chip_temp_get_celsius(int16_t *celsius)
{
#if SOC_TEMP_SENSOR_SUPPORTED
    if (celsius == NULL || !s_have_value)
    {
        return false;
    }
    *celsius = s_last_celsius;
    return true;
#else
    (void)celsius;
    return false;
#endif
}
