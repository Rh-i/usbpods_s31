#include "console_internal.h"
#include "console.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "device/bt/codec/codec.h"
#include "device/usb/usb_serial.h"
#include "service/settings/pair_slots.h"

#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"

void console_out(const char *text)
{
    if (text != NULL)
    {
        usb_serial_write(text, strlen(text));
    }
}

const char *codec_caps_text(uint8_t caps, char *buf, size_t len)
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

int slot_ldac_kbps(uint8_t q)
{
    switch (q)
    {
        case 1:  return 330;
        case 3:  return 990;
        case 4:  return 0;     /* auto */
        default: return 660;
    }
}

int slot_lhdc_kbps(uint8_t r)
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

void slot_codec_text(uint8_t dis, char *buf, size_t len)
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

void console_printf(const char *fmt, ...)
{
    /* metrics 现在带 USB RX 计数和 slot 深度，192 B 会把新字段截掉。 */
    char    buf[320];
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
    console_out("commands:\r\n"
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
                  "  slotcfg <1-4> [codec ...|ldac ...|ldac_hz ...|ldac_bits ...|lhdc ...|lhdc_hz ...|lhdc_bits ...|tx ...]\r\n"
                  "  usbfmt <rate> <16|24>  (host TUI applies the format)\r\n"
                  "  txpower auto|<dBm>\r\n"
                  "  disconnect\r\n"
                  "  vol <0-127> / volpct <0-100>\r\n  btmode  (unified; legacy args accepted)\r\n"
                  "  factory\r\n"
                  "  reboot\r\n");
}

bool parse_mac(const char *text, uint8_t mac[6])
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
void console_print_tasks(void)
{
    /* Two snapshots are only needed while the command runs.  Keeping them
       out of .bss saves 2,304 B of internal SRAM; prefer PSRAM so the
       diagnostic does not perturb the internal heap it reports on. */
    const UBaseType_t max_tasks = 32;
    const size_t snap_bytes = 2U * max_tasks * sizeof(TaskStatus_t);
    TaskStatus_t *snap = heap_caps_malloc(
        snap_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (snap == NULL)
    {
        snap = heap_caps_malloc(
            snap_bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (snap == NULL)
    {
        console_printf("tasks: out of memory\r\n");
        return;
    }
    TaskStatus_t *before = snap;
    TaskStatus_t *after = snap + max_tasks;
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
    heap_caps_free(snap);
}

