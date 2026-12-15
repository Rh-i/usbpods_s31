/**
 * @file usbpods_asrc.h
 * @brief ESP32-S31 硬件 ASRC 重采样（16-bit 立体声 PCM，USB 输入 -> codec 输出）
 */

#ifndef USBPODS_S31_USBPODS_ASRC_H
#define USBPODS_S31_USBPODS_ASRC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 初始化 ASRC 任务与内部输入环（app_init 调用一次）。 */
bool usbpods_asrc_init(void);

/** 当前 USB 输入率 -> codec 输出率是否由硬件 ASRC 支持。 */
bool usbpods_asrc_supported(uint32_t in_rate, uint32_t out_rate);

/** 从 USB 回调提交 16-bit 立体声 PCM（可在 ISR 调用，非阻塞）。 */
void usbpods_asrc_push_s16(const int16_t *pcm, size_t frames,
                           uint32_t in_rate, uint32_t out_rate);

/** 清空待处理输入并丢弃进行中的输出（流停止/格式切换时调用）。
    任务上下文通过 s_out_mux 串行；USB ISR 路径通过 s_publish_mux 与
    任务的“gen 校验 + 输出入槽”原子段串行，旧流输出不会落入新流。 */
void usbpods_asrc_flush(void);

/** 调试/验证计数（非必须）：累计输入帧、输出帧、环溢出丢弃帧、处理错误次数。 */
void usbpods_asrc_get_stats(uint32_t *in_frames, uint32_t *out_frames,
                            uint32_t *dropped_frames, uint32_t *errors);

#ifdef __cplusplus
}
#endif

#endif /* USBPODS_S31_USBPODS_ASRC_H */
