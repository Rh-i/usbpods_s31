/**
 * @file console.c
 * @brief USBPods S31 CDC 行命令控制台
 *
 * 输入：\n 结尾的 ASCII 行，单行 ≤128 B，大小写不敏感。
 * 输出：OK / ERR / 状态文本。
 *
 * 命令较多，完整列表由 `help` 输出。常用命令包括 status、slots、
 * connect、pair、scan、codec、slotcfg、metrics、tasks、vol、reboot。
 */

#include "console.h"
#include "console_internal.h"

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

#define CONSOLE_LINE_MAX 128U

static char   s_line[CONSOLE_LINE_MAX];
static size_t s_line_len;

static void handle_line(char *line)
{
    while (*line == ' ')
    {
        ++line;
    }

    if (console_cmd_core(line)) return;
    if (console_cmd_slots(line)) return;
    if (console_cmd_tail(line)) return;

    if (line[0] != '\0')
    {
        console_out("ERR unknown\r\n");
    }
}

static void console_scan_callback(const uint8_t mac[6], const char *name, uint8_t cod_major)
{
    console_printf("EVT SCAN %02X:%02X:%02X:%02X:%02X:%02X major=%u %s\r\n",
                   mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
                   (unsigned)cod_major, (name != NULL) ? name : "");
}

static void console_event_callback(const char *line)
{
    if (line != NULL)
    {
        console_printf("%s\r\n", line);
    }
}

void console_init(void)
{
    s_line_len = 0U;
    a2dp_source_set_scan_callback(&console_scan_callback);
    a2dp_source_set_event_callback(&console_event_callback);
}

void console_key(char cmd)
{
    if (cmd == '\r')
    {
        return;
    }

    if (cmd == '\n')
    {
        s_line[s_line_len] = '\0';
        if (s_line_len > 0U)
        {
            handle_line(s_line);
        }
        s_line_len = 0U;
        return;
    }

    if (cmd == '\b' || (uint8_t)cmd == 0x7FU)
    {
        if (s_line_len > 0U)
        {
            --s_line_len;
        }
        return;
    }

    if (s_line_len + 1U < CONSOLE_LINE_MAX)
    {
        s_line[s_line_len++] = cmd;
    }
}

void console_disconnect(void)
{
    a2dp_source_console_disconnect();
}
