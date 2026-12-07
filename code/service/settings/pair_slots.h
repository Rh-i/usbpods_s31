/* Persistent 4-slot headset pairing table.
 *
 * WHY: user_settings_t is stored as a single NVS blob whose loader requires
 * an exact size match; appending fields there resets every setting. This
 * table therefore lives under its own NVS key ("usbpods"/"slots") and only
 * holds the user-assignable slots, while the existing saved[] MRU list keeps
 * working unchanged.
 *
 * The link keys themselves stay in BTstack's TLV store ("BTstack" namespace);
 * a slot only records MAC + display name. Slot 1..4, cur = 0 means none.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define PAIR_SLOT_COUNT     4U
#define PAIR_SLOT_NAME_LEN  32U

typedef struct __attribute__((packed))
{
    uint8_t mac[6];
    char    name[PAIR_SLOT_NAME_LEN]; /* NUL-terminated UTF-8 */
    uint8_t used;                     /* 1 = slot occupied */
} pair_slot_t;

/* Load the table; if absent, import up to 4 entries from settings()->saved[]
   so an existing AirPods pairing becomes slot 1 without re-pairing. */
void pair_slots_init(void);

uint8_t pair_slots_cur(void);                       /* 1..4, 0 = none */
bool    pair_slots_get(uint8_t slot, pair_slot_t *out); /* slot = 1..4 */
bool    pair_slots_set(uint8_t slot, const uint8_t mac[6], const char *name);
bool    pair_slots_clear(uint8_t slot);
bool    pair_slots_rename(uint8_t slot, const char *name);
void    pair_slots_mark_used(uint8_t slot);
int     pair_slots_find_by_mac(const uint8_t mac[6]);    /* 1..4, 0 = none */
uint8_t pair_slots_count(void);                     /* occupied slots */
uint32_t pair_slots_blob_size(void);                /* for the store command */

#ifdef __cplusplus
}
#endif
