/*
 * codec_fdk.h — AAC-LC 与 AAC-ELD 共用的 FDK 句柄。
 *
 * 同一时间只配置一个 FDK codec。AAC-LC 的 fill 在引擎侧，
 * AAC-ELD 使用自己的 core1 编码任务；这个头只暴露句柄和释放接口。
 */
#ifndef USBPODS_CODEC_FDK_H
#define USBPODS_CODEC_FDK_H

#include "aacenc_lib.h"
#include "../a2dp_engine.h"

extern HANDLE_AACENCODER handleAAC;
extern AACENC_InfoStruct aacinf;

int  codec_fdk_fill(a2dp_media_sending_context_t *ctx);  /* AAC-LC + ELD */
void codec_fdk_release(void);                            /* close handleAAC */

#endif
