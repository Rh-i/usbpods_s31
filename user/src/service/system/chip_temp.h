/**
 * @file chip_temp.h
 * @brief ESP32-S31 芯片温度读取（由 CPU0 的 settings_task 周期采样）
 */

#ifndef __USBPODS_CHIP_TEMP_H__
#define __USBPODS_CHIP_TEMP_H__

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

/** 初始化内部温度传感器；必须在任务上下文调用（当前由 settings_task 在 CPU0 调用一次）。 */
void chip_temp_init(void);

/** 周期调用；内部按约 1 Hz 采样，读取在调用任务上下文（CPU0）执行。 */
void chip_temp_tick(void);

/** 返回最近一次有效温度（°C 四舍五入）；尚未读到有效值时返回 false。 */
bool chip_temp_get_celsius(int16_t *celsius);

#ifdef __cplusplus
}
#endif

#endif /* __USBPODS_CHIP_TEMP_H__ */
