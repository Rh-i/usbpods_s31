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

static void console_write(const char *text)
{
    if (text != NULL)
    {
        usb_serial_write(text, strlen(text));
    }
}

static const char *codec_caps_text(uint8_t caps, char *buf, size_t len)
{
    if (caps == 0U)
    {
        snprintf(buf, len, "--");
        return buf;
    }
    buf[0] = '\0';
    size_t used = 0U;
    const struct { uint8_t bit; const char *name; } map[] = {
        {PAIR_CAPS_LDAC, "LDAC"}, {PAIR_CAPS_LHDC, "LHDC"},
        {PAIR_CAPS_AACELD, "AAC-ELD"}, {PAIR_CAPS_AAC, "AAC"},
        {PAIR_CAPS_SBC, "SBC"},
    };
    for (size_t i = 0U; i < sizeof(map) / sizeof(map[0]); ++i)
    {
        if ((caps & map[i].bit) == 0U)
        {
            continue;
        }
        const int n = snprintf(buf + used, len - used, "%s%s",
                               used ? "," : "", map[i].name);
        if (n <= 0 || (size_t)n >= len - used)
        {
            break;
        }
        used += (size_t)n;
    }
    return buf;
}

static int slot_ldac_kbps(uint8_t q)
{
    switch (q)
    {
        case 1:  return 330;
        case 3:  return 990;
        case 4:  return 0;     /* auto */
        default: return 660;
    }
}

static int slot_lhdc_kbps(uint8_t r)
{
    switch (r)
    {
        case 1:  return 256;
        case 2:  return 400;
        case 3:  return 500;
        case 4:  return 900;
        case 5:  return 1000;
        default: return 0;     /* auto */
    }
}

static void slot_codec_text(uint8_t dis, char *buf, size_t len)
{
    buf[0] = '\0';
    size_t used = 0U;
    const struct { uint8_t id; const char *name; } map[] = {
        {CODEC_ID_LDAC, "LDAC"}, {CODEC_ID_LHDC, "LHDC"},
        {CODEC_ID_AACELD, "AAC-ELD"}, {CODEC_ID_AAC, "AAC"},
        {CODEC_ID_SBC, "SBC"},
    };
    for (size_t i = 0U; i < sizeof(map) / sizeof(map[0]); ++i)
    {
        if ((dis & (uint8_t)(1U << map[i].id)) != 0U)
        {
            continue;
        }
        const int n = snprintf(buf + used, len - used, "%s%s",
                               used ? "," : "", map[i].name);
        if (n <= 0 || (size_t)n >= len - used)
        {
            break;
        }
        used += (size_t)n;
    }
    if (buf[0] == '\0')
    {
        snprintf(buf, len, "SBC");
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
                  "  codec aac on|off | aac-eld on|off | ldac on|off | lhdc on|off\r\n"
                  "  ldac auto|330|660|990\r\n"
                  "  lhdc auto|256|400|500|900|1000\r\n"
                  "  slotcfg <1-4> [codec ...|ldac ...|lhdc ...|tx ...]\r\n"
                  "  usbfmt <rate> <16|24>  (host TUI applies the format)\r\n"
                  "  txpower auto|<dBm>\r\n"
                  "  disconnect\r\n"
                  "  vol <0-127> / volpct <0-100>\r\n  btmode [normal|lhdc]\r\n"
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

/* 只读诊断：每任务核心/优先级/CPU%/栈余量。用于确认双核归属，
   不进入音频热路径。阻塞 console 任务约 1 秒。 */
static void console_print_tasks(void)
{
    static TaskStatus_t before[32];
    static TaskStatus_t after[32];
    const UBaseType_t max_tasks = (UBaseType_t)(sizeof(before) / sizeof(before[0]));
    const UBaseType_t n1 = uxTaskGetSystemState(before, max_tasks, NULL);
    const int64_t t0 = esp_timer_get_time();
    vTaskDelay(pdMS_TO_TICKS(1000));
    const int64_t t1 = esp_timer_get_time();
    const UBaseType_t n2 = uxTaskGetSystemState(after, max_tasks, NULL);
    const uint64_t window = (t1 > t0) ? (uint64_t)(t1 - t0) : 1U;

    console_printf("TASK name             core prio cpu%% stack\r\n");
    for (UBaseType_t i = 0; i < n2; ++i)
    {
        uint32_t prev = 0U;
        for (UBaseType_t j = 0; j < n1; ++j)
        {
            if (before[j].xHandle == after[i].xHandle)
            {
                prev = before[j].ulRunTimeCounter;
                break;
            }
        }
        const uint32_t delta = after[i].ulRunTimeCounter - prev;
        const uint32_t cpu = (uint32_t)(((uint64_t)delta * 100U) / window);
        const BaseType_t core = xTaskGetCoreID(after[i].xHandle);
        char core_text[16];
        if (core == tskNO_AFFINITY)
        {
            snprintf(core_text, sizeof(core_text), "ANY");
        }
        else
        {
            snprintf(core_text, sizeof(core_text), "%d", (int)core);
        }
        console_printf("TASK %-16s %4s %4u %4lu %5u\r\n",
                       after[i].pcTaskName,
                       core_text,
                       (unsigned)after[i].uxCurrentPriority,
                       (unsigned long)cpu,
                       (unsigned)after[i].usStackHighWaterMark);
    }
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
        console_printf("status: connected=%d handle=0x%04x slot=%u mac=%s codec=%u vol=%u volpct=%u ldac=%d ldac_mode=%d stream=%d playing=%d\r\n",
                       get_a2dp_connected_flag() ? 1 : 0,
                       a2dp_source_con_handle(),
                       (unsigned)pair_slots_cur(),
                       mac,
                       (unsigned)(get_a2dp_connected_flag() ? get_cur_codec() : 0U),
                       (unsigned)get_bt_volume(),
                       (unsigned)get_bt_volume_pct(),
                       ldac_live,
                       ldac_mode,
                       check_is_streaming() ? 1 : 0,
                       a2dp_source_is_playing() ? 1 : 0);
        return;
    }

    if (strncmp(line, "usbfmt", 6) == 0)
    {
        unsigned rate = 0U, bits = 0U;
        if (sscanf(line + 6, "%u %u", &rate, &bits) != 2 ||
            (bits != 16U && bits != 24U))
        {
            console_write("ERR usbfmt\r\n");
            return;
        }
        if (!usb_audio_request_format((uint32_t)rate, (uint8_t)bits))
        {
            console_write("ERR usbfmt (unsupported rate/bit)\r\n");
            return;
        }
        console_printf("OK usbfmt %u %u (host TUI applies)\r\n", rate, bits);
        return;
    }

    if (strncmp(line, "pkt ", 4) == 0)
    {
        if (a2dp_source_con_handle() == 0U)
        {
            console_write("ERR no link\r\n");
            return;
        }
        uint16_t types = 0U;
        if (strcmp(line + 4, "3dh5") == 0)      types = 0x2000U;
        else if (strcmp(line + 4, "2dh5") == 0) types = 0x1000U;
        else if (strcmp(line + 4, "edr5") == 0) types = 0x3000U;
        else if (strcmp(line + 4, "all") == 0)  types = 0xFC18U;
        else
        {
            console_write("ERR pkt\r\n");
            return;
        }
        const int rc = hci_send_cmd(&hci_change_connection_packet_type,
                                    a2dp_source_con_handle(), types);
        console_printf("OK pkt 0x%04x rc=%d\r\n", (unsigned)types, rc);
        return;
    }

    if (strcmp(line, "btinfo") == 0)
    {
        console_printf("btinfo: acl_max=%u usable_types=0x%04x\n",
                       (unsigned)hci_max_acl_data_packet_length(),
                       (unsigned)hci_usable_acl_packet_types());
        return;
    }

    if (strcmp(line, "rssi") == 0)
    {
        a2dp_source_read_rssi();
        console_write("OK rssi\r\n");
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

    if (strncmp(line, "btmode", 6U) == 0)
    {
        const bt_core_mode_t cur = bt_core_mode_load();
        if (line[6] == '\0')
        {
            console_printf("BTMODE %s controller_core=%u btstack_core=%u\r\n",
                           bt_core_mode_name(cur),
                           (unsigned)bt_core_mode_controller_core(cur),
                           (unsigned)bt_core_mode_btstack_core(cur));
            return;
        }
        if (line[6] == ' ')
        {
            bt_core_mode_t want;
            if (!bt_core_mode_parse(line + 7, &want))
            {
                console_write("ERR btmode normal|lhdc\r\n");
                return;
            }
            if (!bt_core_mode_save(want))
            {
                console_write("ERR btmode save\r\n");
                return;
            }
            console_printf("OK btmode %s, rebooting\r\n", bt_core_mode_name(want));
            vTaskDelay(pdMS_TO_TICKS(150));
            esp_restart();
        }
    }

    if (strncmp(line, "mode", 4U) == 0)
    {
        const input_mode_t cur = input_mode_load();
        if (line[4] == '\0')
        {
            console_printf("MODE %s i2s_available=%u\r\n",
                           input_mode_name(cur),
                           (unsigned)(input_mode_i2s_available() ? 1U : 0U));
            return;
        }
        if (line[4] == ' ')
        {
            input_mode_t want;
            if (!input_mode_parse(line + 5, &want))
            {
                console_write("ERR mode usb|i2s\r\n");
                return;
            }
            if (want == INPUT_MODE_I2S_UART && !input_mode_i2s_available())
            {
                console_write("ERR i2s backend not enabled\r\n");
                return;
            }
            if (!input_mode_save(want))
            {
                console_write("ERR mode save\r\n");
                return;
            }
            console_printf("OK mode %s, rebooting\r\n", input_mode_name(want));
            vTaskDelay(pdMS_TO_TICKS(150));
            esp_restart();
        }
    }

    if (strcmp(line, "tasks") == 0)
    {
        console_print_tasks();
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
#ifdef HAVE_LHDC
        if (codec == CODEC_ID_LHDC)
        {
            kbps = codec_lhdc_live_kbps();
        }
#endif
#ifdef HAVE_AACELD
        if (codec == CODEC_ID_AACELD)
        {
            kbps = codec_aaceld_live_kbps();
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
        const size_t int_total = heap_caps_get_total_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        const size_t int_free  = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        const size_t int_large = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        const size_t ps_total  = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
        const size_t ps_free   = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
        uint32_t req_rate = 0U;
        uint8_t  req_bits = 0U;
        usb_audio_get_requested_format(&req_rate, &req_bits);
        console_printf("metrics: cpu0=%u cpu1=%u usb_rate=%lu usb_bits=%u usb_ch=%u codec=%u codec_rate=%d codec_bits=%u kbps=%d ldac_mode=%d txpwr=%s req_rate=%lu req_bits=%u\r\n",
                       (unsigned)cpu_stats_core0(),
                       (unsigned)cpu_stats_core1(),
                       (unsigned long)usb_rate,
                       (unsigned)usb_bits,
                       (unsigned)usb_ch,
                       (unsigned)codec,
                       codec_rate,
                       (unsigned)a2dp_source_current_bits(),
                       kbps,
                       ldac_mode,
                       txpwr,
                       (unsigned long)req_rate,
                       (unsigned)req_bits);
        console_printf("MEM ram_used=%u ram_total=%u ram_largest=%u ps_used=%u ps_total=%u\r\n",
                       (unsigned)(int_total - int_free), (unsigned)int_total,
                       (unsigned)int_large,
                       (unsigned)(ps_total - ps_free), (unsigned)ps_total);
        return;
    }

#ifdef HAVE_LHDC
    if (strncmp(line, "lhdcbench", 9) == 0)
    {
        unsigned rate = 192000U, bits = 24U, inx = 5U;
        (void)sscanf(line + 9, "%u %u %u", &rate, &bits, &inx);
        codec_lhdc_bench(rate, (uint8_t)bits, (uint8_t)inx);
        console_write("OK lhdcbench\r\n");
        return;
    }
#endif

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
                char caps[40];
                codec_caps_text(pair_slots_caps_get(i), caps, sizeof(caps));
                console_printf("SLOT %u used=1 cur=%u mac=%02X:%02X:%02X:%02X:%02X:%02X caps=%s name=%s\r\n",
                               (unsigned)i,
                               (pair_slots_cur() == i) ? 1U : 0U,
                               ps.mac[0], ps.mac[1], ps.mac[2],
                               ps.mac[3], ps.mac[4], ps.mac[5],
                               caps, ps.name);
            }
            else
            {
                console_printf("SLOT %u used=0 cur=%u mac=-- caps=-- name=\r\n",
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

    if (strcmp(line, "codec") == 0)
    {
        console_printf("CODEC SBC on -\r\n");
        console_printf("CODEC AAC-ELD %s -\r\n",
                       codec_enabled(CODEC_ID_AACELD) ? "on" : "off");
        console_printf("CODEC AAC %s -\r\n",
                       codec_enabled(CODEC_ID_AAC) ? "on" : "off");
        const int ldac_mode = codec_ldac_setting_kbps();
        char ldac_text[12];
        if (ldac_mode == 0)
        {
            snprintf(ldac_text, sizeof(ldac_text), "auto");
        }
        else
        {
            snprintf(ldac_text, sizeof(ldac_text), "%d", ldac_mode);
        }
        console_printf("CODEC LDAC %s %s\r\n",
                       codec_enabled(CODEC_ID_LDAC) ? "on" : "off", ldac_text);
        const int lhdc_mode = codec_lhdc_setting_mode_kbps();
        char lhdc_text[12];
        if (lhdc_mode == 0)
        {
            snprintf(lhdc_text, sizeof(lhdc_text), "auto");
        }
        else
        {
            snprintf(lhdc_text, sizeof(lhdc_text), "%d", lhdc_mode);
        }
        console_printf("CODEC LHDC %s %s\r\n",
                       codec_enabled(CODEC_ID_LHDC) ? "on" : "off", lhdc_text);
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
        else if (strcmp(arg, "aac-eld on") == 0)
        {
            a2dp_source_set_aaceld_enabled(true);
            console_write("OK codec aac-eld on\r\n");
        }
        else if (strcmp(arg, "aac-eld off") == 0)
        {
            a2dp_source_set_aaceld_enabled(false);
            console_write("OK codec aac-eld off\r\n");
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
        else if (strcmp(arg, "lhdc on") == 0)
        {
            a2dp_source_set_lhdc_enabled(true);
            console_write("OK codec lhdc on\r\n");
        }
        else if (strcmp(arg, "lhdc off") == 0)
        {
            a2dp_source_set_lhdc_enabled(false);
            console_write("OK codec lhdc off\r\n");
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

    if (strncmp(line, "lhdc ", 5) == 0)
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
        if (!a2dp_source_set_lhdc_bitrate((uint16_t)kbps))
        {
            console_write("ERR lhdc\r\n");
            return;
        }
        if (kbps == 0)
        {
            console_write("OK lhdc auto\r\n");
        }
        else
        {
            console_printf("OK lhdc %d\r\n", kbps);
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

    if (strncmp(line, "slotcfg ", 8) == 0)
    {
        char *end = NULL;
        const unsigned long slot = strtoul(line + 8, &end, 10);
        if (end == line + 8 || slot < 1U || slot > PAIR_SLOT_COUNT)
        {
            console_write("ERR slotcfg\r\n");
            return;
        }
        pair_slot_t ps;
        if (!pair_slots_get((uint8_t)slot, &ps))
        {
            console_write("ERR slot\r\n");
            return;
        }
        pair_slot_audio_t cfg;
        (void)pair_slots_audio_get((uint8_t)slot, &cfg);

        const char *sub = end;
        while (*sub == ' ') ++sub;
        if (*sub == '\0')
        {
            char codecs[40], ldac[12], lhdc[12], tx[12];
            slot_codec_text(cfg.codec_dis, codecs, sizeof(codecs));
            const int lk = slot_ldac_kbps(cfg.ldac_quality);
            const int hk = slot_lhdc_kbps(cfg.lhdc_rate);
            if (lk == 0) snprintf(ldac, sizeof(ldac), "auto");
            else snprintf(ldac, sizeof(ldac), "%d", lk);
            if (hk == 0) snprintf(lhdc, sizeof(lhdc), "auto");
            else snprintf(lhdc, sizeof(lhdc), "%d", hk);
            if (cfg.tx_mode == 0U) snprintf(tx, sizeof(tx), "auto");
            else snprintf(tx, sizeof(tx), "%d", (int)cfg.tx_dbm);
            console_printf("SLOTCFG %lu codec_dis=%u codecs=%s ldac=%s lhdc=%s tx=%s\r\n",
                           slot, (unsigned)cfg.codec_dis, codecs, ldac, lhdc, tx);
            return;
        }

        bool changed = false;
        if (strncmp(sub, "codec ", 6) == 0)
        {
            char name[12] = {0}, state[8] = {0};
            if (sscanf(sub + 6, "%11s %7s", name, state) != 2)
            {
                console_write("ERR slotcfg codec\r\n");
                return;
            }
            uint8_t id = 0xFFU;
            if (strcmp(name, "ldac") == 0) id = CODEC_ID_LDAC;
            else if (strcmp(name, "lhdc") == 0) id = CODEC_ID_LHDC;
            else if (strcmp(name, "aac-eld") == 0) id = CODEC_ID_AACELD;
            else if (strcmp(name, "aac") == 0) id = CODEC_ID_AAC;
            if (id == 0xFFU || (strcmp(state, "on") != 0 && strcmp(state, "off") != 0))
            {
                console_write("ERR slotcfg codec\r\n");
                return;
            }
            const bool on = strcmp(state, "on") == 0;
            if (on) cfg.codec_dis &= (uint8_t)~(1U << id);
            else    cfg.codec_dis |= (uint8_t)(1U << id);
            if (pair_slots_cur() == (uint8_t)slot)
            {
                if (id == CODEC_ID_LDAC) a2dp_source_set_ldac_enabled(on);
                else if (id == CODEC_ID_LHDC) a2dp_source_set_lhdc_enabled(on);
                else if (id == CODEC_ID_AACELD) a2dp_source_set_aaceld_enabled(on);
                else a2dp_source_set_aac_enabled(on);
            }
            changed = true;
        }
        else if (strncmp(sub, "ldac ", 5) == 0)
        {
            const char *v = sub + 5;
            int kbps = strcmp(v, "auto") == 0 ? 0 : atoi(v);
            if (kbps != 0 && kbps != 330 && kbps != 660 && kbps != 990)
            {
                console_write("ERR slotcfg ldac\r\n");
                return;
            }
            cfg.ldac_quality = (kbps == 0) ? 4U : (kbps == 330 ? 1U :
                               (kbps == 990 ? 3U : 2U));
            if (pair_slots_cur() == (uint8_t)slot)
            {
                a2dp_source_set_ldac_quality((uint16_t)kbps);
            }
            changed = true;
        }
        else if (strncmp(sub, "lhdc ", 5) == 0)
        {
            const char *v = sub + 5;
            int kbps = strcmp(v, "auto") == 0 ? 0 : atoi(v);
            const bool valid = (kbps == 0 || kbps == 256 || kbps == 400 ||
                                kbps == 500 || kbps == 900 || kbps == 1000);
            if (!valid)
            {
                console_write("ERR slotcfg lhdc\r\n");
                return;
            }
            cfg.lhdc_rate = (kbps == 0) ? 0U : (kbps == 256 ? 1U :
                            (kbps == 400 ? 2U : (kbps == 500 ? 3U :
                            (kbps == 900 ? 4U : 5U))));
            if (pair_slots_cur() == (uint8_t)slot)
            {
                (void)a2dp_source_set_lhdc_bitrate((uint16_t)kbps);
            }
            changed = true;
        }
        else if (strncmp(sub, "tx ", 3) == 0)
        {
            const char *v = sub + 3;
            if (strcmp(v, "auto") == 0)
            {
                cfg.tx_mode = 0U;
                if (pair_slots_cur() == (uint8_t)slot) tx_power_set_auto();
            }
            else
            {
                const int dbm = atoi(v);
                if (dbm < -18 || dbm > 18)
                {
                    console_write("ERR slotcfg tx\r\n");
                    return;
                }
                cfg.tx_mode = 1U;
                cfg.tx_dbm = (int8_t)dbm;
                if (pair_slots_cur() == (uint8_t)slot) (void)tx_power_set_dbm((int8_t)dbm);
            }
            changed = true;
        }

        if (!changed || !pair_slots_audio_set((uint8_t)slot, &cfg))
        {
            console_write("ERR slotcfg\r\n");
            return;
        }
        console_printf("OK slotcfg %lu\r\n", slot);
        return;
    }

    if (strcmp(line, "txpower") == 0)
    {
        if (tx_power_is_auto())
        {
            console_write("TXPOWER auto\r\n");
        }
        else
        {
            console_printf("TXPOWER %d\r\n", (int)tx_power_dbm());
        }
        console_write("TXPOWER_VALUES auto,4,8,12,14,18\r\n");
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

    if (strncmp(line, "volpct ", 7) == 0)
    {
        const int pct = atoi(line + 7);
        if (pct < 0 || pct > 100)
        {
            console_write("ERR volpct 0-100\r\n");
            return;
        }
        set_bt_volume_pct((uint8_t)pct);
        bt_volume_save(get_bt_volume());
        console_printf("OK volpct %d%%\r\n", pct);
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
        bt_volume_save((uint8_t)volume);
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
