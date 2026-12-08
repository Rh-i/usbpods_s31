#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum
{
    BT_CORE_NORMAL = 0,  /* BTstack on CPU1; LHDC up to 500 kbps */
    BT_CORE_LHDC = 1,    /* lhdc-high: BTstack on CPU0; LHDC 900/1000 only */
} bt_core_mode_t;

bt_core_mode_t bt_core_mode_load(void);
const char *bt_core_mode_name(bt_core_mode_t mode);
bool bt_core_mode_parse(const char *text, bt_core_mode_t *out);
bool bt_core_mode_save(bt_core_mode_t mode);
uint8_t bt_core_mode_btstack_core(bt_core_mode_t mode);
uint8_t bt_core_mode_controller_core(bt_core_mode_t mode);
uint8_t bt_core_mode_eld_core(bt_core_mode_t mode);
bool bt_core_mode_lhdc_enabled(bt_core_mode_t mode);
bool bt_core_mode_is_high(bt_core_mode_t mode);
void bt_core_mode_reset_normal(void);

#ifdef __cplusplus
}
#endif
