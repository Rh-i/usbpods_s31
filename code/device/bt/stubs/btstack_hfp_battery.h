/**
 * @file btstack_hfp_battery.h
 * @brief HFP-AG 电量模块的 V1 空实现接口（不建立 SLC）
 */

#ifndef __USBPODS_HFP_BATTERY_STUB_H__
#define __USBPODS_HFP_BATTERY_STUB_H__

#include <stdbool.h>
#include <stdint.h>

#include "bluetooth.h"

#ifdef __cplusplus
extern "C"
{
#endif

void   hfp_battery_init(void);
void   hfp_battery_register_sdp(void);
void   hfp_battery_sdp_hide(bool hide);
void   hfp_battery_arm_dial(bd_addr_t addr);
void   hfp_battery_link_down(void);
void   hfp_battery_note_link_teardown(bool local);
void   hfp_battery_note_stream_started(void);
int8_t hfp_battery_get_percent(void);

#ifdef __cplusplus
}
#endif

#endif /* __USBPODS_HFP_BATTERY_STUB_H__ */
