/**
 * @file pico_compat.c
 * @brief Pico 兼容层的 ESP-IDF 实现
 */

#include "pico_compat.h"

#include <string.h>

#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static watchdog_hw_t s_watchdog;
watchdog_hw_t        *watchdog_hw = &s_watchdog;

static portMUX_TYPE s_irq_mux = portMUX_INITIALIZER_UNLOCKED;

uint32_t usbpods_save_and_disable_interrupts(void)
{
    portENTER_CRITICAL(&s_irq_mux);
    return 0U;
}

void usbpods_restore_interrupts(uint32_t state)
{
    (void)state;
    portEXIT_CRITICAL(&s_irq_mux);
}

void critical_section_init(critical_section_t *cs)
{
    cs->mux = (portMUX_TYPE)portMUX_INITIALIZER_UNLOCKED;
}

void critical_section_enter_blocking(critical_section_t *cs)
{
    portENTER_CRITICAL(&cs->mux);
}

void critical_section_exit(critical_section_t *cs)
{
    portEXIT_CRITICAL(&cs->mux);
}

void queue_init(queue_t *queue, uint32_t element_size, uint32_t element_count)
{
    memset(queue, 0, sizeof(*queue));
    queue->mux = (portMUX_TYPE)portMUX_INITIALIZER_UNLOCKED;

    if (element_size == 0U || element_count == 0U)
    {
        return;
    }

    /* 多留一个元素，区分 full/empty */
    const size_t bytes = (size_t)element_size * (size_t)(element_count + 1U);
    queue->data = (uint8_t *)heap_caps_malloc(bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (queue->data == NULL)
    {
        return;
    }

    queue->element_size = element_size;
    queue->capacity     = element_count + 1U;
}

void queue_deinit(queue_t *queue)
{
    if (queue == NULL)
    {
        return;
    }
    if (queue->data != NULL)
    {
        heap_caps_free(queue->data);
    }
    memset(queue, 0, sizeof(*queue));
    queue->mux = (portMUX_TYPE)portMUX_INITIALIZER_UNLOCKED;
}

bool queue_try_add(queue_t *queue, const void *data)
{
    if (queue->data == NULL || queue->capacity == 0U)
    {
        return false;
    }

    bool added = false;
    portENTER_CRITICAL(&queue->mux);
    const uint32_t next = (queue->tail + 1U) % queue->capacity;
    if (next != queue->head)
    {
        memcpy(queue->data + (size_t)queue->tail * queue->element_size, data, queue->element_size);
        queue->tail = next;
        added       = true;
    }
    portEXIT_CRITICAL(&queue->mux);
    return added;
}

bool queue_add_blocking(queue_t *queue, const void *data)
{
    while (!queue_try_add(queue, data))
    {
        vTaskDelay(1);
    }
    return true;
}

bool queue_try_remove(queue_t *queue, void *data)
{
    if (queue->data == NULL || queue->capacity == 0U)
    {
        return false;
    }

    bool removed = false;
    portENTER_CRITICAL(&queue->mux);
    if (queue->head != queue->tail)
    {
        memcpy(data, queue->data + (size_t)queue->head * queue->element_size, queue->element_size);
        queue->head = (queue->head + 1U) % queue->capacity;
        removed     = true;
    }
    portEXIT_CRITICAL(&queue->mux);
    return removed;
}

bool queue_remove_blocking(queue_t *queue, void *data)
{
    while (!queue_try_remove(queue, data))
    {
        vTaskDelay(1);
    }
    return true;
}

uint32_t queue_get_level(queue_t *queue)
{
    if (queue->data == NULL || queue->capacity == 0U)
    {
        return 0U;
    }

    uint32_t level;
    portENTER_CRITICAL(&queue->mux);
    level = (queue->tail + queue->capacity - queue->head) % queue->capacity;
    portEXIT_CRITICAL(&queue->mux);
    return level;
}
