/**
 * @file pair_slots.c
 * @brief 4 个固定耳机槽位的持久化表（独立 NVS key，零迁移）
 */

#include "pair_slots.h"

#include <string.h>

#include "settings.h"

#include "esp_log.h"
#include "nvs.h"

#define PAIR_SLOTS_NAMESPACE "usbpods"
#define PAIR_SLOTS_KEY       "slots"
#define PAIR_SLOTS_MAGIC     0x534C5453U /* 'SLTS' */
#define PAIR_SLOTS_VERSION   1U

typedef struct __attribute__((packed))
{
    uint32_t    magic;
    uint8_t     version;
    uint8_t     cur;      /* 1..4, 0 = none */
    uint8_t     count;    /* occupied slots (cached) */
    uint8_t     reserved;
    pair_slot_t slot[PAIR_SLOT_COUNT];
} pair_slot_table_t;

static const char *TAG = "pair_slots";

static pair_slot_table_t s_table;
static nvs_handle_t      s_nvs;
static bool              s_ready;

static bool mac_valid(const uint8_t mac[6])
{
    bool any    = false;
    bool all_ff = true;

    for (int i = 0; i < 6; ++i)
    {
        if (mac[i] != 0x00U)
        {
            any = true;
        }
        if (mac[i] != 0xFFU)
        {
            all_ff = false;
        }
    }
    return any && !all_ff;
}

static void copy_name(char *dst, size_t dst_len, const char *src)
{
    if (src == NULL)
    {
        dst[0] = '\0';
        return;
    }
    strncpy(dst, src, dst_len - 1U);
    dst[dst_len - 1U] = '\0';
}

static uint8_t recount(void)
{
    uint8_t used = 0U;
    for (uint8_t i = 0U; i < PAIR_SLOT_COUNT; ++i)
    {
        if (s_table.slot[i].used != 0U && mac_valid(s_table.slot[i].mac))
        {
            ++used;
        }
    }
    s_table.count = used;
    return used;
}

static void set_defaults(void)
{
    memset(&s_table, 0, sizeof(s_table));
    s_table.magic   = PAIR_SLOTS_MAGIC;
    s_table.version = PAIR_SLOTS_VERSION;
}

static bool slot_valid(uint8_t slot)
{
    return slot >= 1U && slot <= PAIR_SLOT_COUNT;
}

static bool load_from_nvs(void)
{
    size_t    len = sizeof(s_table);
    esp_err_t err = nvs_get_blob(s_nvs, PAIR_SLOTS_KEY, &s_table, &len);

    if (err == ESP_OK && len == sizeof(s_table) &&
        s_table.magic == PAIR_SLOTS_MAGIC &&
        s_table.version == PAIR_SLOTS_VERSION &&
        s_table.cur <= PAIR_SLOT_COUNT)
    {
        (void)recount();
        return true;
    }
    return false;
}

static bool save_to_nvs(void)
{
    if (!s_ready)
    {
        return false;
    }

    esp_err_t err = nvs_set_blob(s_nvs, PAIR_SLOTS_KEY, &s_table, sizeof(s_table));
    if (err == ESP_OK)
    {
        err = nvs_commit(s_nvs);
    }
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "nvs write failed: %s", esp_err_to_name(err));
        return false;
    }
    return true;
}

/* First boot after the upgrade: import the existing MRU list so the user's
   current headset becomes slot 1 and keeps its link key. */
static void migrate_from_saved(void)
{
    user_settings_t *cfg = settings();
    if (cfg == NULL)
    {
        return;
    }

    uint8_t out = 1U;
    for (uint8_t i = 0U; i < SETTINGS_SAVED_N && out <= PAIR_SLOT_COUNT; ++i)
    {
        if (!mac_valid(cfg->saved[i].mac))
        {
            break;
        }
        pair_slot_t *dst = &s_table.slot[out - 1U];
        memset(dst, 0, sizeof(*dst));
        memcpy(dst->mac, cfg->saved[i].mac, 6U);
        copy_name(dst->name, sizeof(dst->name), cfg->saved[i].name);
        dst->used = 1U;
        ++out;
    }

    if (out > 1U)
    {
        s_table.cur = 1U;
        (void)recount();
        ESP_LOGI(TAG, "migrated %u headset(s) from settings.saved", (unsigned)s_table.count);
    }
}

void pair_slots_init(void)
{
    set_defaults();

    esp_err_t err = nvs_open(PAIR_SLOTS_NAMESPACE, NVS_READWRITE, &s_nvs);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "nvs_open failed: %s", esp_err_to_name(err));
        s_ready = false;
        return;
    }

    s_ready = true;

    if (!load_from_nvs())
    {
        set_defaults();
        migrate_from_saved();
        (void)save_to_nvs();
    }

    ESP_LOGI(TAG, "slots ready: cur=%u used=%u", (unsigned)s_table.cur,
             (unsigned)s_table.count);
}

uint8_t pair_slots_cur(void)
{
    return s_table.cur;
}

bool pair_slots_get(uint8_t slot, pair_slot_t *out)
{
    if (!slot_valid(slot) || out == NULL)
    {
        return false;
    }
    const pair_slot_t *src = &s_table.slot[slot - 1U];
    if (src->used == 0U || !mac_valid(src->mac))
    {
        return false;
    }
    *out = *src;
    return true;
}

bool pair_slots_set(uint8_t slot, const uint8_t mac[6], const char *name)
{
    if (!slot_valid(slot) || mac == NULL || !mac_valid(mac))
    {
        return false;
    }

    /* 同一 MAC 只保留一个槽位：配到新槽时自动搬移并清空旧槽。 */
    char old_name[PAIR_SLOT_NAME_LEN] = {0};
    for (uint8_t i = 0U; i < PAIR_SLOT_COUNT; ++i)
    {
        if (i != (uint8_t)(slot - 1U) && s_table.slot[i].used != 0U &&
            memcmp(s_table.slot[i].mac, mac, 6U) == 0)
        {
            copy_name(old_name, sizeof(old_name), s_table.slot[i].name);
            memset(&s_table.slot[i], 0, sizeof(s_table.slot[i]));
            if (s_table.cur == (uint8_t)(i + 1U))
            {
                s_table.cur = slot;
            }
        }
    }

    pair_slot_t *dst = &s_table.slot[slot - 1U];
    memset(dst, 0, sizeof(*dst));
    memcpy(dst->mac, mac, 6U);
    copy_name(dst->name, sizeof(dst->name),
              (name != NULL && name[0] != '\0') ? name : old_name);
    dst->used = 1U;

    (void)recount();
    return save_to_nvs();
}

bool pair_slots_clear(uint8_t slot)
{
    if (!slot_valid(slot))
    {
        return false;
    }

    memset(&s_table.slot[slot - 1U], 0, sizeof(s_table.slot[0]));
    if (s_table.cur == slot)
    {
        s_table.cur = 0U;
    }
    (void)recount();
    return save_to_nvs();
}

bool pair_slots_rename(uint8_t slot, const char *name)
{
    if (!slot_valid(slot) || name == NULL)
    {
        return false;
    }

    pair_slot_t *dst = &s_table.slot[slot - 1U];
    if (dst->used == 0U)
    {
        return false;
    }
    copy_name(dst->name, sizeof(dst->name), name);
    return save_to_nvs();
}

void pair_slots_mark_used(uint8_t slot)
{
    if (!slot_valid(slot) || s_table.slot[slot - 1U].used == 0U)
    {
        return;
    }
    if (s_table.cur != slot)
    {
        s_table.cur = slot;
        (void)save_to_nvs();
    }
}

int pair_slots_find_by_mac(const uint8_t mac[6])
{
    if (mac == NULL)
    {
        return 0;
    }
    for (uint8_t i = 0U; i < PAIR_SLOT_COUNT; ++i)
    {
        if (s_table.slot[i].used != 0U &&
            memcmp(s_table.slot[i].mac, mac, 6U) == 0)
        {
            return (int)(i + 1U);
        }
    }
    return 0;
}

uint8_t pair_slots_count(void)
{
    return recount();
}

uint32_t pair_slots_blob_size(void)
{
    return (uint32_t)sizeof(pair_slot_table_t);
}
