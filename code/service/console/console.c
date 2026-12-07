/**
 * @file console.c
 * @brief USBPods S31 CDC 行命令控制台
 *
 * 输入：\n 结尾的 ASCII 行，单行 ≤128 B，大小写不敏感。
 * 输出：OK / ERR / 状态文本。
 *
 * 命令：
 *   help                    命令列表
 *   status                  连接/码流/音量/流状态
 *   scan                    启动 10 s inquiry
 *   pair <aa:bb:cc:dd:ee:ff> 连接指定设备
 *   disconnect              断开当前链路
 *   vol <0-127>             设置 AVRCP 绝对音量
 *   reboot                  重启
 */

#include "console.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "device/bt/btstack_avdtp_source.h"
#include "device/bt/codec/codec.h"
#include "device/usb/uac2.h"
#include "device/usb/usb_serial.h"
#include "service/system/cpu_stats.h"
#include "service/settings/pair_slots.h"
#include "service/settings/settings.h"
#include "service/settings/tx_power.h"

#include "esp_partition.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"

#define CONSOLE_LINE_MAX 128U

static char   s_line[CONSOLE_LINE_MAX];
static size_t s_line_len;

static void console_write(const char *text)
{
    if (text != NULL)
    {
        usb_serial_write(text, strlen(text));
    }
}

static void console_printf(const char *fmt, ...)
{
    char    buf[192];
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    if (n > 0)
    {
        size_t len = (size_t)n;
        if (len >= sizeof(buf))
        {
            len = sizeof(buf) - 1U;
        }
        usb_serial_write(buf, len);
    }
}

void console_show_menu(void)
{
    console_write("commands:\r\n"
                  "  help\r\n"
                  "  status / stats / metrics / store\r\n"
                  "  scan                  (manual, reports EVT SCAN)\r\n"
                  "  slots                 (4 pairing slots)\r\n"
                  "  connect <1-4>\r\n"
                  "  pair <1-4> <aa:bb:cc:dd:ee:ff>\r\n"
                  "  pair <aa:bb:cc:dd:ee:ff>       (legacy)\r\n"
                  "  forget <1-4> | forget <mac>\r\n"
                  "  rename <1-4> <name>\r\n"
                  "  list\r\n"
                  "  codec aac on|off\r\n"
                  "  codec ldac on|off\r\n"
                  "  ldac auto|330|660|990\r\n"
                  "  txpower auto|<dBm>\r\n"
                  "  disconnect\r\n"
                  "  vol <0-127>\r\n"
                  "  factory\r\n"
                  "  reboot\r\n");
}

static bool parse_mac(const char *text, uint8_t mac[6])
{
    unsigned int v[6];
    if (sscanf(text, "%x:%x:%x:%x:%x:%x",
               &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6)
    {
        return false;
    }
    for (int i = 0; i < 6; ++i)
    {
        if (v[i] > 0xFFU)
        {
            return false;
        }
        mac[i] = (uint8_t)v[i];
    }
    return true;
}

static void handle_line(char *line)
{
    while (*line == ' ')
    {
        ++line;
    }

    if (strcmp(line, "help") == 0)
    {
        console_show_menu();
        return;
    }

    if (strcmp(line, "status") == 0)
    {
        char mac[18] = "--";
        const uint8_t *peer = a2dp_source_peer_addr();
        if (a2dp_source_con_handle() != 0U && peer != NULL)
        {
            snprintf(mac, sizeof(mac), "%02X:%02X:%02X:%02X:%02X:%02X",
                     peer[0], peer[1], peer[2], peer[3], peer[4], peer[5]);
        }
#ifdef HAVE_LDAC
        int ldac_live = codec_ldac_live_kbps();
        const int ldac_mode = codec_ldac_setting_kbps();
#else
        const int ldac_live = 0;
        const int ldac_mode = 0;
#endif
        console_printf("status: connected=%d handle=0x%04x slot=%u mac=%s codec=%u vol=%u ldac=%d ldac_mode=%d stream=%d playing=%d\r\n",
                       get_a2dp_connected_flag() ? 1 : 0,
                       a2dp_source_con_handle(),
                       (unsigned)pair_slots_cur(),
                       mac,
                       (unsigned)(get_a2dp_connected_flag() ? get_cur_codec() : 0U),
                       (unsigned)get_bt_volume(),
                       ldac_live,
                       ldac_mode,
                       check_is_streaming() ? 1 : 0,
                       a2dp_source_is_playing() ? 1 : 0);
        return;
    }

    if (strcmp(line, "stats") == 0)
    {
        console_printf("stats: tx_pkts=%lu push_drops=%lu send_fails=%lu\r\n",
                       (unsigned long)a2dp_source_tx_packets(),
                       (unsigned long)a2dp_source_push_drops(),
                       (unsigned long)a2dp_source_send_failures());
        return;
    }

    if (strcmp(line, "metrics") == 0)
    {
        uint32_t usb_rate = 0U;
        uint8_t  usb_bits = 0U;
        uint8_t  usb_ch = 0U;
        usb_audio_get_format(&usb_rate, &usb_bits, &usb_ch);

        const uint8_t codec = get_cur_codec();
        const int codec_rate = a2dp_source_current_sample_rate();
        int kbps = 0;
#ifdef HAVE_LDAC
        if (codec == CODEC_ID_LDAC)
        {
            kbps = codec_ldac_live_kbps();
        }
        const int ldac_mode = codec_ldac_setting_kbps();
#else
        const int ldac_mode = 0;
#endif
#ifdef HAVE_AAC_FDK
        if (codec == CODEC_ID_AAC)
        {
            kbps = codec_aac_live_kbps();
        }
#endif
        char txpwr[10];
        if (tx_power_is_auto())
        {
            snprintf(txpwr, sizeof(txpwr), "auto");
        }
        else
        {
            snprintf(txpwr, sizeof(txpwr), "%d", (int)tx_power_dbm());
        }
        console_printf("metrics: cpu0=%u cpu1=%u usb_rate=%lu usb_bits=%u usb_ch=%u codec=%u codec_rate=%d kbps=%d ldac_mode=%d txpwr=%s\r\n",
                       (unsigned)cpu_stats_core0(),
                       (unsigned)cpu_stats_core1(),
                       (unsigned long)usb_rate,
                       (unsigned)usb_bits,
                       (unsigned)usb_ch,
                       (unsigned)codec,
                       codec_rate,
                       kbps,
                       ldac_mode,
                       txpwr);
        return;
    }

    if (strcmp(line, "store") == 0)
    {
        nvs_stats_t stats = {0};
        size_t used_entries = 0U;
        nvs_handle_t h;

        if (nvs_get_stats(NULL, &stats) != ESP_OK)
        {
            console_write("ERR store\r\n");
            return;
        }
        if (nvs_open("usbpods", NVS_READONLY, &h) == ESP_OK)
        {
            (void)nvs_get_used_entry_count(h, &used_entries);
            nvs_close(h);
        }
        console_printf("STORE nvs_used=%u nvs_free=%u nvs_total=%u entries=%u slots=%u linkkeys_est=%u\r\n",
                       (unsigned)stats.used_entries,
                       (unsigned)stats.free_entries,
                       (unsigned)stats.total_entries,
                       (unsigned)used_entries,
                       (unsigned)pair_slots_blob_size(),
                       (unsigned)(pair_slots_count() * 67U));
        return;
    }

    if (strcmp(line, "slots") == 0)
    {
        for (uint8_t i = 1U; i <= PAIR_SLOT_COUNT; ++i)
        {
            pair_slot_t ps;
            if (pair_slots_get(i, &ps))
            {
                console_printf("SLOT %u used=1 cur=%u mac=%02X:%02X:%02X:%02X:%02X:%02X name=%s\r\n",
                               (unsigned)i,
                               (pair_slots_cur() == i) ? 1U : 0U,
                               ps.mac[0], ps.mac[1], ps.mac[2],
                               ps.mac[3], ps.mac[4], ps.mac[5],
                               ps.name);
            }
            else
            {
                console_printf("SLOT %u used=0 cur=%u mac=-- name=\r\n",
                               (unsigned)i,
                               (pair_slots_cur() == i) ? 1U : 0U);
            }
        }
        return;
    }

    if (strcmp(line, "list") == 0)
    {
        user_settings_t *cfg = settings();
        bool any = false;
        for (uint8_t i = 0U; i < SETTINGS_SAVED_N; ++i)
        {
            const uint8_t *mac = cfg->saved[i].mac;
            if ((mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) == 0U)
            {
                break;
            }
            console_printf("%u: %02X:%02X:%02X:%02X:%02X:%02X %s\r\n",
                           (unsigned)(i + 1U),
                           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
                           cfg->saved[i].name);
            any = true;
        }
        if (!any)
        {
            console_write("list: empty\r\n");
        }
        return;
    }

    if (strncmp(line, "forget ", 7) == 0)
    {
        const char *arg = line + 7;
        char *end = NULL;
        const unsigned long slot = strtoul(arg, &end, 10);
        pair_slot_t ps;
        if (end != arg && *end == '\0' &&
            slot >= 1U && slot <= PAIR_SLOT_COUNT)
        {
            if (!pair_slots_get((uint8_t)slot, &ps))
            {
                console_write("ERR slot\r\n");
                return;
            }
            a2dp_source_forget_slot((uint8_t)slot);
            console_printf("OK forget %lu\r\n", slot);
            return;
        }

        uint8_t mac[6];
        if (!parse_mac(arg, mac))
        {
            console_write("ERR mac\r\n");
            return;
        }
        a2dp_source_forget_addr(mac);
        console_write("OK forget\r\n");
        return;
    }

    if (strncmp(line, "codec ", 6) == 0)
    {
        const char *arg = line + 6;
        if (strcmp(arg, "aac on") == 0)
        {
            a2dp_source_set_aac_enabled(true);
            console_write("OK codec aac on\r\n");
        }
        else if (strcmp(arg, "aac off") == 0)
        {
            a2dp_source_set_aac_enabled(false);
            console_write("OK codec aac off\r\n");
        }
        else if (strcmp(arg, "ldac on") == 0)
        {
            a2dp_source_set_ldac_enabled(true);
            console_write("OK codec ldac on\r\n");
        }
        else if (strcmp(arg, "ldac off") == 0)
        {
            a2dp_source_set_ldac_enabled(false);
            console_write("OK codec ldac off\r\n");
        }
        else
        {
            console_write("ERR codec\r\n");
        }
        return;
    }

    if (strncmp(line, "ldac ", 5) == 0)
    {
        const char *arg = line + 5;
        int kbps;
        if (strcmp(arg, "auto") == 0)
        {
            kbps = 0;
        }
        else
        {
            kbps = atoi(arg);
        }
        if (kbps != 0 && kbps != 330 && kbps != 660 && kbps != 990)
        {
            console_write("ERR ldac\r\n");
            return;
        }
        a2dp_source_set_ldac_quality((uint16_t)kbps);
        if (kbps == 0)
        {
            console_write("OK ldac auto\r\n");
        }
        else
        {
            console_printf("OK ldac %d\r\n", kbps);
        }
        return;
    }

    if (strcmp(line, "scan") == 0)
    {
        a2dp_source_scan_manual();
        console_write("OK scan\r\n");
        return;
    }

    if (strncmp(line, "connect ", 8) == 0)
    {
        const char *arg = line + 8;
        char *end = NULL;
        const unsigned long slot = strtoul(arg, &end, 10);
        pair_slot_t ps;
        if (end == arg || *end != '\0' ||
            slot < 1U || slot > PAIR_SLOT_COUNT ||
            !pair_slots_get((uint8_t)slot, &ps))
        {
            console_write("ERR slot\r\n");
            return;
        }
        a2dp_source_connect_slot((uint8_t)slot);
        console_printf("OK connect %lu\r\n", slot);
        return;
    }

    if (strncmp(line, "pair ", 5) == 0)
    {
        const char *arg = line + 5;
        char *end = NULL;
        const unsigned long slot = strtoul(arg, &end, 10);

        /* 新格式：pair <slot> <mac> */
        if (end != arg && *end == ' ' &&
            slot >= 1U && slot <= PAIR_SLOT_COUNT)
        {
            uint8_t mac[6];
            if (!parse_mac(end + 1, mac))
            {
                console_write("ERR mac\r\n");
                return;
            }
            a2dp_source_pair_slot((uint8_t)slot, mac);
            console_printf("OK pair %lu\r\n", slot);
            return;
        }

        /* 旧格式：pair <mac> */
        uint8_t mac[6];
        if (!parse_mac(arg, mac))
        {
            console_write("ERR mac\r\n");
            return;
        }
        a2dp_source_connect_addr(mac);
        console_write("OK pair\r\n");
        return;
    }

    if (strncmp(line, "txpower ", 8) == 0)
    {
        const char *arg = line + 8;
        if (strcmp(arg, "auto") == 0)
        {
            tx_power_set_auto();
            console_write("OK txpower auto\r\n");
        }
        else
        {
            const int dbm = atoi(arg);
            if (!tx_power_set_dbm((int8_t)dbm))
            {
                console_write("ERR range\r\n");
                return;
            }
            console_printf("OK txpower %d\r\n", dbm);
        }
        console_write("NOTE next connection\r\n");
        return;
    }

    if (strncmp(line, "rename ", 7) == 0)
    {
        const char *arg = line + 7;
        char *end = NULL;
        const unsigned long slot = strtoul(arg, &end, 10);
        if (end == arg || *end != ' ' ||
            slot < 1U || slot > PAIR_SLOT_COUNT)
        {
            console_write("ERR slot\r\n");
            return;
        }
        if (pair_slots_rename((uint8_t)slot, end + 1))
        {
            console_printf("OK rename %lu\r\n", slot);
        }
        else
        {
            console_write("ERR slot\r\n");
        }
        return;
    }

    if (strcmp(line, "disconnect") == 0)
    {
        a2dp_source_user_disconnect();
        console_write("OK disconnect\r\n");
        return;
    }

    if (strncmp(line, "vol ", 4) == 0)
    {
        const int volume = atoi(line + 4);
        if (volume < 0 || volume > 127)
        {
            console_write("ERR range\r\n");
            return;
        }
        set_bt_volume((int16_t)volume);
        console_printf("OK vol %d\r\n", volume);
        return;
    }

    if (strcmp(line, "factory") == 0)
    {
        console_write("OK factory\r\n");
        const esp_partition_t *nvs = esp_partition_find_first(
            ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS, NULL);
        if (nvs != NULL)
        {
            (void)esp_partition_erase_range(nvs, 0, nvs->size);
        }
        vTaskDelay(pdMS_TO_TICKS(200));
        esp_restart();
        return;
    }

    if (strcmp(line, "reboot") == 0)
    {
        console_write("OK reboot\r\n");
        (void)settings_flush();
        vTaskDelay(pdMS_TO_TICKS(100));
        esp_restart();
        return;
    }

    if (line[0] != '\0')
    {
        console_write("ERR unknown\r\n");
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
