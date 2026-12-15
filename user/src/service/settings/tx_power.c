/**
 * @file tx_power.c
 * @brief BR/EDR ACL 默认 TX 功率：固定 dBm 或自动范围
 */

#include "tx_power.h"
#include "service/log/usbpods_log.h"

#include <string.h>

#include "esp_bt.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"

#define TX_POWER_NAMESPACE "usbpods"
#define TX_POWER_KEY       "txpwr"
#define TX_POWER_MAGIC     0x54585057U /* 'TXPW' */
#define TX_POWER_VERSION   1U
#define TX_POWER_MODE_AUTO 0U
#define TX_POWER_MODE_FIX  1U
#define TX_POWER_DEFAULT_DBM 18

typedef struct __attribute__((packed))
{
    uint32_t magic;
    uint8_t  version;
    uint8_t  mode;   /* 0 = auto, 1 = fixed */
    int8_t   dbm;
} tx_power_cfg_t;

static const char *TAG = "tx_power";
static tx_power_cfg_t s_cfg;
static nvs_handle_t   s_nvs;
static bool           s_ready;
static SemaphoreHandle_t s_lock;
static SemaphoreHandle_t s_save_lock;
static volatile uint32_t s_apply_gen;
static volatile bool     s_dirty;
static volatile int64_t  s_dirty_us;
#define TX_POWER_SAVE_DEBOUNCE_US (300LL * 1000LL)

static void tx_lock(void)
{
    if (s_lock != NULL) (void)xSemaphoreTake(s_lock, portMAX_DELAY);
}

static void tx_unlock(void)
{
    if (s_lock != NULL) (void)xSemaphoreGive(s_lock);
}

static void set_defaults(void)
{
    memset(&s_cfg, 0, sizeof(s_cfg));
    s_cfg.magic   = TX_POWER_MAGIC;
    s_cfg.version = TX_POWER_VERSION;
    s_cfg.mode    = TX_POWER_MODE_FIX;
    s_cfg.dbm     = TX_POWER_DEFAULT_DBM;
}

static bool save_blob(const tx_power_cfg_t *cfg)
{
    if (!s_ready)
    {
        return false;
    }
    esp_err_t err = nvs_set_blob(s_nvs, TX_POWER_KEY, cfg, sizeof(*cfg));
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

static void mark_dirty_locked(void)
{
    s_dirty    = true;
    s_dirty_us = esp_timer_get_time();
}

bool tx_power_flush(void)
{
    if (!s_ready)
    {
        return false;
    }
    if (s_save_lock != NULL)
    {
        (void)xSemaphoreTake(s_save_lock, portMAX_DELAY);
    }
    bool dirty;
    tx_power_cfg_t snap;
    tx_lock();
    dirty = s_dirty;
    snap = s_cfg;
    s_dirty = false;
    tx_unlock();
    if (!dirty)
    {
        if (s_save_lock != NULL) (void)xSemaphoreGive(s_save_lock);
        return true;
    }
    const bool ok = save_blob(&snap);
    if (!ok)
    {
        tx_lock();
        mark_dirty_locked();
        tx_unlock();
    }
    if (s_save_lock != NULL) (void)xSemaphoreGive(s_save_lock);
    return ok;
}

void tx_power_tick(void)
{
    if (!s_ready)
    {
        return;
    }
    tx_lock();
    const bool dirty = s_dirty;
    const int64_t dirty_us = s_dirty_us;
    tx_unlock();
    if (dirty && (esp_timer_get_time() - dirty_us) >= TX_POWER_SAVE_DEBOUNCE_US)
    {
        (void)tx_power_flush();
    }
}

void tx_power_init(void)
{
    if (s_lock == NULL)
    {
        s_lock = xSemaphoreCreateMutex();
    }
    if (s_save_lock == NULL)
    {
        s_save_lock = xSemaphoreCreateMutex();
    }
    set_defaults();

    esp_err_t err = nvs_open(TX_POWER_NAMESPACE, NVS_READWRITE, &s_nvs);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "nvs_open failed: %s", esp_err_to_name(err));
        s_ready = false;
        return;
    }
    s_ready = true;

    size_t len = sizeof(s_cfg);
    err = nvs_get_blob(s_nvs, TX_POWER_KEY, &s_cfg, &len);
    if (err != ESP_OK || len != sizeof(s_cfg) ||
        s_cfg.magic != TX_POWER_MAGIC || s_cfg.version != TX_POWER_VERSION)
    {
        set_defaults();
        (void)save_blob(&s_cfg);
    }

    ESP_LOGI(TAG, "tx power: %s%s", (s_cfg.mode == TX_POWER_MODE_AUTO) ? "auto" : "fixed",
             (s_cfg.mode == TX_POWER_MODE_AUTO) ? "" : " dBm");
}

void tx_power_apply(void)
{
    /* 控制器 API 在锁外调用：BTstack 的 HCI_WORKING 回调和 CPU0 的
       console 命令都可能走到这里，持锁调用可能形成跨任务等待。用 generation
       重试保证并发修改时最终应用的是最新配置。 */
    for (int attempt = 0; attempt < 4; ++attempt)
    {
        tx_lock();
        const uint8_t mode = s_cfg.mode;
        const int8_t dbm_cfg = s_cfg.dbm;
        const uint32_t gen = s_apply_gen;
        tx_unlock();

        int8_t chip_min = 0;
        int8_t chip_max = 0;
        if (esp_bredr_tx_power_range_get(&chip_min, &chip_max) != ESP_OK)
        {
            ULOG_LITE("TX power: chip range query failed\n");
            return;
        }
        int8_t dbm = dbm_cfg;
        if (dbm < chip_min) dbm = chip_min;
        if (dbm > chip_max) dbm = chip_max;
        const int8_t min = (mode == TX_POWER_MODE_AUTO) ? chip_min : dbm;
        const int8_t max = (mode == TX_POWER_MODE_AUTO) ? chip_max : dbm;
        const esp_err_t err = esp_bredr_acl_dft_tx_power_range_set(min, max);
        ULOG_LITE("TX power: %s %d..%d dBm (%s)\n",
               (mode == TX_POWER_MODE_AUTO) ? "AUTO" : "FIXED",
               min, max, esp_err_to_name(err));

        tx_lock();
        const bool unchanged = (s_apply_gen == gen);
        tx_unlock();
        if (unchanged)
        {
            break;
        }
    }
}

bool tx_power_is_auto(void)
{
    tx_lock();
    const bool auto_mode = (s_cfg.mode == TX_POWER_MODE_AUTO);
    tx_unlock();
    return auto_mode;
}

int8_t tx_power_dbm(void)
{
    tx_lock();
    const int8_t dbm = s_cfg.dbm;
    tx_unlock();
    return dbm;
}

void tx_power_set_auto(void)
{
    /* apply_slot_audio_cfg() 每次 ACL 连接都会调用这里；值没变就不要
       同步写 NVS（flash cache stall 会卡住音频 slot/编码路径）。 */
    tx_lock();
    if (s_cfg.mode != TX_POWER_MODE_AUTO)
    {
        s_cfg.mode = TX_POWER_MODE_AUTO;
        ++s_apply_gen;
        mark_dirty_locked();
    }
    tx_unlock();
    tx_power_apply();
}

bool tx_power_set_dbm(int8_t dbm)
{
    if (dbm < -24 || dbm > 20)
    {
        return false;
    }
    tx_lock();
    if (s_cfg.mode != TX_POWER_MODE_FIX || s_cfg.dbm != dbm)
    {
        s_cfg.mode = TX_POWER_MODE_FIX;
        s_cfg.dbm  = dbm;
        ++s_apply_gen;
        mark_dirty_locked();
    }
    tx_unlock();
    tx_power_apply();
    return true;
}

uint32_t tx_power_blob_size(void)
{
    return (uint32_t)sizeof(tx_power_cfg_t);
}
