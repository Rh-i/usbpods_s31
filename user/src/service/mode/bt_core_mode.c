/*
 * bt_core_mode.c — 统一双核布局。
 *
 * 旧版本的 normal / lhdc-high 两种模式已经合并：Controller、BTstack
 * 与全部编码任务（SBC/AAC/AAC-ELD/LDAC/LHDC，含 LHDC 192k/24
 * 900/1000）都在 CPU1；CPU0 只跑 USB/I2S/串口、控制台、设置和状态灯。
 * 实测 LHDC 192k/24/1000：lhdc_enc 47–48%、btstack 15%、btdm 15%，
 * CPU1 约 76–79%、CPU0 3–5%；S31 保持 master + ACL credit 10 + 2-DH5
 * 时 60 秒 push=0。LDAC 990 CPU1 约 76%，AAC-ELD 约 64%。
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
    return 1U;   /* BTstack 与编码任务同核，实测 192k/1000 仍放得下 */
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
