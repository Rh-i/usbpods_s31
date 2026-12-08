#include "console_internal.h"
#include "console.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "btstack.h"
#include "device/bt/btstack_avdtp_source.h"
#include "device/bt/codec/codec.h"
#include "device/usb/uac2.h"
#include "device/usb/usb_serial.h"
#include "service/system/cpu_stats.h"
#include "service/mode/input_mode.h"
#include "service/mode/bt_core_mode.h"
#include "service/settings/bt_volume.h"
#include "service/settings/pair_slots.h"
#include "service/settings/settings.h"
#include "service/settings/tx_power.h"

#include "esp_heap_caps.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "nvs.h"

bool console_cmd_tail(const char *line)
{
    if (strcmp(line, "txpower") == 0)
    {
        if (tx_power_is_auto())
        {
            console_out("TXPOWER auto\r\n");
        }
        else
        {
            console_printf("TXPOWER %d\r\n", (int)tx_power_dbm());
        }
        console_out("TXPOWER_VALUES auto,4,8,12,14,18\r\n");
        return true;
    }

    if (strncmp(line, "txpower ", 8) == 0)
    {
        const char *arg = line + 8;
        if (strcmp(arg, "auto") == 0)
        {
            tx_power_set_auto();
            console_out("OK txpower auto\r\n");
        }
        else
        {
            const int dbm = atoi(arg);
            if (!tx_power_set_dbm((int8_t)dbm))
            {
                console_out("ERR range\r\n");
                return true;
            }
            console_printf("OK txpower %d\r\n", dbm);
        }
        console_out("NOTE next connection\r\n");
        return true;
    }

    if (strncmp(line, "rename ", 7) == 0)
    {
        const char *arg = line + 7;
        char *end = NULL;
        const unsigned long slot = strtoul(arg, &end, 10);
        if (end == arg || *end != ' ' ||
            slot < 1U || slot > PAIR_SLOT_COUNT)
        {
            console_out("ERR slot\r\n");
            return true;
        }
        if (pair_slots_rename((uint8_t)slot, end + 1))
        {
            console_printf("OK rename %lu\r\n", slot);
        }
        else
        {
            console_out("ERR slot\r\n");
        }
        return true;
    }

    if (strcmp(line, "disconnect") == 0)
    {
        a2dp_source_user_disconnect();
        console_out("OK disconnect\r\n");
        return true;
    }

    if (strncmp(line, "volpct ", 7) == 0)
    {
        const int pct = atoi(line + 7);
        if (pct < 0 || pct > 100)
        {
            console_out("ERR volpct 0-100\r\n");
            return true;
        }
        const uint8_t raw = (uint8_t)(((uint16_t)pct * 127U + 50U) / 100U);
        set_bt_volume((int16_t)raw);
        bt_volume_save(raw);
        console_printf("OK volpct %d%%\r\n", pct);
        return true;
    }

    if (strncmp(line, "vol ", 4) == 0)
    {
        const int volume = atoi(line + 4);
        if (volume < 0 || volume > 127)
        {
            console_out("ERR range\r\n");
            return true;
        }
        set_bt_volume((int16_t)volume);
        bt_volume_save((uint8_t)volume);
        console_printf("OK vol %d\r\n", volume);
        return true;
    }

    if (strcmp(line, "factory") == 0)
    {
        console_out("OK factory\r\n");
        const esp_partition_t *nvs = esp_partition_find_first(
            ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS, NULL);
        if (nvs != NULL)
        {
            (void)esp_partition_erase_range(nvs, 0, nvs->size);
        }
        vTaskDelay(pdMS_TO_TICKS(200));
        esp_restart();
        return true;
    }

    if (strcmp(line, "reboot") == 0)
    {
        console_out("OK reboot\r\n");
        (void)settings_flush();
        vTaskDelay(pdMS_TO_TICKS(100));
        esp_restart();
        return true;
    }

    if (line[0] != '\0')
    {
        console_out("ERR unknown\r\n");
    }
    return false;
}
