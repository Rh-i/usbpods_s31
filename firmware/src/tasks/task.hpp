/**
 * @file task.hpp
 * @brief FreeRTOS 任务入口声明
 *
 * 任务体放在 code/tasks/，由宿主 app_init() 创建；任务只做调度和状态机，
 * 不直接配置外设（外设初始化在 board_init()）。
 */

#ifndef __USBPODS_TASKS_TASK_HPP__
#define __USBPODS_TASKS_TASK_HPP__

#ifdef __cplusplus
extern "C"
{
#endif

/** @brief 状态灯任务：M0 阶段用颜色循环证明 WS2812 / RMT 通路 */
void status_led_task(void *arg);

/** @brief TinyUSB 设备任务：tud_task + CDC 排空 + HID 泵 */
void usb_task(void *arg);

/** @brief BTstack run loop 任务：HCI / AVDTP / AVRCP 都只在这个任务里调用 */
void btstack_task(void *arg);

/** @brief CDC 行命令控制台任务 */
void console_task(void *arg);

/** @brief 设置防抖提交任务 */
void settings_task(void *arg);

#ifdef __cplusplus
}
#endif

#endif /* __USBPODS_TASKS_TASK_HPP__ */
