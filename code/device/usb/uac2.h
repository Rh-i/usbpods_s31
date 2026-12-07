/**
 * @file uac2.h
 * @brief UAC2 设备类与 USB 复合设备的 C 接口
 *
 * 本文件是纯 C 头，供 C++ 的 tasks/board 层通过 extern "C" 调用。
 */

#ifndef __USBPODS_UAC2_H__
#define __USBPODS_UAC2_H__

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

/**
 * @brief 初始化 USB PHY（HS）与 TinyUSB 设备栈
 * @return 0 成功；-1 PHY 或 TinyUSB 初始化失败
 */
int usb_device_init(void);

/** @brief UAC2 是否处于 alt 1（正在接收 PCM） */
bool usb_audio_is_streaming(void);

/** @brief 是否有主机打开 CDC 串口 */
bool usb_serial_connected(void);

/** @brief 把 AVRCP 按键转成 HID 消费类报告（非阻塞） */
void usb_hid_consumer(uint16_t usage);

/** @brief HID 报告泵，在 USB 任务上下文调用 */
void usb_hid_media_task(void);

/** @brief 读取/发送统计（调试用） */
void usb_audio_get_rx_stats(uint32_t *bytes, uint32_t *packets);

/** @brief 当前 UAC2 输入格式（采样率 / 位深 / 声道） */
void usb_audio_get_format(uint32_t *rate, uint8_t *bits, uint8_t *channels);

#ifdef __cplusplus
}
#endif

#endif /* __USBPODS_UAC2_H__ */
