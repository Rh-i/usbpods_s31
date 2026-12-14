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
#include "tusb.h"

#include "esp_heap_caps.h"
#include "esp_log.h"

static const char *TAG = "usb_serial";

#define TXR_SZ 4096U   /* 2 的幂 */

/* These rings are task-context only (never touched by an ISR or DMA), so
   they live in PSRAM to keep 5 KiB of internal SRAM for audio.  The
   fallback keeps the console working on boards without PSRAM. */
static uint8_t          *s_txr;
static volatile uint32_t s_txr_w;
static volatile uint32_t s_txr_r;
static volatile uint32_t s_tx_dropped;
static portMUX_TYPE      s_txr_mux = portMUX_INITIALIZER_UNLOCKED;

/* CDC RX 只由 USB 任务从 TinyUSB 取出，放进这个环；控制台任务从环里读，
   避免两个任务同时碰 TinyUSB 的 CDC FIFO。 */
#define RXR_SZ 1024U
static uint8_t          *s_rxr;
static volatile uint32_t s_rxr_w;
static volatile uint32_t s_rxr_r;
static portMUX_TYPE      s_rxr_mux = portMUX_INITIALIZER_UNLOCKED;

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
    if (s_txr == NULL || s_rxr == NULL)
    {
        ESP_LOGE(TAG, "CDC ring allocation failed");
    }
}

void usb_serial_write(const char *data, size_t len)
{
    if (data == NULL || len == 0U || s_txr == NULL)
    {
        return;
    }

    portENTER_CRITICAL(&s_txr_mux);
    for (size_t i = 0; i < len; ++i)
    {
        const uint32_t next = (s_txr_w + 1U) & (TXR_SZ - 1U);
        if (next == s_txr_r)
        {
            s_tx_dropped += (uint32_t)(len - i);
            break;
        }
        s_txr[s_txr_w] = (uint8_t)data[i];
        s_txr_w = next;
    }
    portEXIT_CRITICAL(&s_txr_mux);
}

void usb_serial_task(void)
{
    if (!tud_cdc_connected())
    {
        /* 没有终端：保持环形缓冲新鲜，避免旧日志在下次打开时涌出 */
        if (s_txr != NULL)
        {
            portENTER_CRITICAL(&s_txr_mux);
            s_txr_r = s_txr_w;
            portEXIT_CRITICAL(&s_txr_mux);
        }
        return;
    }

    /* RX：把 TinyUSB FIFO 搬进 RX 环（只在 USB 任务上下文执行） */
    while (s_rxr != NULL && tud_cdc_available() > 0U)
    {
        uint8_t  buf[64];
        uint32_t n = tud_cdc_read(buf, sizeof(buf));
        if (n == 0U)
        {
            break;
        }

        portENTER_CRITICAL(&s_rxr_mux);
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
        portEXIT_CRITICAL(&s_rxr_mux);
    }

    bool wrote = false;
    while (s_txr != NULL && s_txr_r != s_txr_w)
    {
        const uint32_t room = tud_cdc_write_available();
        if (room == 0U)
        {
            break;
        }

        const uint32_t r     = s_txr_r;
        uint32_t       chunk = (s_txr_w >= r) ? (s_txr_w - r) : (TXR_SZ - r);
        if (chunk > room)
        {
            chunk = room;
        }

        const uint32_t n = tud_cdc_write(&s_txr[r], chunk);
        s_txr_r = (r + n) & (TXR_SZ - 1U);
        wrote   = wrote || (n > 0U);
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
    if (buf == NULL || len == 0U || s_rxr == NULL)
    {
        return 0U;
    }

    size_t n = 0U;
    portENTER_CRITICAL(&s_rxr_mux);
    while (n < len && s_rxr_r != s_rxr_w)
    {
        buf[n++] = (char)s_rxr[s_rxr_r];
        s_rxr_r = (s_rxr_r + 1U) & (RXR_SZ - 1U);
    }
    portEXIT_CRITICAL(&s_rxr_mux);
    return n;
}

bool usb_serial_available(void)
{
    bool has_data = false;
    if (s_rxr != NULL)
    {
        portENTER_CRITICAL(&s_rxr_mux);
        has_data = (s_rxr_r != s_rxr_w);
        portEXIT_CRITICAL(&s_rxr_mux);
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
