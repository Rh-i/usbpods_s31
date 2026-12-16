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

/* Last-seen A2DP source codec capabilities, cached per slot. */
#define PAIR_CAPS_SBC   0x01U
#define PAIR_CAPS_AAC   0x02U
#define PAIR_CAPS_LDAC  0x04U
#define PAIR_CAPS_LHDC  0x08U
#define PAIR_CAPS_AACELD 0x10U   /* Apple AAC-ELD (vendor 0x004C/0x8001) */

typedef struct __attribute__((packed))
{
    uint8_t mac[6];
    char    name[PAIR_SLOT_NAME_LEN]; /* NUL-terminated UTF-8 */
    uint8_t used;                     /* 1 = slot occupied */
} pair_slot_t;

/* Per-headset audio preferences, persisted with the slot. */
typedef struct __attribute__((packed))
{
    uint8_t codec_dis;      /* CODEC_ID_* disable mask (same as settings) */
    uint8_t ldac_quality;   /* 0/2=660, 1=330, 3=990, 4=auto */
    uint8_t ldac_hz;        /* 0=auto, 1=44100, 2=48000, 3=88200, 4=96000 */
    uint8_t ldac_bits;      /* 0=auto, 1=16, 2=24 */
    uint8_t lhdc_rate;      /* 0=auto, 1=256, 2=400, 3=500, 4=900, 5=1000 */
    uint8_t lhdc_hz;        /* 0=auto, 1=44100, 2=48000, 3=96000, 4=retired 192000 (loads as 96000) */
    uint8_t lhdc_bits;      /* 0=auto, 1=16, 2=24 */
    uint8_t tx_mode;        /* 0=auto, 1=fixed */
    int8_t  tx_dbm;         /* fixed value */
    uint8_t aac_hz;         /* 0=auto, 1=44100, 2=48000 (AAC-LC 16-bit fixed) */
    uint8_t sbc_hz;         /* 0=auto, 1=44100, 2=48000 (SBC 16-bit fixed) */
    uint8_t ldac_pkt;       /* 0=auto, 1=2-DH5 only, 2=3-DH5 only */
    uint8_t lhdc_pkt;       /* 0=auto, 1=2-DH5 only, 2=3-DH5 only */
} pair_slot_audio_t;

/* Per-slot Bluetooth ACL packet type preference (EDR 5-slot). */
enum
{
    PAIR_PKT_AUTO = 0U,
    PAIR_PKT_2DH5 = 1U,
    PAIR_PKT_3DH5 = 2U,
};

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
uint8_t pair_slots_caps_get(uint8_t slot);          /* PAIR_CAPS_* bits, 0 = unknown */
void    pair_slots_caps_set(uint8_t slot, uint8_t caps);
void    pair_slots_caps_clear(uint8_t slot);

/* Per-slot codec/TX preferences (persisted independently of global settings). */
bool pair_slots_audio_get(uint8_t slot, pair_slot_audio_t *out);
bool pair_slots_audio_set(uint8_t slot, const pair_slot_audio_t *cfg);
void pair_slots_audio_defaults(pair_slot_audio_t *out);

/* 音频/能力表默认由 settings_task 300 ms 防抖提交；reboot 前调用 flush 立即落盘。 */
void pair_slots_tick(void);
void pair_slots_flush(void);

#ifdef __cplusplus
}
#endif
