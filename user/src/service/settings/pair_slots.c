/**
 * @file pair_slots.c
 * @brief 4 个固定耳机槽位的持久化表（独立 NVS key；音频表 v4 支持 LDAC/LHDC/AAC/SBC 格式）
 */

#include "pair_slots.h"

#include <string.h>

#include "settings.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define PAIR_SLOTS_NAMESPACE "usbpods"
#define PAIR_SLOTS_KEY       "slots"
#define PAIR_CAPS_KEY        "caps"
#define PAIR_AUDIO_KEY       "audiocfg"
#define PAIR_SLOTS_MAGIC     0x534C5453U /* 'SLTS' */
#define PAIR_SLOTS_VERSION   1U
#define PAIR_AUDIO_MAGIC     0x534C4155U /* 'SLUA' */
#define PAIR_AUDIO_VERSION   5U

typedef struct __attribute__((packed))
{
    uint8_t codec_dis;
    uint8_t ldac_quality;
    uint8_t lhdc_rate;
    uint8_t tx_mode;
    int8_t  tx_dbm;
} pair_slot_audio_v1_t;

typedef struct __attribute__((packed))
{
    uint32_t              magic;
    uint8_t               version;
    uint8_t               reserved[3];
    pair_slot_audio_v1_t  slot[PAIR_SLOT_COUNT];
} pair_audio_table_v1_t;

typedef struct __attribute__((packed))
{
    uint8_t codec_dis;
    uint8_t ldac_quality;
    uint8_t lhdc_rate;
    uint8_t lhdc_hz;
    uint8_t lhdc_bits;
    uint8_t tx_mode;
    int8_t  tx_dbm;
} pair_slot_audio_v2_t;

typedef struct __attribute__((packed))
{
    uint32_t              magic;
    uint8_t               version;
    uint8_t               reserved[3];
    pair_slot_audio_v2_t  slot[PAIR_SLOT_COUNT];
} pair_audio_table_v2_t;

typedef struct __attribute__((packed))
{
    uint8_t codec_dis;
    uint8_t ldac_quality;
    uint8_t ldac_hz;
    uint8_t ldac_bits;
    uint8_t lhdc_rate;
    uint8_t lhdc_hz;
    uint8_t lhdc_bits;
    uint8_t tx_mode;
    int8_t  tx_dbm;
} pair_slot_audio_v3_t;

typedef struct __attribute__((packed))
{
    uint32_t              magic;
    uint8_t               version;
    uint8_t               reserved[3];
    pair_slot_audio_v3_t  slot[PAIR_SLOT_COUNT];
} pair_audio_table_v3_t;

typedef struct __attribute__((packed))
{
    uint8_t codec_dis;
    uint8_t ldac_quality;
    uint8_t ldac_hz;
    uint8_t ldac_bits;
    uint8_t lhdc_rate;
    uint8_t lhdc_hz;
    uint8_t lhdc_bits;
    uint8_t tx_mode;
    int8_t  tx_dbm;
    uint8_t aac_hz;
    uint8_t sbc_hz;
} pair_slot_audio_v4_t;

typedef struct __attribute__((packed))
{
    uint32_t              magic;
    uint8_t               version;
    uint8_t               reserved[3];
    pair_slot_audio_v4_t  slot[PAIR_SLOT_COUNT];
} pair_audio_table_v4_t;

typedef struct __attribute__((packed))
{
    uint32_t          magic;
    uint8_t           version;
    uint8_t           reserved[3];
    pair_slot_audio_t slot[PAIR_SLOT_COUNT];
} pair_audio_table_t;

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
static pair_audio_table_t s_audio;
static nvs_handle_t      s_nvs;
static bool              s_ready;
static SemaphoreHandle_t s_mutex;
/* 音频配置/能力表采用 300 ms 防抖写 NVS，避免在播放或 UI 连续操作时
   于 BTstack/console 上下文触发多次 flash commit。 */
static volatile bool     s_audio_dirty;
static volatile bool     s_caps_dirty;
static volatile bool     s_table_dirty;
static volatile int64_t  s_dirty_us;
static SemaphoreHandle_t s_save_mutex;
#define PAIR_SLOTS_SAVE_DEBOUNCE_US (300LL * 1000LL)

static void pair_lock(void)
{
    if (s_mutex != NULL) (void)xSemaphoreTake(s_mutex, portMAX_DELAY);
}

static void pair_unlock(void)
{
    if (s_mutex != NULL) (void)xSemaphoreGive(s_mutex);
}
static uint8_t           s_caps[PAIR_SLOT_COUNT];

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

static void load_caps(void)
{
    size_t len = sizeof(s_caps);
    if (nvs_get_blob(s_nvs, PAIR_CAPS_KEY, s_caps, &len) != ESP_OK ||
        len != sizeof(s_caps))
    {
        memset(s_caps, 0, sizeof(s_caps));
    }
}

static bool save_caps_blob(const uint8_t *caps)
{
    if (!s_ready)
    {
        return false;
    }
    if (nvs_set_blob(s_nvs, PAIR_CAPS_KEY, caps, sizeof(s_caps)) != ESP_OK)
    {
        return false;
    }
    return nvs_commit(s_nvs) == ESP_OK;
}

void pair_slots_audio_defaults(pair_slot_audio_t *out)
{
    if (out == NULL)
    {
        return;
    }
    memset(out, 0, sizeof(*out));
    out->ldac_quality = 2U;   /* 660 kbps */
    out->lhdc_rate    = 0U;   /* auto: 900 kbps（统一布局） */
    out->tx_mode      = 1U;   /* fixed */
    out->tx_dbm       = 18;
    out->ldac_pkt     = PAIR_PKT_AUTO;
    out->lhdc_pkt     = PAIR_PKT_AUTO;
}

static void audio_set_defaults(void)
{
    memset(&s_audio, 0, sizeof(s_audio));
    s_audio.magic   = PAIR_AUDIO_MAGIC;
    s_audio.version = PAIR_AUDIO_VERSION;
    for (uint8_t i = 0U; i < PAIR_SLOT_COUNT; ++i)
    {
        pair_slots_audio_defaults(&s_audio.slot[i]);
    }
}

static bool save_audio_blob(const pair_audio_table_t *audio)
{
    if (!s_ready)
    {
        return false;
    }
    if (nvs_set_blob(s_nvs, PAIR_AUDIO_KEY, audio, sizeof(*audio)) != ESP_OK)
    {
        return false;
    }
    return nvs_commit(s_nvs) == ESP_OK;
}

/* Legacy slot code 4 was 192000; LHDC now caps at 96k. Keep 4 reserved
   and interpret persisted old data as 96000 in memory (no boot write). */
static uint8_t lhdc_hz_normalize(uint8_t code)
{
    if (code <= 3U)
    {
        return code;
    }
    if (code == 4U)
    {
        return 3U;
    }
    return 0U;
}

static void sanitize_audio_lhdc_hz(void)
{
    for (uint8_t i = 0U; i < PAIR_SLOT_COUNT; ++i)
    {
        s_audio.slot[i].lhdc_hz = lhdc_hz_normalize(s_audio.slot[i].lhdc_hz);
    }
}

static void load_audio(void)
{
    size_t len = sizeof(s_audio);
    if (nvs_get_blob(s_nvs, PAIR_AUDIO_KEY, &s_audio, &len) == ESP_OK &&
        len == sizeof(s_audio) &&
        s_audio.magic == PAIR_AUDIO_MAGIC &&
        s_audio.version == PAIR_AUDIO_VERSION)
    {
        sanitize_audio_lhdc_hz();
        return;
    }

    pair_audio_table_v4_t v4;
    size_t v4_len = sizeof(v4);
    if (nvs_get_blob(s_nvs, PAIR_AUDIO_KEY, &v4, &v4_len) == ESP_OK &&
        v4_len == sizeof(v4) &&
        v4.magic == PAIR_AUDIO_MAGIC &&
        v4.version == 4U)
    {
        memset(&s_audio, 0, sizeof(s_audio));
        s_audio.magic   = PAIR_AUDIO_MAGIC;
        s_audio.version = PAIR_AUDIO_VERSION;
        for (uint8_t i = 0; i < PAIR_SLOT_COUNT; ++i)
        {
            s_audio.slot[i].codec_dis    = v4.slot[i].codec_dis;
            s_audio.slot[i].ldac_quality = v4.slot[i].ldac_quality;
            s_audio.slot[i].ldac_hz      = v4.slot[i].ldac_hz;
            s_audio.slot[i].ldac_bits    = v4.slot[i].ldac_bits;
            s_audio.slot[i].lhdc_rate    = v4.slot[i].lhdc_rate;
            s_audio.slot[i].lhdc_hz      = v4.slot[i].lhdc_hz;
            s_audio.slot[i].lhdc_bits    = v4.slot[i].lhdc_bits;
            s_audio.slot[i].tx_mode      = v4.slot[i].tx_mode;
            s_audio.slot[i].tx_dbm       = v4.slot[i].tx_dbm;
            s_audio.slot[i].aac_hz       = v4.slot[i].aac_hz;
            s_audio.slot[i].sbc_hz       = v4.slot[i].sbc_hz;
            s_audio.slot[i].ldac_pkt     = PAIR_PKT_AUTO;
            s_audio.slot[i].lhdc_pkt     = PAIR_PKT_AUTO;
        }
        sanitize_audio_lhdc_hz();
        (void)save_audio_blob(&s_audio);
        return;
    }

    pair_audio_table_v3_t v3;
    size_t v3_len = sizeof(v3);
    if (nvs_get_blob(s_nvs, PAIR_AUDIO_KEY, &v3, &v3_len) == ESP_OK &&
        v3_len == sizeof(v3) &&
        v3.magic == PAIR_AUDIO_MAGIC &&
        v3.version == 3U)
    {
        memset(&s_audio, 0, sizeof(s_audio));
        s_audio.magic   = PAIR_AUDIO_MAGIC;
        s_audio.version = PAIR_AUDIO_VERSION;
        for (uint8_t i = 0; i < PAIR_SLOT_COUNT; ++i)
        {
            s_audio.slot[i].codec_dis    = v3.slot[i].codec_dis;
            s_audio.slot[i].ldac_quality = v3.slot[i].ldac_quality;
            s_audio.slot[i].ldac_hz      = v3.slot[i].ldac_hz;
            s_audio.slot[i].ldac_bits    = v3.slot[i].ldac_bits;
            s_audio.slot[i].lhdc_rate    = v3.slot[i].lhdc_rate;
            s_audio.slot[i].lhdc_hz      = v3.slot[i].lhdc_hz;
            s_audio.slot[i].lhdc_bits    = v3.slot[i].lhdc_bits;
            s_audio.slot[i].tx_mode      = v3.slot[i].tx_mode;
            s_audio.slot[i].tx_dbm       = v3.slot[i].tx_dbm;
        }
        sanitize_audio_lhdc_hz();
        (void)save_audio_blob(&s_audio);
        return;
    }

    pair_audio_table_v2_t v2;
    size_t v2_len = sizeof(v2);
    if (nvs_get_blob(s_nvs, PAIR_AUDIO_KEY, &v2, &v2_len) == ESP_OK &&
        v2_len == sizeof(v2) &&
        v2.magic == PAIR_AUDIO_MAGIC &&
        v2.version == 2U)
    {
        memset(&s_audio, 0, sizeof(s_audio));
        s_audio.magic   = PAIR_AUDIO_MAGIC;
        s_audio.version = PAIR_AUDIO_VERSION;
        for (uint8_t i = 0; i < PAIR_SLOT_COUNT; ++i)
        {
            s_audio.slot[i].codec_dis    = v2.slot[i].codec_dis;
            s_audio.slot[i].ldac_quality = v2.slot[i].ldac_quality;
            s_audio.slot[i].lhdc_rate    = v2.slot[i].lhdc_rate;
            s_audio.slot[i].lhdc_hz      = v2.slot[i].lhdc_hz;
            s_audio.slot[i].lhdc_bits    = v2.slot[i].lhdc_bits;
            s_audio.slot[i].tx_mode      = v2.slot[i].tx_mode;
            s_audio.slot[i].tx_dbm       = v2.slot[i].tx_dbm;
        }
        sanitize_audio_lhdc_hz();
        (void)save_audio_blob(&s_audio);
        return;
    }

    pair_audio_table_v1_t v1;
    size_t v1_len = sizeof(v1);
    if (nvs_get_blob(s_nvs, PAIR_AUDIO_KEY, &v1, &v1_len) == ESP_OK &&
        v1_len == sizeof(v1) &&
        v1.magic == PAIR_AUDIO_MAGIC &&
        v1.version == 1U)
    {
        memset(&s_audio, 0, sizeof(s_audio));
        s_audio.magic   = PAIR_AUDIO_MAGIC;
        s_audio.version = PAIR_AUDIO_VERSION;
        for (uint8_t i = 0; i < PAIR_SLOT_COUNT; ++i)
        {
            s_audio.slot[i].codec_dis    = v1.slot[i].codec_dis;
            s_audio.slot[i].ldac_quality = v1.slot[i].ldac_quality;
            s_audio.slot[i].lhdc_rate    = v1.slot[i].lhdc_rate;
            s_audio.slot[i].tx_mode      = v1.slot[i].tx_mode;
            s_audio.slot[i].tx_dbm       = v1.slot[i].tx_dbm;
        }
        sanitize_audio_lhdc_hz();
        (void)save_audio_blob(&s_audio);
        return;
    }

    audio_set_defaults();
    (void)save_audio_blob(&s_audio);
}

static bool save_table_blob(const pair_slot_table_t *table)
{
    if (!s_ready)
    {
        return false;
    }

    esp_err_t err = nvs_set_blob(s_nvs, PAIR_SLOTS_KEY, table, sizeof(*table));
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

/* 持锁快照并在 NVS 写前清脏标志；锁外执行 flash 写入。写失败重新标脏；
   写入期间的新修改会把脏标志重新置位，由下一次 tick/flush 保存。 */
static bool pair_slots_save_pending(void)
{
    if (!s_ready)
    {
        return false;
    }
    if (s_save_mutex != NULL)
    {
        (void)xSemaphoreTake(s_save_mutex, portMAX_DELAY);
    }
    bool do_table = false, do_caps = false, do_audio = false;
    pair_slot_table_t t_snap;
    pair_audio_table_t a_snap;
    uint8_t c_snap[PAIR_SLOT_COUNT];
    pair_lock();
    do_table = s_table_dirty;
    do_caps  = s_caps_dirty;
    do_audio = s_audio_dirty;
    if (do_table)
    {
        t_snap = s_table;
        s_table_dirty = false;
    }
    if (do_caps)
    {
        memcpy(c_snap, s_caps, sizeof(c_snap));
        s_caps_dirty = false;
    }
    if (do_audio)
    {
        a_snap = s_audio;
        s_audio_dirty = false;
    }
    pair_unlock();

    bool ok = true;
    bool failed = false;
    if (do_caps && !save_caps_blob(c_snap))
    {
        ok = false;
        failed = true;
    }
    if (do_audio && !save_audio_blob(&a_snap))
    {
        ok = false;
        failed = true;
    }
    if (do_table && !save_table_blob(&t_snap))
    {
        ok = false;
        failed = true;
    }
    if (failed)
    {
        pair_lock();
        if (do_caps) s_caps_dirty = true;
        if (do_audio) s_audio_dirty = true;
        if (do_table) s_table_dirty = true;
        s_dirty_us = esp_timer_get_time();
        pair_unlock();
    }
    if (s_save_mutex != NULL)
    {
        (void)xSemaphoreGive(s_save_mutex);
    }
    return ok;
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
    s_audio_dirty = false;
    s_caps_dirty = false;
    s_table_dirty = false;
    s_dirty_us = 0;
    if (s_mutex == NULL) s_mutex = xSemaphoreCreateMutex();
    if (s_save_mutex == NULL) s_save_mutex = xSemaphoreCreateMutex();

    if (!load_from_nvs())
    {
        set_defaults();
        migrate_from_saved();
        (void)save_table_blob(&s_table);
    }
    load_caps();
    load_audio();

    ESP_LOGI(TAG, "slots ready: cur=%u used=%u", (unsigned)s_table.cur,
             (unsigned)s_table.count);
}

uint8_t pair_slots_cur(void)
{
    pair_lock();
    const uint8_t cur = s_table.cur;
    pair_unlock();
    return cur;
}

bool pair_slots_get(uint8_t slot, pair_slot_t *out)
{
    if (!slot_valid(slot) || out == NULL)
    {
        return false;
    }
    pair_lock();
    const pair_slot_t *src = &s_table.slot[slot - 1U];
    const bool ok = (src->used != 0U && mac_valid(src->mac));
    if (ok) *out = *src;
    pair_unlock();
    return ok;
}

bool pair_slots_set(uint8_t slot, const uint8_t mac[6], const char *name)
{
    if (!slot_valid(slot) || mac == NULL || !mac_valid(mac))
    {
        return false;
    }

    pair_lock();
    /* 同一 MAC 只保留一个槽位：配到新槽时自动搬移并清空旧槽。 */
    char old_name[PAIR_SLOT_NAME_LEN] = {0};
    uint8_t moved_caps = 0U;
    pair_slot_audio_t moved_audio;
    pair_slots_audio_defaults(&moved_audio);
    bool moved = false;
    for (uint8_t i = 0U; i < PAIR_SLOT_COUNT; ++i)
    {
        if (i != (uint8_t)(slot - 1U) && s_table.slot[i].used != 0U &&
            memcmp(s_table.slot[i].mac, mac, 6U) == 0)
        {
            copy_name(old_name, sizeof(old_name), s_table.slot[i].name);
            moved_caps = s_caps[i];
            moved_audio = s_audio.slot[i];
            moved = true;
            memset(&s_table.slot[i], 0, sizeof(s_table.slot[i]));
            s_caps[i] = 0U;
            pair_slots_audio_defaults(&s_audio.slot[i]);
            if (s_table.cur == (uint8_t)(i + 1U))
            {
                s_table.cur = slot;
            }
        }
    }

    pair_slot_t *dst = &s_table.slot[slot - 1U];
    const bool same_mac = dst->used != 0U && memcmp(dst->mac, mac, 6U) == 0;
    const uint8_t keep_caps = same_mac ? s_caps[slot - 1U] : moved_caps;
    const pair_slot_audio_t keep_audio =
        same_mac ? s_audio.slot[slot - 1U] : moved_audio;
    const bool keep_audio_valid = same_mac || moved;
    /* 同 MAC 重配时如果新名字为空（manual pair/scan 拿不到名字），保留
       原槽位名字；只有跨槽搬移才使用 old_name。 */
    char keep_name[PAIR_SLOT_NAME_LEN] = {0};
    if (same_mac)
    {
        memcpy(keep_name, dst->name, sizeof(keep_name));
        keep_name[sizeof(keep_name) - 1U] = '\0';
    }
    else
    {
        memcpy(keep_name, old_name, sizeof(keep_name));
        keep_name[sizeof(keep_name) - 1U] = '\0';
    }

    memset(dst, 0, sizeof(*dst));
    memcpy(dst->mac, mac, 6U);
    copy_name(dst->name, sizeof(dst->name),
              (name != NULL && name[0] != '\0') ? name : keep_name);
    dst->used = 1U;

    /* 同 MAC 重配/槽位搬移保留已有的编码能力与每槽配置；只有真正换成
       另一副耳机时才回到默认值。 */
    s_caps[slot - 1U] = keep_caps;
    if (keep_audio_valid)
    {
        s_audio.slot[slot - 1U] = keep_audio;
    }
    else
    {
        pair_slots_audio_defaults(&s_audio.slot[slot - 1U]);
    }
    s_caps_dirty  = true;
    s_audio_dirty = true;
    s_table_dirty = true;
    s_dirty_us    = esp_timer_get_time();

    (void)recount();
    pair_unlock();
    /* NVS 提交交给 settings_task 防抖写，避免在 BTstack 配对事件里
       同步 flash commit 阻塞音频发送。 */
    return true;
}

bool pair_slots_clear(uint8_t slot)
{
    if (!slot_valid(slot))
    {
        return false;
    }

    pair_lock();
    memset(&s_table.slot[slot - 1U], 0, sizeof(s_table.slot[0]));
    s_caps[slot - 1U] = 0U;
    pair_slots_audio_defaults(&s_audio.slot[slot - 1U]);
    s_caps_dirty  = true;
    s_audio_dirty = true;
    s_table_dirty = true;
    s_dirty_us    = esp_timer_get_time();
    if (s_table.cur == slot)
    {
        s_table.cur = 0U;
    }
    (void)recount();
    pair_unlock();
    return true;
}

bool pair_slots_rename(uint8_t slot, const char *name)
{
    if (!slot_valid(slot) || name == NULL)
    {
        return false;
    }

    pair_lock();
    pair_slot_t *dst = &s_table.slot[slot - 1U];
    if (dst->used == 0U)
    {
        pair_unlock();
        return false;
    }
    copy_name(dst->name, sizeof(dst->name), name);
    s_table_dirty = true;
    s_dirty_us    = esp_timer_get_time();
    pair_unlock();
    /* 控制台命令：立即锁外落盘，保持“OK 即持久化”的语义。 */
    return pair_slots_save_pending();
}

void pair_slots_mark_used(uint8_t slot)
{
    if (!slot_valid(slot))
    {
        return;
    }
    pair_lock();
    if (s_table.slot[slot - 1U].used == 0U)
    {
        pair_unlock();
        return;
    }
    if (s_table.cur != slot)
    {
        s_table.cur = slot;
        s_table_dirty = true;
        s_dirty_us    = esp_timer_get_time();
    }
    pair_unlock();
}

int pair_slots_find_by_mac(const uint8_t mac[6])
{
    if (mac == NULL)
    {
        return 0;
    }
    pair_lock();
    int found = 0;
    for (uint8_t i = 0U; i < PAIR_SLOT_COUNT; ++i)
    {
        if (s_table.slot[i].used != 0U &&
            memcmp(s_table.slot[i].mac, mac, 6U) == 0)
        {
            found = (int)(i + 1U);
            break;
        }
    }
    pair_unlock();
    return found;
}

uint8_t pair_slots_caps_get(uint8_t slot)
{
    if (!slot_valid(slot)) return 0U;
    pair_lock();
    const uint8_t caps = s_caps[slot - 1U];
    pair_unlock();
    return caps;
}

void pair_slots_caps_set(uint8_t slot, uint8_t caps)
{
    if (!slot_valid(slot))
    {
        return;
    }
    pair_lock();
    if (s_table.slot[slot - 1U].used == 0U)
    {
        pair_unlock();
        return;
    }
    if (s_caps[slot - 1U] != caps)
    {
        s_caps[slot - 1U] = caps;
        s_caps_dirty = true;
        s_dirty_us = esp_timer_get_time();
    }
    pair_unlock();
}

void pair_slots_caps_clear(uint8_t slot)
{
    pair_slots_caps_set(slot, 0U);
}

bool pair_slots_audio_get(uint8_t slot, pair_slot_audio_t *out)
{
    if (!slot_valid(slot) || out == NULL) return false;
    pair_lock();
    *out = s_audio.slot[slot - 1U];
    out->lhdc_hz = lhdc_hz_normalize(out->lhdc_hz);
    if (out->ldac_pkt > PAIR_PKT_3DH5) out->ldac_pkt = PAIR_PKT_AUTO;
    if (out->lhdc_pkt > PAIR_PKT_3DH5) out->lhdc_pkt = PAIR_PKT_AUTO;
    pair_unlock();
    return true;
}

bool pair_slots_audio_set(uint8_t slot, const pair_slot_audio_t *cfg)
{
    if (!slot_valid(slot) || cfg == NULL)
    {
        return false;
    }
    pair_lock();
    if (s_table.slot[slot - 1U].used == 0U)
    {
        pair_unlock();
        return false;
    }
    s_audio.slot[slot - 1U] = *cfg;
    s_audio.slot[slot - 1U].lhdc_hz = lhdc_hz_normalize(cfg->lhdc_hz);
    if (s_audio.slot[slot - 1U].ldac_pkt > PAIR_PKT_3DH5)
        s_audio.slot[slot - 1U].ldac_pkt = PAIR_PKT_AUTO;
    if (s_audio.slot[slot - 1U].lhdc_pkt > PAIR_PKT_3DH5)
        s_audio.slot[slot - 1U].lhdc_pkt = PAIR_PKT_AUTO;
    s_audio_dirty = true;
    s_dirty_us = esp_timer_get_time();
    pair_unlock();
    return true;
}

uint8_t pair_slots_count(void)
{
    pair_lock();
    const uint8_t n = recount();
    pair_unlock();
    return n;
}

void pair_slots_tick(void)
{
    if (!s_ready)
    {
        return;
    }
    pair_lock();
    const bool dirty = (s_audio_dirty || s_caps_dirty || s_table_dirty);
    const int64_t dirty_us = s_dirty_us;
    pair_unlock();
    if (!dirty || (esp_timer_get_time() - dirty_us) < PAIR_SLOTS_SAVE_DEBOUNCE_US)
    {
        return;
    }
    (void)pair_slots_save_pending();
}

void pair_slots_flush(void)
{
    if (!s_ready)
    {
        return;
    }
    /* 即使脏标志已被正在进行的保存清掉，也要进入 save_pending：
       它会等待 s_save_mutex，确保重启前在途的 NVS commit 已完成。 */
    (void)pair_slots_save_pending();
}

uint32_t pair_slots_blob_size(void)
{
    return (uint32_t)sizeof(pair_slot_table_t);
}
