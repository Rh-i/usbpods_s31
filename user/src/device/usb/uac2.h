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

/** @brief 最近一次由 codec 请求的目标格式（0 = 未请求） */
void usb_audio_get_requested_format(uint32_t *rate, uint8_t *bits);

/** @brief codec 请求 PC 切到指定 rate/bit；返回 false 表示不支持 */
bool usb_audio_request_format(uint32_t rate, uint8_t bits);

/** @brief 用 0..127 的 AVRCP 刻度更新 UAC2 Feature Unit 音量状态 */
void usb_audio_set_host_volume(uint8_t volume_0_127);

/** @brief UAC2 Feature Unit MUTE 或音量 0（-60 dB 下限）时为 true */
bool usb_audio_is_muted(void);

/** @brief 清除未完成的格式请求（ACL 断开/codec release） */
void usb_audio_clear_request(void);

#ifdef __cplusplus
}
#endif

#endif /* __USBPODS_UAC2_H__ */
