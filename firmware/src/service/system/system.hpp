/**
 * @file system.hpp
 * @brief 库入口：系统启动顺序与运行状态
 *
 * 宿主 app_main 的调用顺序：
 *   system_init();   // 打印芯片 / Flash / PSRAM / 复位原因
 *   board_init();    // 板级外设（WS2812 等）
 *   app_init();      // 业务任务
 *   system_start();  // 置运行位，放行依赖系统的任务
 */

#ifndef __USBPODS_SYSTEM_HPP__
#define __USBPODS_SYSTEM_HPP__

#include "service/system/status_code.hpp"

/** @brief 初始化系统信息（在 app_main 中调用） */
Status system_init(void);

/** @brief 初始化完成：置运行位（在 app_main 中调用） */
void system_start(void);

/** @brief 查询系统是否已经进入运行状态 */
bool system_is_running(void);

#endif /* __USBPODS_SYSTEM_HPP__ */
