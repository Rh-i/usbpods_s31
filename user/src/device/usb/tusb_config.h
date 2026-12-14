/**
 * @file tusb_config.h
 * @brief TinyUSB 设备配置 — ESP32-S31 USB 2.0 HS，UAC2 + CDC + HID 复合
 *
 * 端点/包长与 usb_descriptors.h 保持一致（UAC2 支持 16-bit/24-bit、
 * 最高 96 kHz）：
 *   UAC2 OUT 0x01 16-bit 388 B / 24-bit 612 B，bInterval=4（1 ms）
 *   UAC2 INT 0x83 6 B
 *   CDC  notif 0x84 16 B / data 0x85 IN、0x04 OUT 512 B
 *   HID  0x86 8 B
 */

#ifndef _TUSB_CONFIG_H_
#define _TUSB_CONFIG_H_

#ifdef __cplusplus
extern "C" {
#endif

/* ---- MCU / OS ---- */
#ifndef CFG_TUSB_MCU
#error CFG_TUSB_MCU must be defined by the component
#endif

#ifndef CFG_TUSB_OS
#define CFG_TUSB_OS                   OPT_OS_FREERTOS
#endif

/* ---- 设备与高速端口 ---- */
#define CFG_TUD_ENABLED               1
#define CFG_TUSB_RHPORT0_MODE         (OPT_MODE_DEVICE | OPT_MODE_HIGH_SPEED)
#define CFG_TUD_MAX_SPEED             OPT_MODE_HIGH_SPEED
#define CFG_TUD_ENDPOINT0_SIZE        64

/* ---- 类开关 ---- */
#define CFG_TUD_CDC                   1
#define CFG_TUD_CDC_RX_BUFSIZE        512
#define CFG_TUD_CDC_TX_BUFSIZE        512
#define CFG_TUD_CDC_EP_BUFSIZE        512

#define CFG_TUD_HID                   1
#define CFG_TUD_HID_EP_BUFSIZE        8

#define CFG_TUD_MSC                   0
#define CFG_TUD_MIDI                  0
#define CFG_TUD_VENDOR                0
#define CFG_TUD_AUDIO                 1

/* ---- UAC2 功能 1：只播放，最高 96 kHz / 16/24-bit / 2 ch ---- */
#define CFG_TUD_AUDIO_ENABLE_INTERRUPT_EP                            1

/* 143：与 usb_descriptors.c 的 _Static_assert 一致；不在这里 include
   usb_descriptors.h，避免 tusb_config.h 在 usbd.h 之前被包含时的宏顺序问题。 */
#define CFG_TUD_AUDIO_FUNC_1_DESC_LEN                                189

#define CFG_TUD_AUDIO_FUNC_1_N_FORMATS                               2
#define CFG_TUD_AUDIO_FUNC_1_MAX_SAMPLE_RATE                         96000
#define CFG_TUD_AUDIO_FUNC_1_N_CHANNELS_TX                           0
#define CFG_TUD_AUDIO_FUNC_1_N_CHANNELS_RX                           2
#define CFG_TUD_AUDIO_FUNC_1_FORMAT_1_N_BYTES_PER_SAMPLE_RX          3
#define CFG_TUD_AUDIO_FUNC_1_FORMAT_1_RESOLUTION_RX                  24
#define CFG_TUD_AUDIO_FUNC_1_FORMAT_2_N_BYTES_PER_SAMPLE_RX          2
#define CFG_TUD_AUDIO_FUNC_1_FORMAT_2_RESOLUTION_RX                  16

#define CFG_TUD_AUDIO_ENABLE_EP_IN                                   0
#define CFG_TUD_AUDIO_ENABLE_EP_OUT                                  1
#define CFG_TUD_AUDIO_ENABLE_FEEDBACK_EP                             0

#define CFG_TUD_AUDIO_FUNC_1_FORMAT_1_EP_SZ_OUT                      612
#define CFG_TUD_AUDIO_FUNC_1_FORMAT_2_EP_SZ_OUT                      388
#define CFG_TUD_AUDIO_FUNC_1_EP_OUT_SZ_MAX                           612
#define CFG_TUD_AUDIO_FUNC_1_EP_OUT_SW_BUF_SZ                        1224
#define CFG_TUD_AUDIO_FUNC_1_N_AS_INT                                1
/* 4 个采样率范围 = 2 + 4×12 = 50 B；所有 UAC2 控制响应都 < 64 B。 */
#define CFG_TUD_AUDIO_FUNC_1_CTRL_BUF_SZ                             64

/* ---- 内存属性：S31 内部 SRAM 可被 DWC2 DMA 访问 ---- */
#ifndef CFG_TUSB_MEM_SECTION
#define CFG_TUSB_MEM_SECTION
#endif

#ifndef CFG_TUSB_MEM_ALIGN
#define CFG_TUSB_MEM_ALIGN            __attribute__ ((aligned(4)))
#endif

#ifdef __cplusplus
}
#endif

#endif /* _TUSB_CONFIG_H_ */
