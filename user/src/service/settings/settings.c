/**
 * @file settings.c
 * @brief USBPods S31 设置缓存 — NVS blob + 200 ms 防抖
 *
 * namespace "usbpods"，key "cfg" = 完整 user_settings_t。结构布局保持兼容；
 * RAM 修改由 settings_tick()/settings_flush() 提交到 NVS。
 */

#include "settings.h"

#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/portmacro.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "settings";

#define SETTINGS_NVS_NAMESPACE "usbpods"
#define SETTINGS_NVS_KEY       "cfg"
#define SETTINGS_DEBOUNCE_MS   200U

static user_settings_t s_cur;
static uint8_t          s_saved_count;
static uint8_t          s_phone_count;

static nvs_handle_t     s_nvs;
static bool             s_ready;
static volatile bool    s_dirty;
static volatile uint32_t s_generation;
static TickType_t       s_dirty_tick;
static SemaphoreHandle_t s_lock;
static SemaphoreHandle_t s_save_lock;
static portMUX_TYPE     s_state_mux = portMUX_INITIALIZER_UNLOCKED;

void settings_lock(void)
{
    if (s_lock != NULL) (void)xSemaphoreTake(s_lock, portMAX_DELAY);
}

void settings_unlock(void)
{
    if (s_lock != NULL) (void)xSemaphoreGive(s_lock);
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

static void apply_defaults(void)
{
    memset(&s_cur, 0, sizeof(s_cur));
    s_cur.cur_slot   = 1U;
    s_cur.usbset     = USBSET_BOOTCONN;
    s_cur.usb_vol_p1 = 0U;
    s_saved_count    = 0U;
    s_phone_count    = 0U;
}

static bool mac_valid(const uint8_t mac[6])
{
    bool any = false;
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

static void recount_lists(void)
{
    s_saved_count = 0U;
    while (s_saved_count < SETTINGS_SAVED_N &&
           mac_valid(s_cur.saved[s_saved_count].mac))
    {
        ++s_saved_count;
    }

    s_phone_count = 0U;
    while (s_phone_count < SETTINGS_PHONES_N &&
           mac_valid(s_cur.phones[s_phone_count].mac))
    {
        ++s_phone_count;
    }
}

void settings_init(void)
{
    apply_defaults();

    esp_err_t err = nvs_open(SETTINGS_NVS_NAMESPACE, NVS_READWRITE, &s_nvs);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "nvs_open failed: %s", esp_err_to_name(err));
        s_ready = false;
        return;
    }

    s_ready = true;

    if (s_lock == NULL)
    {
        s_lock = xSemaphoreCreateMutex();
    }
    if (s_save_lock == NULL)
    {
        s_save_lock = xSemaphoreCreateMutex();
    }

    size_t len = sizeof(s_cur);
    err = nvs_get_blob(s_nvs, SETTINGS_NVS_KEY, &s_cur, &len);
    if (err == ESP_OK && len == sizeof(s_cur))
    {
        recount_lists();
        ESP_LOGI(TAG, "loaded settings, saved=%u phones=%u",
                 (unsigned)s_saved_count, (unsigned)s_phone_count);
    }
    else
    {
        apply_defaults();
        ESP_LOGI(TAG, "settings defaults created (%s)", esp_err_to_name(err));
        settings_mark_dirty();
    }
}

user_settings_t *settings(void)
{
    return &s_cur;
}

void settings_mark_dirty(void)
{
    taskENTER_CRITICAL(&s_state_mux);
    s_dirty      = true;
    ++s_generation;
    s_dirty_tick = xTaskGetTickCount();
    taskEXIT_CRITICAL(&s_state_mux);
}

bool settings_flush(void)
{
    if (!s_ready)
    {
        return false;
    }

    /* NVS 写/erase 会阻塞数毫秒到数百毫秒并关 cache；绝不能持有
       settings_lock（BTstack/编码热路径也会取它）。这里只在锁内复制
       快照，flash 写在锁外完成；保存期间的新修改会推高 generation，
       脏标志保持到下一次写入。 */
    if (s_save_lock != NULL)
    {
        (void)xSemaphoreTake(s_save_lock, portMAX_DELAY);
    }
    user_settings_t snapshot;
    uint32_t generation;
    settings_lock();
    snapshot = s_cur;
    generation = s_generation;
    settings_unlock();

    esp_err_t err = nvs_set_blob(s_nvs, SETTINGS_NVS_KEY, &snapshot, sizeof(snapshot));
    if (err == ESP_OK)
    {
        err = nvs_commit(s_nvs);
    }
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "nvs write failed: %s", esp_err_to_name(err));
        if (s_save_lock != NULL)
        {
            (void)xSemaphoreGive(s_save_lock);
        }
        return false;
    }

    taskENTER_CRITICAL(&s_state_mux);
    if (s_generation == generation)
    {
        s_dirty = false;
    }
    taskEXIT_CRITICAL(&s_state_mux);
    if (s_save_lock != NULL)
    {
        (void)xSemaphoreGive(s_save_lock);
    }
    return true;
}

void settings_tick(void)
{
    if (!s_ready || !s_dirty)
    {
        return;
    }

    const TickType_t elapsed = xTaskGetTickCount() - s_dirty_tick;
    if (elapsed >= pdMS_TO_TICKS(SETTINGS_DEBOUNCE_MS))
    {
        (void)settings_flush();
    }
}

static int saved_find(const uint8_t mac[6])
{
    for (uint8_t i = 0U; i < s_saved_count; ++i)
    {
        if (memcmp(s_cur.saved[i].mac, mac, 6U) == 0)
        {
            return (int)i;
        }
    }
    return -1;
}

void settings_saved_add(const uint8_t mac[6], const char *name)
{
    settings_lock();
    int  index     = saved_find(mac);
    char keep_name[sizeof(s_cur.saved[0].name)];
    const bool keep = (index >= 0) && (name == NULL || name[0] == '\0');

    /* ACL 连接每次都会调用 settings_saved_add(mac, "") 记住上次设备；
       若它已经位于首位且名字不变，不能反复 mark_dirty/写 flash。 */
    if (index == 0)
    {
        const bool name_changed =
            !keep && name != NULL &&
            strncmp(s_cur.saved[0].name, name, sizeof(s_cur.saved[0].name)) != 0;
        if (!name_changed)
        {
            settings_unlock();
            return;
        }
    }

    if (keep)
    {
        memcpy(keep_name, s_cur.saved[index].name, sizeof(keep_name));
    }

    if (index < 0)
    {
        if (s_saved_count < SETTINGS_SAVED_N)
        {
            index = (int)s_saved_count;
            ++s_saved_count;
        }
        else
        {
            index = SETTINGS_SAVED_N - 1;
        }
    }

    if (index > 0)
    {
        memmove(&s_cur.saved[1], &s_cur.saved[0], (size_t)index * sizeof(s_cur.saved[0]));
    }

    memset(&s_cur.saved[0], 0, sizeof(s_cur.saved[0]));
    memcpy(s_cur.saved[0].mac, mac, 6U);
    if (keep)
    {
        memcpy(s_cur.saved[0].name, keep_name, sizeof(keep_name));
    }
    else
    {
        copy_name(s_cur.saved[0].name, sizeof(s_cur.saved[0].name), name);
    }
    settings_mark_dirty();
    settings_unlock();
}

static void saved_remove_locked(uint8_t idx)
{
    if (idx >= s_saved_count)
    {
        return;
    }
    if ((uint8_t)(idx + 1U) < s_saved_count)
    {
        memmove(&s_cur.saved[idx], &s_cur.saved[idx + 1U],
                (size_t)(s_saved_count - idx - 1U) * sizeof(s_cur.saved[0]));
    }
    --s_saved_count;
    memset(&s_cur.saved[s_saved_count], 0, sizeof(s_cur.saved[0]));
    settings_mark_dirty();
}

void settings_saved_remove(uint8_t idx)
{
    settings_lock();
    saved_remove_locked(idx);
    settings_unlock();
}

void settings_saved_forget(const uint8_t mac[6])
{
    settings_lock();
    const int index = saved_find(mac);
    if (index >= 0)
    {
        saved_remove_locked((uint8_t)index);
    }
    settings_unlock();
}

static int phone_find(const uint8_t mac[6])
{
    for (uint8_t i = 0U; i < s_phone_count; ++i)
    {
        if (memcmp(s_cur.phones[i].mac, mac, 6U) == 0)
        {
            return (int)i;
        }
    }
    return -1;
}

void settings_phone_add(const uint8_t mac[6], const char *name)
{
    settings_lock();
    int index = phone_find(mac);

    if (index < 0)
    {
        if (s_phone_count < SETTINGS_PHONES_N)
        {
            index = (int)s_phone_count;
            ++s_phone_count;
        }
        else
        {
            index = SETTINGS_PHONES_N - 1;
        }
    }

    if (index > 0)
    {
        memmove(&s_cur.phones[1], &s_cur.phones[0], (size_t)index * sizeof(s_cur.phones[0]));
    }

    memset(&s_cur.phones[0], 0, sizeof(s_cur.phones[0]));
    memcpy(s_cur.phones[0].mac, mac, 6U);
    copy_name(s_cur.phones[0].name, sizeof(s_cur.phones[0].name), name);
    settings_mark_dirty();
    settings_unlock();
}

void settings_phone_remove(uint8_t idx)
{
    settings_lock();
    if (idx >= s_phone_count)
    {
        settings_unlock();
        return;
    }
    if ((uint8_t)(idx + 1U) < s_phone_count)
    {
        memmove(&s_cur.phones[idx], &s_cur.phones[idx + 1U],
                (size_t)(s_phone_count - idx - 1U) * sizeof(s_cur.phones[0]));
    }
    --s_phone_count;
    memset(&s_cur.phones[s_phone_count], 0, sizeof(s_cur.phones[0]));
    settings_mark_dirty();
    settings_unlock();
}

void settings_debug_dump(void)
{
    ESP_LOGI(TAG, "dirty=%d saved=%u phones=%u ready=%d",
             (int)s_dirty, (unsigned)s_saved_count,
             (unsigned)s_phone_count, (int)s_ready);
}
