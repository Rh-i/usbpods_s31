/* BR/EDR ACL TX power configuration.
 *
 * Two modes:
 *   AUTO  — use the chip-supported full range, controller/LMP may adjust.
 *   FIXED — force one dBm value for newly created ACL links.
 *
 * Stored under its own NVS key so the user_settings_t blob layout is untouched.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

void   tx_power_init(void);          /* load NVS; call after settings_init */
void   tx_power_apply(void);         /* apply to controller; call after controller enable */
bool   tx_power_is_auto(void);
int8_t tx_power_dbm(void);           /* fixed value when mode = FIXED */
void   tx_power_set_auto(void);      /* persist; new ACL connections use full range */
bool   tx_power_set_dbm(int8_t dbm); /* persist; new ACL connections use this value */
void   tx_power_tick(void);          /* debounced NVS commit (settings task) */
bool   tx_power_flush(void);         /* commit any pending change now */
uint32_t tx_power_blob_size(void);

#ifdef __cplusplus
}
#endif
