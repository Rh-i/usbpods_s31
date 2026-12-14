#pragma once

#include <stdint.h>

/* AVRCP absolute volume 0..127, persisted across reboots.
   Independent of the USB software-volume setting. */
void    bt_volume_init(void);             /* 创建 NVS 写入互斥锁（任务启动前） */
uint8_t bt_volume_load(void);
void    bt_volume_save(uint8_t volume);   /* 只记录待写值，防抖写 NVS */
void    bt_volume_tick(void);             /* settings_task 周期调用（300 ms 防抖） */
void    bt_volume_flush(void);            /* 重启前立即提交 */
