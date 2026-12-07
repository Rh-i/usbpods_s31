/*
 * M0 USB HS 金丝雀：usb_device_uac 最小播放工程。
 *
 * 目的：证明 S31 的 USB 2.0 HS OTG（HUSB 口）能被主机识别为 UAC2 声卡并稳定送 PCM，
 * 不接耳机、不做编码。播放数据只计数，不做任何处理。
 */

#include <stdio.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "usb_device_uac.h"

static const char *TAG = "uac_canary";

static volatile uint32_t s_spk_bytes;
static volatile uint32_t s_spk_callbacks;
static volatile uint32_t s_mic_callbacks;

static esp_err_t uac_output_cb(uint8_t *buf, size_t len, void *arg)
{
    (void)buf;
    (void)arg;
    s_spk_bytes += len;
    s_spk_callbacks++;
    return ESP_OK;
}

static esp_err_t uac_input_cb(uint8_t *buf, size_t len, size_t *bytes_read, void *arg)
{
    (void)buf;
    (void)arg;
    (void)len;
    *bytes_read = 0;
    s_mic_callbacks++;
    return ESP_OK;
}

void app_main(void)
{
    uac_device_config_t config = {
        .output_cb = uac_output_cb,
        .input_cb  = uac_input_cb,
        .cb_ctx    = NULL,
    };

    ESP_ERROR_CHECK(uac_device_init(&config));
    ESP_LOGI(TAG, "UAC2 canary ready: %d ch @ %d Hz, %d-bit, no mic",
             CONFIG_UAC_SPEAKER_CHANNEL_NUM,
             CONFIG_UAC_SAMPLE_RATE,
             CONFIG_UAC_BIT_RESOLUTION);

    while (true)
    {
        vTaskDelay(pdMS_TO_TICKS(1000));
        ESP_LOGI(TAG, "spk: %lu bytes, %lu callbacks; mic callbacks: %lu",
                 (unsigned long)s_spk_bytes,
                 (unsigned long)s_spk_callbacks,
                 (unsigned long)s_mic_callbacks);
    }
}
