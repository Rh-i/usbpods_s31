#include "bt_core_mode.h"

#include <string.h>
#include <strings.h>

#include "nvs.h"

#define BT_CORE_MODE_NS "usbpods"
#define BT_CORE_MODE_KEY "btmode"

bt_core_mode_t bt_core_mode_load(void)
{
    nvs_handle_t h;
    uint8_t value = BT_CORE_NORMAL;
    if (nvs_open(BT_CORE_MODE_NS, NVS_READONLY, &h) != ESP_OK) return BT_CORE_NORMAL;
    if (nvs_get_u8(h, BT_CORE_MODE_KEY, &value) != ESP_OK ||
        value > (uint8_t)BT_CORE_LHDC)
    {
        value = BT_CORE_NORMAL;
    }
    nvs_close(h);
    return (bt_core_mode_t)value;
}

const char *bt_core_mode_name(bt_core_mode_t mode)
{
    return (mode == BT_CORE_LHDC) ? "lhdc" : "normal";
}

bool bt_core_mode_parse(const char *text, bt_core_mode_t *out)
{
    if (text == NULL || out == NULL) return false;
    if (strcasecmp(text, "normal") == 0 || strcasecmp(text, "cpu1") == 0)
    {
        *out = BT_CORE_NORMAL;
        return true;
    }
    if (strcasecmp(text, "lhdc") == 0 || strcasecmp(text, "cpu0") == 0)
    {
        *out = BT_CORE_LHDC;
        return true;
    }
    return false;
}

bool bt_core_mode_save(bt_core_mode_t mode)
{
    if (mode != BT_CORE_NORMAL && mode != BT_CORE_LHDC) return false;
    nvs_handle_t h;
    if (nvs_open(BT_CORE_MODE_NS, NVS_READWRITE, &h) != ESP_OK) return false;
    esp_err_t err = nvs_set_u8(h, BT_CORE_MODE_KEY, (uint8_t)mode);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err == ESP_OK;
}

uint8_t bt_core_mode_btstack_core(bt_core_mode_t mode)
{
    return (mode == BT_CORE_LHDC) ? 0U : 1U;
}

uint8_t bt_core_mode_controller_core(bt_core_mode_t mode)
{
    return (mode == BT_CORE_LHDC) ? 0U : 1U;
}

uint8_t bt_core_mode_eld_core(bt_core_mode_t mode)
{
    /* normal: BT/controller take CPU1, encode ELD on CPU0.
       lhdc: BT/controller on CPU0, ELD stays on CPU1. */
    return (mode == BT_CORE_LHDC) ? 1U : 0U;
}

bool bt_core_mode_lhdc_enabled(bt_core_mode_t mode)
{
    return mode == BT_CORE_LHDC;
}
