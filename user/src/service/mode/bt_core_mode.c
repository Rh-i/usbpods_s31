/*
 * bt_core_mode.c — 统一双核布局。
 *
 * 旧版本的 normal / lhdc-high 两种模式已经合并：Controller、BTstack、
 * 全部编码任务（SBC/AAC/AAC-ELD/LDAC/LHDC）与硬件 ASRC 任务都在 CPU1；
 * CPU0 只跑 USB/I2S/串口、控制台、设置和状态灯。为降低 CPU1 负载，
 * LHDC 每帧热路径已放 IRAM、SBC/AAC/AAC-ELD/LHDC 编码任务用事件唤醒（5–10 ms
 * 兜底）而非 1 ms 轮询（LDAC 保留原有轮询实现），LDAC/LHDC 发送包队列均为 100 包（PSRAM，约 500–530 ms）。
 *
 * 这些函数保留下来只是为了兼容旧 TUI/console 命令和旧 NVS 值；新代码
 * 不需要再判断模式。
 */

#include "bt_core_mode.h"

#include <strings.h>

bt_core_mode_t bt_core_mode_load(void)
{
    return BT_CORE_LHDC;
}

const char *bt_core_mode_name(bt_core_mode_t mode)
{
    (void)mode;
    return "unified";
}

bool bt_core_mode_parse(const char *text, bt_core_mode_t *out)
{
    if (text == NULL || out == NULL)
    {
        return false;
    }
    /* 旧名字仍然接受，全部映射到统一布局；旧 TUI 不会因此报错。 */
    if (strcasecmp(text, "unified") == 0 ||
        strcasecmp(text, "normal") == 0 ||
        strcasecmp(text, "cpu1") == 0 ||
        strcasecmp(text, "lhdc-high") == 0 ||
        strcasecmp(text, "lhdc") == 0 ||
        strcasecmp(text, "high") == 0 ||
        strcasecmp(text, "cpu0") == 0)
    {
        *out = BT_CORE_LHDC;
        return true;
    }
    return false;
}

bool bt_core_mode_save(bt_core_mode_t mode)
{
    (void)mode;
    return true;
}

uint8_t bt_core_mode_btstack_core(bt_core_mode_t mode)
{
    (void)mode;
    return 1U;   /* BTstack 与编码任务同核；96k/24 900/1000 余量足够 */
}

uint8_t bt_core_mode_controller_core(bt_core_mode_t mode)
{
    (void)mode;
    return 1U;   /* Controller、BTstack 与普通编码都在 CPU1 */
}

uint8_t bt_core_mode_eld_core(bt_core_mode_t mode)
{
    (void)mode;
    return 1U;
}

bool bt_core_mode_lhdc_enabled(bt_core_mode_t mode)
{
    (void)mode;
    return true;
}

bool bt_core_mode_is_high(bt_core_mode_t mode)
{
    (void)mode;
    return true;
}
