#include "bt_volume.h"

#include <stdbool.h>
#include <stdint.h>

#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "nvs.h"

#define BT_VOLUME_NS  "usbpods"
#define BT_VOLUME_KEY "btvol"
#define BT_VOLUME_DEFAULT 100U
#define BT_VOLUME_DEBOUNCE_US (300LL * 1000LL)

static portMUX_TYPE      s_vol_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool     s_dirty;
static uint8_t           s_pending;
static int64_t           s_dirty_us;
/* 最近一次确认写入 NVS 的值；重复的 AVRCP/USB 音量通知直接忽略，
   避免连接时白写一次 flash。 */
static uint8_t           s_persisted;
static bool              s_persisted_valid;
/* tick/flush 的“取值 + 写 NVS”串行化：避免 reboot flush 抢在 settings
   task 写入旧值期间重启，或两次 NVS 写交错导致旧值覆盖新值。 */
static SemaphoreHandle_t s_nvs_lock;

void bt_volume_init(void)
{
    if (s_nvs_lock == NULL)
    {
        s_nvs_lock = xSemaphoreCreateMutex();
    }
}

static void volume_nvs_lock(void)
{
    if (s_nvs_lock != NULL)
    {
        (void)xSemaphoreTake(s_nvs_lock, portMAX_DELAY);
    }
}

static void volume_nvs_unlock(void)
{
    if (s_nvs_lock != NULL)
    {
        (void)xSemaphoreGive(s_nvs_lock);
    }
}

uint8_t bt_volume_load(void)
{
    nvs_handle_t h;
    uint8_t value = BT_VOLUME_DEFAULT;
    bool valid = false;
    if (nvs_open(BT_VOLUME_NS, NVS_READONLY, &h) == ESP_OK)
    {
        if (nvs_get_u8(h, BT_VOLUME_KEY, &value) == ESP_OK && value <= 127U)
        {
            valid = true;
        }
        else
        {
            value = BT_VOLUME_DEFAULT;
        }
        nvs_close(h);
    }
    taskENTER_CRITICAL(&s_vol_mux);
    s_persisted = value;
    s_persisted_valid = valid;
    taskEXIT_CRITICAL(&s_vol_mux);
    return value;
}

static bool volume_write_nvs(uint8_t value)
{
    nvs_handle_t h;
    if (nvs_open(BT_VOLUME_NS, NVS_READWRITE, &h) != ESP_OK)
    {
        return false;
    }
    bool ok = false;
    if (nvs_set_u8(h, BT_VOLUME_KEY, value) == ESP_OK)
    {
        ok = (nvs_commit(h) == ESP_OK);
    }
    nvs_close(h);
    return ok;
}

/* 热路径（USB SET_CUR / AVRCP 通知）只记录待写值；NVS commit 留给
   settings_task 调度，避免在音频回调里触发 flash cache 停顿。 */
void bt_volume_save(uint8_t volume)
{
    if (volume > 127U)
    {
        return;
    }
    taskENTER_CRITICAL(&s_vol_mux);
    if ((s_dirty && s_pending == volume) ||
        (!s_dirty && s_persisted_valid && s_persisted == volume))
    {
        taskEXIT_CRITICAL(&s_vol_mux);
        return;
    }
    s_pending  = volume;
    s_dirty    = true;
    s_dirty_us = esp_timer_get_time();
    taskEXIT_CRITICAL(&s_vol_mux);
}

void bt_volume_tick(void)
{
    uint8_t value = 0U;
    bool flush = false;
    volume_nvs_lock();
    taskENTER_CRITICAL(&s_vol_mux);
    if (s_dirty && (esp_timer_get_time() - s_dirty_us) >= BT_VOLUME_DEBOUNCE_US)
    {
        value = s_pending;
        s_dirty = false;
        flush = true;
    }
    taskEXIT_CRITICAL(&s_vol_mux);
    if (flush)
    {
        if (volume_write_nvs(value))
        {
            taskENTER_CRITICAL(&s_vol_mux);
            s_persisted = value;
            s_persisted_valid = true;
            taskEXIT_CRITICAL(&s_vol_mux);
        }
        else
        {
            /* 写失败则恢复 dirty 供下一次 tick 重试；若期间已有更新的值
               写入（s_dirty 再次为真），不要用旧 value 覆盖它。 */
            taskENTER_CRITICAL(&s_vol_mux);
            if (!s_dirty)
            {
                s_pending = value;
                s_dirty = true;
            }
            taskEXIT_CRITICAL(&s_vol_mux);
        }
    }
    volume_nvs_unlock();
}

void bt_volume_flush(void)
{
    uint8_t value = 0U;
    bool have = false;
    volume_nvs_lock();
    taskENTER_CRITICAL(&s_vol_mux);
    if (s_dirty)
    {
        value = s_pending;
        s_dirty = false;
        have = true;
    }
    taskEXIT_CRITICAL(&s_vol_mux);
    if (have)
    {
        if (volume_write_nvs(value))
        {
            taskENTER_CRITICAL(&s_vol_mux);
            s_persisted = value;
            s_persisted_valid = true;
            taskEXIT_CRITICAL(&s_vol_mux);
        }
        else
        {
            taskENTER_CRITICAL(&s_vol_mux);
            if (!s_dirty)
            {
                s_pending = value;
                s_dirty = true;
            }
            taskEXIT_CRITICAL(&s_vol_mux);
        }
    }
    volume_nvs_unlock();
}
