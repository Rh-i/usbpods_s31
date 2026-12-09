#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum
{
    /* 历史值，仅用于旧 NVS 和旧 TUI 文本的兼容解析；当前固件不再区分模式。 */
    BT_CORE_NORMAL = 0,
    BT_CORE_LHDC = 1,
} bt_core_mode_t;

/* 统一双核布局：Controller、BTstack 与全部编码任务（含 LHDC 192k
   所有码率）都在 CPU1；USB、控制台、设置和 LED 在 CPU0。曾经的
   normal / lhdc-high 模式已合并，LHDC 192k/24、900/1000 始终可用；
   返回值保留 BT_CORE_LHDC 以兼容旧调用点。 */
bt_core_mode_t bt_core_mode_load(void);
const char *bt_core_mode_name(bt_core_mode_t mode);
bool bt_core_mode_parse(const char *text, bt_core_mode_t *out);
bool bt_core_mode_save(bt_core_mode_t mode);
uint8_t bt_core_mode_btstack_core(bt_core_mode_t mode);
uint8_t bt_core_mode_controller_core(bt_core_mode_t mode);
uint8_t bt_core_mode_eld_core(bt_core_mode_t mode);
bool bt_core_mode_lhdc_enabled(bt_core_mode_t mode);
bool bt_core_mode_is_high(bt_core_mode_t mode);

#ifdef __cplusplus
}
#endif
