#include "input_mode.h"

#include <string.h>
#include <strings.h>

#include "nvs.h"

#define INPUT_MODE_NS  "usbpods"
#define INPUT_MODE_KEY "mode"

#ifndef USBPODS_HAVE_I2S_UART
#define USBPODS_HAVE_I2S_UART 0
#endif

bool input_mode_i2s_available(void)
{
    return USBPODS_HAVE_I2S_UART != 0;
}

const char *input_mode_name(input_mode_t mode)
{
    switch (mode)
    {
        case INPUT_MODE_USB: return "usb";
        case INPUT_MODE_I2S_UART: return "i2s";
        default: return "unknown";
    }
}

bool input_mode_parse(const char *text, input_mode_t *out)
{
    if (text == NULL || out == NULL) return false;
    if (strcasecmp(text, "usb") == 0)
    {
        *out = INPUT_MODE_USB;
        return true;
    }
    if (strcasecmp(text, "i2s") == 0 || strcasecmp(text, "i2s_uart") == 0 ||
        strcasecmp(text, "uart") == 0)
    {
        *out = INPUT_MODE_I2S_UART;
        return true;
    }
    return false;
}

input_mode_t input_mode_load(void)
{
    nvs_handle_t h;
    uint8_t value = INPUT_MODE_USB;
    if (nvs_open(INPUT_MODE_NS, NVS_READONLY, &h) != ESP_OK)
    {
        return INPUT_MODE_USB;
    }
    const esp_err_t err = nvs_get_u8(h, INPUT_MODE_KEY, &value);
    nvs_close(h);
    if (err != ESP_OK || value > INPUT_MODE_I2S_UART)
    {
        return INPUT_MODE_USB;
    }
    return (input_mode_t)value;
}

bool input_mode_save(input_mode_t mode)
{
    if (mode != INPUT_MODE_USB && mode != INPUT_MODE_I2S_UART) return false;
    if (mode == INPUT_MODE_I2S_UART && !input_mode_i2s_available()) return false;

    nvs_handle_t h;
    if (nvs_open(INPUT_MODE_NS, NVS_READWRITE, &h) != ESP_OK) return false;
    const esp_err_t err = nvs_set_u8(h, INPUT_MODE_KEY, (uint8_t)mode);
    const esp_err_t commit = (err == ESP_OK) ? nvs_commit(h) : err;
    nvs_close(h);
    return commit == ESP_OK;
}
