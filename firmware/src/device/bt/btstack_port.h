/**
 * @file btstack_port.h
 * @brief BTstack ESP32 平台入口的 C 接口
 *
 * 上游 port/esp32 的 btstack_port_esp32.c 提供 btstack_init()（内存池、
 * run loop、HCI、NVS TLV、链路密钥 DB）。本文件只做 C++ → C 的转接，
 * 不修改上游源码。
 */

#ifndef __USBPODS_BTSTACK_PORT_H__
#define __USBPODS_BTSTACK_PORT_H__

#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

/**
 * @brief 初始化 BTstack 平台层（内存池 / run loop / HCI / TLV）
 * @return 0 成功
 */
uint8_t usbpods_btstack_init(void);

/** @brief 上电 HCI，必须在 btstack run loop 任务上下文调用 */
void usbpods_btstack_power_on(void);

#ifdef __cplusplus
}
#endif

#endif /* __USBPODS_BTSTACK_PORT_H__ */
