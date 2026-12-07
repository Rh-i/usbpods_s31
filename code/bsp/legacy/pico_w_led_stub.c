/**
 * @file pico_w_led_stub.c
 * @brief RP2350 LED/settings shim 的 S31 空实现
 *
 * LED 由 code/bsp/bsp_led.cpp 统一驱动；这里只满足 AVDTP/HCI 引擎的
 * led_set_mode() 和旧 settings shim 调用。shim 直接映射到 settings()，
 * 不再读写 Pico 裸 Flash。
 */

#include <string.h>

#include "bsp/legacy/pico_w_led.h"
#include "service/settings/settings.h"

void led_set_mode(led_mode_t m)
{
    (void)m;
}

uint8_t read_uint8_last_flash(void)
{
    return settings()->cur_slot;
}

bool write_uint8_last_flash(uint8_t value)
{
    settings()->cur_slot = value;
    settings_mark_dirty();
    return true;
}

void read_slot1_mac(uint8_t mac[MAC_LEN])
{
    memcpy(mac, settings()->slot[0].mac, MAC_LEN);
}

bool write_slot1_mac(const uint8_t mac[MAC_LEN])
{
    memcpy(settings()->slot[0].mac, mac, MAC_LEN);
    settings_mark_dirty();
    return true;
}

void read_slot2_mac(uint8_t mac[MAC_LEN])
{
    memcpy(mac, settings()->slot[1].mac, MAC_LEN);
}

bool write_slot2_mac(const uint8_t mac[MAC_LEN])
{
    memcpy(settings()->slot[1].mac, mac, MAC_LEN);
    settings_mark_dirty();
    return true;
}

bool write_slot_name(uint8_t slot, const char *name)
{
    if (slot < 1U || slot > 2U || name == NULL)
    {
        return false;
    }
    strncpy(settings()->slot[slot - 1U].name, name, SETTINGS_NAME_LEN - 1U);
    settings()->slot[slot - 1U].name[SETTINGS_NAME_LEN - 1U] = '\0';
    settings_mark_dirty();
    return true;
}

void read_slot_name(uint8_t slot, char out[SLOT_NAME_LEN])
{
    if (slot < 1U || slot > 2U || out == NULL)
    {
        return;
    }
    strncpy(out, settings()->slot[slot - 1U].name, SLOT_NAME_LEN - 1U);
    out[SLOT_NAME_LEN - 1U] = '\0';
}

uint8_t read_settings_byte(void)
{
    return settings()->usbset;
}

bool write_settings_byte(uint8_t v)
{
    settings()->usbset = v;
    settings_mark_dirty();
    return true;
}
