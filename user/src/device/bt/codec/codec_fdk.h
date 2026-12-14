/*
 * codec_fdk.h — AAC-LC 与 AAC-ELD 共用的 FDK 句柄。
 *
 * 同一时间只配置一个 FDK codec。AAC-LC/AAC-ELD 各自使用 CPU1 编码
 * 任务，但共用 handleAAC；所有访问必须经过 codec_fdk_lock()。
 */
#ifndef USBPODS_CODEC_FDK_H
#define USBPODS_CODEC_FDK_H

#include "aacenc_lib.h"
#include "../a2dp_engine.h"

extern HANDLE_AACENCODER handleAAC;
extern AACENC_InfoStruct aacinf;

/* AAC-LC、AAC-ELD 以及 console live_kbps 共用同一把 FDK 互斥锁。
   初始化在任务启动前由 app_init() 完成。 */
void codec_fdk_lock_init(void);
void codec_fdk_lock(void);
void codec_fdk_unlock(void);

int  codec_fdk_fill(a2dp_media_sending_context_t *ctx);  /* AAC-LC + ELD */
void codec_fdk_release(void);                            /* close handleAAC */

#endif
