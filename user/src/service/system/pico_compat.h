/**
 * @file pico_compat.h
 * @brief 参考工程 引擎移植用的最小 Pico 兼容层
 *
 * 仅保留参考工程移植时需要的兼容接口：
 *   - pico/util/queue.h      -> 历史兼容实现（新代码不要使用；音频 slot/包
 *                               队列已分别改为固定状态机和无锁环形队列）
 *   - hardware/sync.h        -> portMUX 临界区
 *   - pico/time.h            -> esp_timer_get_time()
 *   - hardware/watchdog.h    -> RAM 里的 scratch 数组（hang 取证占位）
 *   - pico/multicore.h       -> 空实现（任务创建直接使用 FreeRTOS 的
 *                              xTaskCreatePinnedToCore）
 *   - pico/flash.h           -> 空实现（S31 用 NVS）
 *
 * 这是过渡层：后续模块应直接使用 FreeRTOS/ESP-IDF API，不再扩散 Pico 名字。
 */

#ifndef __USBPODS_PICO_COMPAT_H__
#define __USBPODS_PICO_COMPAT_H__

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

#ifdef __cplusplus
extern "C"
{
#endif

/* ---- time ---- */
typedef uint64_t absolute_time_t;

static inline absolute_time_t get_absolute_time(void)
{
    return (absolute_time_t)esp_timer_get_time();
}

static inline uint32_t to_ms_since_boot(absolute_time_t t)
{
    return (uint32_t)(t / 1000ULL);
}

static inline uint64_t time_us_64(void)
{
    return (uint64_t)esp_timer_get_time();
}

/* ---- watchdog scratch 占位（不再写硬件寄存器） ---- */
typedef struct
{
    volatile uint32_t scratch[8];
} watchdog_hw_t;

extern watchdog_hw_t *watchdog_hw;

/* ---- 临界区 ---- */
uint32_t usbpods_save_and_disable_interrupts(void);
void     usbpods_restore_interrupts(uint32_t state);

#define save_and_disable_interrupts() usbpods_save_and_disable_interrupts()
#define restore_interrupts(state)     usbpods_restore_interrupts(state)

typedef struct
{
    portMUX_TYPE mux;
} critical_section_t;

void critical_section_init(critical_section_t *cs);
void critical_section_enter_blocking(critical_section_t *cs);
void critical_section_exit(critical_section_t *cs);

/* ---- queue（Pico pico/util/queue.h 的最小等价物） ---- */
typedef struct
{
    uint8_t          *data;
    uint32_t          element_size;
    uint32_t          capacity;
    volatile uint32_t head;
    volatile uint32_t tail;
    portMUX_TYPE      mux;
} queue_t;

void     queue_init(queue_t *queue, uint32_t element_size, uint32_t element_count);
void     queue_deinit(queue_t *queue);
bool     queue_try_add(queue_t *queue, const void *data);
bool     queue_add_blocking(queue_t *queue, const void *data);
bool     queue_try_remove(queue_t *queue, void *data);
bool     queue_remove_blocking(queue_t *queue, void *data);
uint32_t queue_get_level(queue_t *queue);

/* ---- multicore / flash 空实现 ---- */
static inline void multicore_launch_core1(void (*entry)(void))
{
    (void)entry;
}

static inline void flash_safe_execute_core_init(void)
{
}

#ifdef __cplusplus
}
#endif

#endif /* __USBPODS_PICO_COMPAT_H__ */
