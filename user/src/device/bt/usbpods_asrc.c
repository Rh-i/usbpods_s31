/**
 * @file usbpods_asrc.c
 * @brief 使用 ESP-IDF esp_asrc 硬件 ASRC 做 16-bit 立体声 PCM 重采样。
 *
 * USB 回调运行在中断/短上下文，不能直接调用会阻塞等待 DMA 的
 * esp_asrc_process()；这里用一个小型内部 SPSC 环把输入交给专用任务，再由任务
 * 调用硬件 ASRC 并把输出推进 PCM slot 池。硬件只支持 8/16/24/32/44.1/48k、
 * 16-bit、单/双声道；不支持的主机采样率（88.2/96k）由调用方保留软件回退。
 *
 * 环采用单生产者（USB ISR）/单消费者（asrc 任务）模型：索引只在短暂的
 * 自旋锁内更新，PCM 数据拷贝在锁外进行；flush/改率通过 generation 使在途
 * 的批量拷贝失效，避免在 ISR 临界区里做上千字节 memcpy。
 */

#include "usbpods_asrc.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "soc/soc_caps.h"

#include "esp_asrc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "btstack_avdtp_source.h"

static const char *TAG = "asrc";

#define ASRC_RING_FRAMES   1024U   /* 立体声帧，约 21–23 ms 缓冲 */
#define ASRC_CHUNK_FRAMES  240U    /* 每次硬件处理 5 ms@48k / 5.4 ms@44.1k */
#define ASRC_RING_MASK     (ASRC_RING_FRAMES - 1U)
#define ASRC_TASK_STACK    3072U
#define ASRC_TASK_PRIO     8U
#define ASRC_TASK_CORE     1
#define ASRC_PROCESS_TIMEOUT_MS 50

static TaskHandle_t  s_task;
static int16_t      *s_ring;
static portMUX_TYPE  s_mux = portMUX_INITIALIZER_UNLOCKED;
/* 串行化 ASRC 任务的“有效性校验+输出入槽”与任务上下文 flush/改率：
   任务持 s_publish_mux -> s_mux/s_slot_mux；flush 只按 publish -> mux 取锁。 */
static portMUX_TYPE  s_publish_mux = portMUX_INITIALIZER_UNLOCKED;

/* SPSC 环索引（单位：立体声帧，单调递增，取模用 mask）。只在 s_mux 内更新；
   PCM 拷贝在锁外，利用 head/tail 之间的空闲区不会与另一侧重叠。 */
static uint32_t      s_ring_head;
static uint32_t      s_ring_tail;
static uint32_t      s_want_in_rate;
static uint32_t      s_want_out_rate;
static uint32_t      s_gen;
static bool          s_need_open;
static _Atomic bool  s_ready;
static _Atomic bool  s_faulted;
static SemaphoreHandle_t s_out_mux;
static TickType_t    s_fault_retry_tick;
static uint32_t      s_dropped_frames;
static uint32_t      s_in_frames;
static uint32_t      s_out_frames;
static uint32_t      s_errors;

/* 只由 asrc 任务访问的句柄/缓冲 */
static esp_asrc_handle_t s_handle;
static uint8_t          *s_in_buf;
static uint8_t          *s_out_buf;
static uint32_t          s_out_cap_frames;
static uint32_t          s_open_in_rate;
static uint32_t          s_open_out_rate;

static bool asrc_hw_rate_supported(uint32_t in_rate, uint32_t out_rate)
{
#if SOC_ASRC_SUPPORTED
    if (in_rate == 0U || out_rate == 0U || in_rate == out_rate) {
        return false;
    }
    switch (in_rate) {
        case 8000U:
        case 16000U:
        case 24000U:
        case 32000U:
        case 44100U:
        case 48000U:
            break;
        default:
            return false;
    }
    switch (out_rate) {
        case 44100U:
        case 48000U:
            break;
        default:
            return false;
    }
    return true;
#else
    (void)in_rate;
    (void)out_rate;
    return false;
#endif
}

bool usbpods_asrc_supported(uint32_t in_rate, uint32_t out_rate)
{
    return atomic_load(&s_ready) && !atomic_load(&s_faulted) &&
           asrc_hw_rate_supported(in_rate, out_rate);
}

static void asrc_close_handle(void)
{
    if (s_handle != NULL) {
        esp_asrc_close(s_handle);
        s_handle = NULL;
    }
    if (s_in_buf != NULL) {
        free(s_in_buf);
        s_in_buf = NULL;
    }
    if (s_out_buf != NULL) {
        free(s_out_buf);
        s_out_buf = NULL;
    }
    s_out_cap_frames = 0U;
    s_open_in_rate = 0U;
    s_open_out_rate = 0U;
}

static bool asrc_open_handle(uint32_t in_rate, uint32_t out_rate)
{
    asrc_close_handle();
#if SOC_ASRC_SUPPORTED
    if (!asrc_hw_rate_supported(in_rate, out_rate)) {
        return false;
    }
    esp_asrc_cfg_t cfg = {
        .src_info = {
            .sample_rate = in_rate,
            .channel = 2,
            .bits_per_sample = 16,
        },
        .dest_info = {
            .sample_rate = out_rate,
            .channel = 2,
            .bits_per_sample = 16,
        },
        .weight = NULL,
        .weight_len = 0,
        .perf_type = ESP_ASRC_PERF_TYPE_HW_ONLY,
        .complexity = 1,
        .timeout_ms = ASRC_PROCESS_TIMEOUT_MS,
    };
    esp_asrc_handle_t h = NULL;
    esp_asrc_err_t er = esp_asrc_open(&cfg, &h);
    if (er != ESP_ASRC_ERR_OK || h == NULL) {
        ESP_LOGE(TAG, "hw open %lu->%lu failed: %d",
                 (unsigned long)in_rate, (unsigned long)out_rate, (int)er);
        return false;
    }

    uint16_t in_sb = 0U, out_sb = 0U;
    (void)esp_asrc_get_bytes_per_sample(h, &in_sb, &out_sb);
    uint32_t out_est = 0U;
    er = esp_asrc_get_out_sample_num(h, ASRC_CHUNK_FRAMES, &out_est);
    if (er != ESP_ASRC_ERR_OK || in_sb != 4U || out_sb != 4U || out_est == 0U) {
        ESP_LOGE(TAG, "hw config invalid: sb=%u/%u out_est=%lu err=%d",
                 (unsigned)in_sb, (unsigned)out_sb,
                 (unsigned long)out_est, (int)er);
        esp_asrc_close(h);
        return false;
    }

    esp_asrc_buffer_alignment_t align = {0};
    esp_asrc_get_buffer_alignment(&align);
    uint32_t alloc_in = 0U, alloc_out = 0U;
    const uint32_t in_bytes = ASRC_CHUNK_FRAMES * in_sb;
    const uint32_t out_cap = out_est + 32U;
    uint8_t *inb = (uint8_t *)esp_asrc_align_alloc(in_bytes, align.inbuf_addr_align,
                                                    align.inbuf_size_align, &alloc_in);
    uint8_t *outb = (uint8_t *)esp_asrc_align_alloc(out_cap * out_sb, align.outbuf_addr_align,
                                                     align.outbuf_size_align, &alloc_out);
    if (inb == NULL || outb == NULL || alloc_in < in_bytes ||
        alloc_out < out_cap * out_sb) {
        ESP_LOGE(TAG, "buffer alloc failed: in=%p/%lu out=%p/%lu",
                 (void *)inb, (unsigned long)alloc_in,
                 (void *)outb, (unsigned long)alloc_out);
        free(inb);
        free(outb);
        esp_asrc_close(h);
        return false;
    }

    s_handle = h;
    s_in_buf = inb;
    s_out_buf = outb;
    s_out_cap_frames = alloc_out / out_sb;
    s_open_in_rate = in_rate;
    s_open_out_rate = out_rate;
    ESP_LOGI(TAG, "hw open %lu->%lu Hz (chunk=%u, out_cap=%lu)",
             (unsigned long)in_rate, (unsigned long)out_rate,
             (unsigned)ASRC_CHUNK_FRAMES, (unsigned long)s_out_cap_frames);
    return true;
#else
    (void)in_rate;
    (void)out_rate;
    return false;
#endif
}

static void asrc_wake_task(bool from_isr)
{
    TaskHandle_t t = s_task;
    if (t == NULL) {
        return;
    }
    if (from_isr || xPortInIsrContext()) {
        BaseType_t woken = pdFALSE;
        vTaskNotifyGiveFromISR(t, &woken);
        if (woken == pdTRUE) {
            portYIELD_FROM_ISR(woken);
        }
    } else {
        xTaskNotifyGive(t);
    }
}

static void asrc_task(void *arg)
{
    (void)arg;
    for (;;) {
        (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20));
        for (;;) {
            bool need_open;
            uint32_t in_rate, out_rate, gen;

            portENTER_CRITICAL_SAFE(&s_mux);
            if (atomic_load(&s_faulted) && !s_need_open && s_want_in_rate != 0U &&
                (int32_t)(xTaskGetTickCount() - s_fault_retry_tick) >= 0) {
                s_need_open = true;
                atomic_store(&s_faulted, false);
            }
            need_open = s_need_open;
            in_rate = s_want_in_rate;
            out_rate = s_want_out_rate;
            gen = s_gen;
            portEXIT_CRITICAL_SAFE(&s_mux);

            if (need_open) {
                if (asrc_open_handle(in_rate, out_rate)) {
                    portENTER_CRITICAL_SAFE(&s_mux);
                    if (s_need_open && s_gen == gen &&
                        s_want_in_rate == in_rate && s_want_out_rate == out_rate) {
                        s_need_open = false;
                        atomic_store(&s_faulted, false);
                    } else if (s_need_open) {
                        /* 打开期间格式又变了：丢弃这次句柄，按新格式重开。 */
                        portEXIT_CRITICAL_SAFE(&s_mux);
                        asrc_close_handle();
                        continue;
                    }
                    portEXIT_CRITICAL_SAFE(&s_mux);
                    continue;
                }
                portENTER_CRITICAL_SAFE(&s_mux);
                if (s_gen == gen) {
                    /* 保留期望采样率，2 秒后由任务重试打开；期间调用方
                       看到 supported()==false，回退到软件线性重采样。 */
                    s_need_open = false;
                    s_ring_tail = s_ring_head;
                    ++s_errors;
                    atomic_store(&s_faulted, true);
                    s_fault_retry_tick = xTaskGetTickCount() + pdMS_TO_TICKS(2000);
                }
                portEXIT_CRITICAL_SAFE(&s_mux);
                ESP_LOGE(TAG, "hw open failed; using software fallback for now");
                break;
            }

            if (s_handle == NULL) {
                break;
            }

            uint32_t tail = 0U;
            bool have_chunk = false;
            portENTER_CRITICAL_SAFE(&s_mux);
            if (!s_need_open && s_gen == gen &&
                (uint32_t)(s_ring_head - s_ring_tail) >= ASRC_CHUNK_FRAMES) {
                tail = s_ring_tail;
                have_chunk = true;
            }
            portEXIT_CRITICAL_SAFE(&s_mux);
            if (!have_chunk) {
                break;
            }

            /* 锁外把队首 chunk 拷贝到任务私有输入缓冲；tail 尚未推进，
               producer 不会覆盖这段 ring 区域。 */
            const uint32_t pos = tail & ASRC_RING_MASK;
            const uint32_t first = (ASRC_RING_FRAMES - pos < ASRC_CHUNK_FRAMES)
                                       ? (ASRC_RING_FRAMES - pos)
                                       : ASRC_CHUNK_FRAMES;
            memcpy(s_in_buf, &s_ring[(size_t)pos * 2U], (size_t)first * 4U);
            if (first < ASRC_CHUNK_FRAMES) {
                memcpy(s_in_buf + (size_t)first * 4U, &s_ring[0],
                       (size_t)(ASRC_CHUNK_FRAMES - first) * 4U);
            }

            bool chunk_valid = false;
            portENTER_CRITICAL_SAFE(&s_mux);
            if (s_gen == gen) {
                s_ring_tail = tail + ASRC_CHUNK_FRAMES;
                s_in_frames += ASRC_CHUNK_FRAMES;
                chunk_valid = true;
            }
            portEXIT_CRITICAL_SAFE(&s_mux);
            if (!chunk_valid) {
                /* flush / 改率使在途 chunk 失效，重新读控制状态。 */
                continue;
            }

            uint32_t out_frames = s_out_cap_frames;
            esp_asrc_err_t er = esp_asrc_process(s_handle, s_in_buf, ASRC_CHUNK_FRAMES,
                                                 s_out_buf, &out_frames);
            if (er != ESP_ASRC_ERR_OK) {
                portENTER_CRITICAL_SAFE(&s_mux);
                ++s_errors;
                /* 处理失败与打开失败一致：置 faulted 让 supported() 返回
                   false，调用方立即回退软件重采样；2 s 后再尝试重开硬件，
                   避免在 USB 仍高速来包时紧循环重开/失败刷日志。 */
                s_need_open = false;
                s_ring_tail = s_ring_head;
                ++s_gen;
                atomic_store(&s_faulted, true);
                s_fault_retry_tick = xTaskGetTickCount() + pdMS_TO_TICKS(2000);
                portEXIT_CRITICAL_SAFE(&s_mux);
                ESP_LOGE(TAG, "process %lu->%lu failed: %d; software fallback, retry in 2 s",
                         (unsigned long)s_open_in_rate, (unsigned long)s_open_out_rate, (int)er);
                asrc_close_handle();
                break;
            }

            /* 与 flush/改率串行：s_publish_mux 把“gen 校验 + 入槽”包成
               原子段；flush/改率也要先取 s_publish_mux 才能改 gen。 */
            audio_slot_push_result_t push_res;
            bool pushed = false;
            if (s_out_mux != NULL) {
                xSemaphoreTake(s_out_mux, portMAX_DELAY);
            }
            portENTER_CRITICAL_SAFE(&s_publish_mux);
            bool valid;
            portENTER_CRITICAL_SAFE(&s_mux);
            valid = (!s_need_open && s_gen == gen);
            portEXIT_CRITICAL_SAFE(&s_mux);
            if (valid && out_frames > 0U) {
                audio_slot_push_samples_begin((const int16_t *)s_out_buf,
                        (uint16_t)((out_frames > 0xFFFFU) ? 0xFFFFU : out_frames),
                        &push_res);
                portENTER_CRITICAL_SAFE(&s_mux);
                s_out_frames += out_frames;
                portEXIT_CRITICAL_SAFE(&s_mux);
                pushed = true;
            }
            portEXIT_CRITICAL_SAFE(&s_publish_mux);
            if (pushed) {
                audio_slot_push_samples_finish(&push_res);
            }
            if (s_out_mux != NULL) {
                xSemaphoreGive(s_out_mux);
            }
        }
    }
}

bool usbpods_asrc_init(void)
{
    if (atomic_load(&s_ready)) {
        return true;
    }
    if (!SOC_ASRC_SUPPORTED) {
        return false;
    }
    if (s_ring == NULL) {
        s_ring = (int16_t *)heap_caps_malloc((size_t)ASRC_RING_FRAMES * 2U * sizeof(int16_t),
                                             MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (s_ring == NULL) {
            ESP_LOGE(TAG, "ring alloc failed");
            return false;
        }
        memset(s_ring, 0, (size_t)ASRC_RING_FRAMES * 2U * sizeof(int16_t));
    }
    if (s_out_mux == NULL) {
        s_out_mux = xSemaphoreCreateMutex();
        if (s_out_mux == NULL) {
            ESP_LOGE(TAG, "mutex create failed");
            return false;
        }
    }
    if (s_task == NULL) {
        const BaseType_t ok = xTaskCreatePinnedToCore(asrc_task, "asrc", ASRC_TASK_STACK,
                                                       NULL, ASRC_TASK_PRIO, &s_task,
                                                       ASRC_TASK_CORE);
        if (ok != pdPASS) {
            ESP_LOGE(TAG, "task create failed");
            heap_caps_free(s_ring);
            s_ring = NULL;
            s_task = NULL;
            return false;
        }
    }
    atomic_store(&s_ready, true);
    return true;
}

void usbpods_asrc_push_s16(const int16_t *pcm, size_t frames,
                           uint32_t in_rate, uint32_t out_rate)
{
    if (!atomic_load(&s_ready) || s_ring == NULL || pcm == NULL || frames == 0U) {
        return;
    }
    const size_t clamped = (frames > 0xFFFFU) ? 0xFFFFU : frames;
    const uint32_t nframes = (uint32_t)clamped;
    bool notify = false;
    bool rate_changed = false;
    uint32_t gen_before, head, tail, free_frames, to_write, drop;

    portENTER_CRITICAL_SAFE(&s_mux);
    if (s_want_in_rate != in_rate || s_want_out_rate != out_rate) {
        s_want_in_rate = in_rate;
        s_want_out_rate = out_rate;
        s_ring_tail = s_ring_head;   /* 丢弃旧格式尚未消费的帧 */
        s_need_open = true;
        ++s_gen;
        rate_changed = true;
    }
    gen_before = s_gen;
    head = s_ring_head;
    tail = s_ring_tail;
    const uint32_t used = head - tail;
    free_frames = (used < ASRC_RING_FRAMES) ? (ASRC_RING_FRAMES - used) : 0U;
    /* 环满时丢弃新到的帧（SPSC 下 producer 不推进 consumer 的 tail）。 */
    to_write = (nframes < free_frames) ? nframes : free_frames;
    drop = nframes - to_write;
    if (drop > 0U) {
        s_dropped_frames += drop;
    }
    if (rate_changed || s_need_open) {
        notify = true;
    }
    portEXIT_CRITICAL_SAFE(&s_mux);

    /* 锁外写入 ring：位置由 head 决定，tail 未推进前 consumer 不会读取；
       flush/改率通过 gen 校验使这次写入作废。 */
    if (to_write > 0U) {
        const uint32_t pos = head & ASRC_RING_MASK;
        const uint32_t first = (ASRC_RING_FRAMES - pos < to_write)
                                   ? (ASRC_RING_FRAMES - pos)
                                   : to_write;
        memcpy(&s_ring[(size_t)pos * 2U], pcm, (size_t)first * 4U);
        if (first < to_write) {
            memcpy(&s_ring[0], pcm + (size_t)first * 2U,
                   (size_t)(to_write - first) * 4U);
        }
    }

    bool published = false;
    portENTER_CRITICAL_SAFE(&s_mux);
    if (s_gen == gen_before) {
        s_ring_head = head + to_write;
        published = true;
        if ((uint32_t)(s_ring_head - s_ring_tail) >= ASRC_CHUNK_FRAMES || s_need_open) {
            notify = true;
        }
    } else if (to_write > 0U) {
        /* 拷贝期间被 flush/改率打断：本次数据未发布，计入丢帧。 */
        s_dropped_frames += to_write;
    }
    portEXIT_CRITICAL_SAFE(&s_mux);
    (void)published;

    if (notify) {
        asrc_wake_task(xPortInIsrContext());
    }
}

void usbpods_asrc_flush(void)
{
    if (!atomic_load(&s_ready) || s_ring == NULL) {
        return;
    }
    const bool in_isr = xPortInIsrContext();
    if (!in_isr && s_out_mux != NULL) {
        xSemaphoreTake(s_out_mux, portMAX_DELAY);
    }
    portENTER_CRITICAL_SAFE(&s_publish_mux);
    portENTER_CRITICAL_SAFE(&s_mux);
    s_ring_tail = s_ring_head;
    ++s_gen;
    portEXIT_CRITICAL_SAFE(&s_mux);
    portEXIT_CRITICAL_SAFE(&s_publish_mux);
    if (!in_isr && s_out_mux != NULL) {
        xSemaphoreGive(s_out_mux);
    }
}

void usbpods_asrc_get_stats(uint32_t *in_frames, uint32_t *out_frames,
                            uint32_t *dropped_frames, uint32_t *errors)
{
    portENTER_CRITICAL_SAFE(&s_mux);
    const uint32_t in = s_in_frames;
    const uint32_t out = s_out_frames;
    const uint32_t drops = s_dropped_frames;
    const uint32_t errs = s_errors;
    portEXIT_CRITICAL_SAFE(&s_mux);
    if (in_frames != NULL) *in_frames = in;
    if (out_frames != NULL) *out_frames = out;
    if (dropped_frames != NULL) *dropped_frames = drops;
    if (errors != NULL) *errors = errs;
}
