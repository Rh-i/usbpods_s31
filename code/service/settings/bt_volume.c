#include "bt_volume.h"

#include "nvs.h"

#define BT_VOLUME_NS  "usbpods"
#define BT_VOLUME_KEY "btvol"
#define BT_VOLUME_DEFAULT 100U

uint8_t bt_volume_load(void)
{
    nvs_handle_t h;
    uint8_t value = BT_VOLUME_DEFAULT;
    if (nvs_open(BT_VOLUME_NS, NVS_READONLY, &h) != ESP_OK)
    {
        return BT_VOLUME_DEFAULT;
    }
    if (nvs_get_u8(h, BT_VOLUME_KEY, &value) != ESP_OK)
    {
        value = BT_VOLUME_DEFAULT;
    }
    nvs_close(h);
    return (value > 127U) ? BT_VOLUME_DEFAULT : value;
}

void bt_volume_save(uint8_t volume)
{
    if (volume > 127U) return;
    nvs_handle_t h;
    if (nvs_open(BT_VOLUME_NS, NVS_READWRITE, &h) != ESP_OK) return;
    if (nvs_set_u8(h, BT_VOLUME_KEY, volume) == ESP_OK)
    {
        (void)nvs_commit(h);
    }
    nvs_close(h);
}
