#ifndef __USBPODS_SYSTEM_RESET_H__
#define __USBPODS_SYSTEM_RESET_H__

#ifdef __cplusplus
extern "C" {
#endif

/* 标记下一次启动在 NVS 初始化前擦除 NVS；调用方负责随后重启。 */
void system_schedule_factory_reset(void);

#ifdef __cplusplus
}
#endif

#endif /* __USBPODS_SYSTEM_RESET_H__ */
