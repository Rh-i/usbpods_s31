/**
 * @file codec_wake.h
 * @brief 编码任务的事件唤醒辅助（ISR/任务上下文安全）。
 */
#ifndef USBPODS_CODEC_WAKE_H
#define USBPODS_CODEC_WAKE_H

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/* 在 mux 保护下读取 task 句柄并 notify；任务退休时必须先在同一 mux 下
   清空句柄再 vTaskDelete，避免 ISR 唤醒已删除任务。 */
void codec_wake_task(portMUX_TYPE *mux, TaskHandle_t *task_handle);

#endif /* USBPODS_CODEC_WAKE_H */
