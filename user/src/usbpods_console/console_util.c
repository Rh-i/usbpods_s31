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
                  "  status / stats / asrcstat / metrics / store\r\n"
                  "  afh [all | set <20-hex-channel-map>]\r\n"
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
                  "  slotcfg <1-4> [codec ...|ldac ...|ldac_hz ...|ldac_bits ...|ldac_pkt auto|2dh5|3dh5|lhdc ...|lhdc_hz ...|lhdc_bits ...|lhdc_pkt auto|2dh5|3dh5|tx ...]\r\n"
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

/* 严格解析十进制整数：必须覆盖整个字符串，拒绝空串、尾随空格/垃圾、
   溢出和越界值。用于所有会落到 NVS/控制器阈值的控制台参数。 */
bool console_parse_int(const char *text, long min, long max, long *out)
{
    if (text == NULL || out == NULL || text[0] == '\0')
    {
        return false;
    }
    const char *p = text;
    bool neg = false;
    if (*p == '+' || *p == '-')
    {
        neg = (*p == '-');
        ++p;
    }
    if (*p < '0' || *p > '9')
    {
        return false;
    }
    long v = 0L;
    while (*p >= '0' && *p <= '9')
    {
        v = v * 10L + (long)(*p - '0');
        if (v > 1000000L)
        {
            return false;
        }
        ++p;
    }
    if (*p != '\0')
    {
        return false;
    }
    if (neg)
    {
        v = -v;
    }
    if (v < min || v > max)
    {
        return false;
    }
    *out = v;
    return true;
}

/* 只读诊断：每任务核心/优先级/CPU%/栈余量。用于确认双核归属，
   不进入音频热路径。阻塞 console 任务约 1 秒。 */
typedef struct
{
    char                 name[configMAX_TASK_NAME_LEN + 1U];
    char                 core[16];
    uint8_t              prio;
    uint32_t             cpu;
    configSTACK_DEPTH_TYPE hwm;
} task_row_t;

void console_print_tasks(void)
{
    /* Two snapshots plus a copied row array are only needed while the
       command runs.  Keeping them out of .bss saves internal SRAM; prefer
       PSRAM so the diagnostic does not perturb the internal heap it reports. */
    const UBaseType_t max_tasks = 32;
    const size_t snap_bytes = 2U * max_tasks * sizeof(TaskStatus_t);
    const size_t rows_bytes = (size_t)max_tasks * sizeof(task_row_t);
    TaskStatus_t *snap = heap_caps_malloc(
        snap_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (snap == NULL)
    {
        snap = heap_caps_malloc(
            snap_bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    task_row_t *rows = heap_caps_malloc(
        rows_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (rows == NULL)
    {
        rows = heap_caps_malloc(
            rows_bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (snap == NULL || rows == NULL)
    {
        if (snap != NULL) heap_caps_free(snap);
        if (rows != NULL) heap_caps_free(rows);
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

    /* 立即把 TCB 内的任务名和核心号拷走：编码任务可能在打印前被动态删除，
       TaskStatus_t 保存的 pcTaskName/xHandle 指针届时会悬空。 */
    for (UBaseType_t i = 0; i < n2; ++i)
    {
        task_row_t *row = &rows[i];
        const char *name = after[i].pcTaskName;
        if (name != NULL)
        {
            strncpy(row->name, name, sizeof(row->name) - 1U);
            row->name[sizeof(row->name) - 1U] = '\0';
        }
        else
        {
            snprintf(row->name, sizeof(row->name), "?");
        }
        const BaseType_t core = xTaskGetCoreID(after[i].xHandle);
        if (core == tskNO_AFFINITY)
        {
            snprintf(row->core, sizeof(row->core), "ANY");
        }
        else
        {
            snprintf(row->core, sizeof(row->core), "%d", (int)core);
        }
        row->prio = (uint8_t)after[i].uxCurrentPriority;
        row->hwm  = after[i].usStackHighWaterMark;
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
        row->cpu = (uint32_t)(((uint64_t)delta * 100U) / window);
    }

    console_printf("TASK name             core prio cpu%% stack\r\n");
    for (UBaseType_t i = 0; i < n2; ++i)
    {
        const task_row_t *row = &rows[i];
        console_printf("TASK %-16s %4s %4u %4lu %5u\r\n",
                       row->name,
                       row->core,
                       (unsigned)row->prio,
                       (unsigned long)row->cpu,
                       (unsigned)row->hwm);
    }
    heap_caps_free(rows);
    heap_caps_free(snap);
}

