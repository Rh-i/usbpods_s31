/**
 * @file usb_serial.c
 * @brief CDC ACM 串口环形缓冲 — 从 参考工程 usb_serial.c 移植
 *
 * 只保留“非阻塞环形缓冲 + drop-on-full”的核心：任何任务都可以调用
 * usb_serial_write()，真正的 tud_cdc_write() 只在 USB 任务里执行。
 * 去掉了 Pico stdio 驱动、UART 镜像和 1200 bps BOOTSEL。
 */

#include "usb_serial.h"

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "tusb.h"

#include "esp_heap_caps.h"
#include "esp_log.h"

static const char *TAG = "usb_serial";

#define TXR_SZ 4096U   /* 2 的幂 */

/* 这两个环只被任务访问（绝不在 ISR/DMA 中触碰），优先放 PSRAM 以节省
   内部 SRAM；无 PSRAM 板回退内部 RAM。用 FreeRTOS mutex 而不是自旋锁，
   避免关中断期间访问 PSRAM 拉长音频/USB 中断延迟。 */
static uint8_t          *s_txr;
static uint32_t          s_txr_w;
static uint32_t          s_txr_r;
static uint32_t          s_tx_dropped;
static SemaphoreHandle_t s_txr_lock;

/* CDC RX 只由 USB 任务从 TinyUSB 取出，放进这个环；控制台任务从环里读，
   避免两个任务同时碰 TinyUSB 的 CDC FIFO。 */
#define RXR_SZ 1024U
static uint8_t          *s_rxr;
static uint32_t          s_rxr_w;
static uint32_t          s_rxr_r;
static SemaphoreHandle_t s_rxr_lock;

void usb_serial_init(void)
{
    if (s_txr == NULL)
    {
        s_txr = (uint8_t *)heap_caps_malloc(
            TXR_SZ, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_txr == NULL)
        {
            s_txr = (uint8_t *)heap_caps_malloc(
                TXR_SZ, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        }
    }
    if (s_rxr == NULL)
    {
        s_rxr = (uint8_t *)heap_caps_malloc(
            RXR_SZ, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_rxr == NULL)
        {
            s_rxr = (uint8_t *)heap_caps_malloc(
                RXR_SZ, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        }
    }
    if (s_txr_lock == NULL)
    {
        s_txr_lock = xSemaphoreCreateMutex();
    }
    if (s_rxr_lock == NULL)
    {
        s_rxr_lock = xSemaphoreCreateMutex();
    }
    if (s_txr == NULL || s_rxr == NULL || s_txr_lock == NULL || s_rxr_lock == NULL)
    {
        ESP_LOGE(TAG, "CDC ring allocation/mutex failed");
    }
}

void usb_serial_write(const char *data, size_t len)
{
    if (data == NULL || len == 0U || s_txr == NULL || s_txr_lock == NULL)
    {
        return;
    }

    xSemaphoreTake(s_txr_lock, portMAX_DELAY);
    const uint32_t w = s_txr_w;
    const uint32_t r = s_txr_r;
    const uint32_t free_bytes = (r - w - 1U) & (TXR_SZ - 1U);
    const size_t n = (len <= free_bytes) ? len : (size_t)free_bytes;
    if (n > 0U)
    {
        const size_t first = (n <= (TXR_SZ - w)) ? n : (size_t)(TXR_SZ - w);
        memcpy(&s_txr[w], data, first);
        if (n > first)
        {
            memcpy(&s_txr[0], data + first, n - first);
        }
        s_txr_w = (w + (uint32_t)n) & (TXR_SZ - 1U);
    }
    if (n < len)
    {
        s_tx_dropped += (uint32_t)(len - n);
    }
    xSemaphoreGive(s_txr_lock);
}

void usb_serial_task(void)
{
    if (!tud_cdc_connected())
    {
        /* 没有终端：保持环形缓冲新鲜，避免旧日志在下次打开时涌出 */
        if (s_txr != NULL && s_txr_lock != NULL)
        {
            xSemaphoreTake(s_txr_lock, portMAX_DELAY);
            s_txr_r = s_txr_w;
            xSemaphoreGive(s_txr_lock);
        }
        return;
    }

    /* RX：把 TinyUSB FIFO 搬进 RX 环（只在 USB 任务上下文执行） */
    while (s_rxr != NULL && s_rxr_lock != NULL && tud_cdc_available() > 0U)
    {
        uint8_t  buf[64];
        uint32_t n = tud_cdc_read(buf, sizeof(buf));
        if (n == 0U)
        {
            break;
        }

        xSemaphoreTake(s_rxr_lock, portMAX_DELAY);
        for (uint32_t i = 0; i < n; ++i)
        {
            const uint32_t next = (s_rxr_w + 1U) & (RXR_SZ - 1U);
            if (next == s_rxr_r)
            {
                /* 环满：丢最旧 */
                s_rxr_r = (s_rxr_r + 1U) & (RXR_SZ - 1U);
            }
            s_rxr[s_rxr_w] = buf[i];
            s_rxr_w = next;
        }
        xSemaphoreGive(s_rxr_lock);
    }

    bool wrote = false;
    /* 在 mutex 内只把一小段拷贝到内部栈缓冲，TinyUSB 写入在锁外做；
       避免长时间持锁和消费端与 CPU1 写者竞争。 */
    uint8_t txbuf[128];
    while (s_txr != NULL && s_txr_lock != NULL)
    {
        const uint32_t room = tud_cdc_write_available();
        if (room == 0U)
        {
            break;
        }
        size_t chunk = 0U;
        xSemaphoreTake(s_txr_lock, portMAX_DELAY);
        const uint32_t r = s_txr_r;
        const uint32_t w = s_txr_w;
        if (r != w)
        {
            uint32_t avail = (w >= r) ? (w - r) : (TXR_SZ - r);
            if (avail > sizeof(txbuf)) avail = (uint32_t)sizeof(txbuf);
            if (avail > room) avail = room;
            for (uint32_t i = 0U; i < avail; ++i)
            {
                txbuf[i] = s_txr[(r + i) & (TXR_SZ - 1U)];
            }
            chunk = avail;
        }
        xSemaphoreGive(s_txr_lock);
        if (chunk == 0U)
        {
            break;
        }
        const uint32_t n = tud_cdc_write(txbuf, (uint32_t)chunk);
        if (n > 0U)
        {
            xSemaphoreTake(s_txr_lock, portMAX_DELAY);
            s_txr_r = (s_txr_r + n) & (TXR_SZ - 1U);
            xSemaphoreGive(s_txr_lock);
            wrote = true;
        }
        if (n < chunk)
        {
            break;
        }
    }

    if (wrote)
    {
        tud_cdc_write_flush();
    }
}

size_t usb_serial_read(char *buf, size_t len)
{
    if (buf == NULL || len == 0U || s_rxr == NULL || s_rxr_lock == NULL)
    {
        return 0U;
    }

    size_t n = 0U;
    xSemaphoreTake(s_rxr_lock, portMAX_DELAY);
    while (n < len && s_rxr_r != s_rxr_w)
    {
        buf[n++] = (char)s_rxr[s_rxr_r];
        s_rxr_r = (s_rxr_r + 1U) & (RXR_SZ - 1U);
    }
    xSemaphoreGive(s_rxr_lock);
    return n;
}

bool usb_serial_available(void)
{
    bool has_data = false;
    if (s_rxr != NULL && s_rxr_lock != NULL)
    {
        xSemaphoreTake(s_rxr_lock, portMAX_DELAY);
        has_data = (s_rxr_r != s_rxr_w);
        xSemaphoreGive(s_rxr_lock);
    }
    return has_data;
}

void usb_serial_echo(void)
{
    uint8_t buf[128];

    while (usb_serial_available())
    {
        const size_t n = usb_serial_read((char *)buf, sizeof(buf));
        if (n == 0U)
        {
            break;
        }
        usb_serial_write((const char *)buf, n);
    }
}

bool usb_serial_connected(void)
{
    return tud_cdc_connected();
}

uint32_t usb_serial_tx_dropped(void)
{
    return s_tx_dropped;
}

/* 主机打开/关闭串口时更新 DTR 状态，控制台可据此决定是否输出 */
void tud_cdc_line_state_cb(uint8_t itf, bool dtr, bool rts)
{
    (void)itf;
    (void)rts;
    ESP_LOGI(TAG, "CDC line state: DTR=%d", (int)dtr);
}
