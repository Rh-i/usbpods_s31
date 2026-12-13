/**
 * @file usb_serial.h
 * @brief CDC ACM 串口环形缓冲 — 产品控制台通道
 */

#ifndef __USBPODS_USB_SERIAL_H__
#define __USBPODS_USB_SERIAL_H__

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

/** @brief 分配 CDC 环形缓冲（优先 PSRAM）；在创建任务前调用一次 */
void usb_serial_init(void);

/** @brief 非阻塞写入 CDC TX 环；满则丢最旧并计数 */
void usb_serial_write(const char *data, size_t len);

/** @brief 在 USB 任务上下文排空 TX 环（紧跟 tud_task 调用） */
void usb_serial_task(void);

/** @brief 从 CDC 读取数据；返回实际字节数 */
size_t usb_serial_read(char *buf, size_t len);

/** @brief CDC 是否有待读数据 */
bool usb_serial_available(void);

/** @brief 调试回环：把 CDC RX 原样写回 TX */
void usb_serial_echo(void);

/** @brief 主机是否打开串口（DTR） */
bool usb_serial_connected(void);

/** @brief 丢弃的 TX 字节数（调试） */
uint32_t usb_serial_tx_dropped(void);

#ifdef __cplusplus
}
#endif

#endif /* __USBPODS_USB_SERIAL_H__ */
