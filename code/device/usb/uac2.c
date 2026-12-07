/**
 * @file uac2.c
 * @brief UAC2 播放类 + HID 消费类 — ESP32-S31 移植版
 *
 * 由 RP2350 的 uac.c 裁剪而来：保留 Clock Source、Feature Unit、
 * alt-setting、RX 回调和 HID 键；去掉 UAC1、WebHID、Pico 平台和
 * 蓝牙音量联动（V1 在 M3 之后接入）。
 *
 * 提供给 BT 层的弱钩子：
 *   usbpods_usb_pcm_rx(pcm, frames)  收到 PCM（int16 交错）
 *   usbpods_usb_stream_stop()        主机关闭 alt 1
 */

#include "uac2.h"

#include <string.h>

#include "tusb.h"
#include "usb_descriptors.h"

#include "esp_log.h"
#include "esp_private/usb_phy.h"

static const char *TAG = "uac2";

/* ------------------------------------------------------------------ */
/* 设备状态                                                           */
/* ------------------------------------------------------------------ */

static usb_phy_handle_t s_phy;
static volatile bool    s_streaming;
static volatile uint32_t s_rx_bytes;
static volatile uint32_t s_rx_packets;

static int32_t spk_buf[CFG_TUD_AUDIO_FUNC_1_EP_OUT_SZ_MAX / 4];

/* master + 2 声道 */
static int8_t  mute[CFG_TUD_AUDIO_FUNC_1_N_CHANNELS_RX + 1];
static int16_t volume[CFG_TUD_AUDIO_FUNC_1_N_CHANNELS_RX + 1];

uint32_t sample_rates[] = {44100, 48000, 96000, 192000};
uint32_t current_sample_rate = 96000;
static volatile uint8_t current_bits = 24U;
static volatile uint8_t current_bytes_per_sample = 3U;
#define N_SAMPLE_RATES TU_ARRAY_SIZE(sample_rates)

/* ------------------------------------------------------------------ */
/* 弱钩子：M3 之后由 BT/A2DP 层提供强定义                              */
/* ------------------------------------------------------------------ */

__attribute__((weak)) void usbpods_usb_pcm_rx(const int16_t *pcm, size_t frames)
{
    (void)pcm;
    (void)frames;
}

/* 96 kHz / 24 bit：每帧 6 字节（L 3 + R 3，little-endian）。 */
__attribute__((weak)) void usbpods_usb_pcm_rx_s24(const uint8_t *pcm, size_t frames)
{
    (void)pcm;
    (void)frames;
}

__attribute__((weak)) void usbpods_usb_stream_stop(void)
{
}

/* 主机改变 UAC2 rate/位深（SET_CUR 或 alt 切换）时通知 BT 层。 */
__attribute__((weak)) void usbpods_usb_format_changed(uint32_t rate, uint8_t bits)
{
    (void)rate;
    (void)bits;
}

/* ------------------------------------------------------------------ */
/* 初始化与设备回调                                                   */
/* ------------------------------------------------------------------ */

int usb_device_init(void)
{
    usb_phy_config_t phy_conf = {
        .controller = USB_PHY_CTRL_OTG,
        .otg_mode   = USB_OTG_MODE_DEVICE,
        .target     = USB_PHY_TARGET_INT,
        .otg_speed  = USB_PHY_SPEED_HIGH,
    };

    if (usb_new_phy(&phy_conf, &s_phy) != ESP_OK)
    {
        ESP_LOGE(TAG, "usb_new_phy failed");
        return -1;
    }

    if (!tusb_init())
    {
        ESP_LOGE(TAG, "tusb_init failed");
        return -1;
    }

    ESP_LOGI(TAG, "USB device stack up (HS, UAC2+CDC+HID)");
    return 0;
}

void tud_mount_cb(void)
{
    ESP_LOGI(TAG, "USB mounted");
}

void tud_umount_cb(void)
{
    s_streaming = false;
    ESP_LOGI(TAG, "USB unmounted");
}

void tud_suspend_cb(bool remote_wakeup_en)
{
    (void)remote_wakeup_en;
    s_streaming = false;
    ESP_LOGI(TAG, "USB suspended");
}

void tud_resume_cb(void)
{
    ESP_LOGI(TAG, "USB resumed");
}

bool usb_audio_is_streaming(void)
{
    return s_streaming;
}

void usb_audio_get_rx_stats(uint32_t *bytes, uint32_t *packets)
{
    if (bytes != NULL)
    {
        *bytes = s_rx_bytes;
    }
    if (packets != NULL)
    {
        *packets = s_rx_packets;
    }
}

void usb_audio_get_format(uint32_t *rate, uint8_t *bits, uint8_t *channels)
{
    if (rate != NULL)
    {
        *rate = current_sample_rate;
    }
    if (bits != NULL)
    {
        *bits = current_bits;
    }
    if (channels != NULL)
    {
        *channels = 2;
    }
}

/* ------------------------------------------------------------------ */
/* UAC2 Clock Source / Feature Unit                                   */
/* ------------------------------------------------------------------ */

static bool clock_get_request(uint8_t rhport, audio_control_request_t const *request)
{
    TU_ASSERT(request->bEntityID == UAC2_ENTITY_CLOCK);

    if (request->bControlSelector == AUDIO_CS_CTRL_SAM_FREQ)
    {
        if (request->bRequest == AUDIO_CS_REQ_CUR)
        {
            audio_control_cur_4_t curf = { (int32_t)tu_htole32(current_sample_rate) };
            return tud_audio_buffer_and_schedule_control_xfer(
                rhport, (tusb_control_request_t const *)request, &curf, sizeof(curf));
        }
        if (request->bRequest == AUDIO_CS_REQ_RANGE)
        {
            audio_control_range_4_n_t(N_SAMPLE_RATES) rangef;
            const bool fs = (tud_speed_get() == TUSB_SPEED_FULL);
            uint8_t count = 0U;
            for (uint8_t i = 0; i < N_SAMPLE_RATES; ++i)
            {
                /* FS 无法承载 192k/24（1152 B/ms > 1023 B/ms）。 */
                if (fs && sample_rates[i] == 192000U)
                {
                    continue;
                }
                rangef.subrange[count].bMin = (int32_t)sample_rates[i];
                rangef.subrange[count].bMax = (int32_t)sample_rates[i];
                rangef.subrange[count].bRes = 0;
                ++count;
            }
            rangef.wNumSubRanges = tu_htole16(count);
            const uint16_t len = (uint16_t)(2U + count * sizeof(rangef.subrange[0]));
            return tud_audio_buffer_and_schedule_control_xfer(
                rhport, (tusb_control_request_t const *)request, &rangef, len);
        }
    }
    else if (request->bControlSelector == AUDIO_CS_CTRL_CLK_VALID &&
             request->bRequest == AUDIO_CS_REQ_CUR)
    {
        audio_control_cur_1_t cur_valid = { .bCur = 1 };
        return tud_audio_buffer_and_schedule_control_xfer(
            rhport, (tusb_control_request_t const *)request, &cur_valid, sizeof(cur_valid));
    }

    ESP_LOGW(TAG, "clock get not handled: entity=%u sel=%u req=%u",
             request->bEntityID, request->bControlSelector, request->bRequest);
    return false;
}

static bool clock_set_request(uint8_t rhport, audio_control_request_t const *request, uint8_t const *buf)
{
    (void)rhport;

    TU_ASSERT(request->bEntityID == UAC2_ENTITY_CLOCK);
    TU_VERIFY(request->bRequest == AUDIO_CS_REQ_CUR);

    if (request->bControlSelector == AUDIO_CS_CTRL_SAM_FREQ)
    {
        TU_VERIFY(request->wLength == sizeof(audio_control_cur_4_t));
        const uint32_t requested = (uint32_t)((audio_control_cur_4_t const *)buf)->bCur;
        bool supported = false;
        for (uint8_t i = 0; i < N_SAMPLE_RATES; ++i)
        {
            if (requested == sample_rates[i])
            {
                supported = true;
                break;
            }
        }
        if (supported && tud_speed_get() == TUSB_SPEED_FULL && requested == 192000U)
        {
            supported = false;
        }
        if (!supported)
        {
            ESP_LOGW(TAG, "reject sample rate %u", (unsigned)requested);
            return false;
        }
        current_sample_rate = requested;
        usbpods_usb_format_changed(current_sample_rate, current_bits);
        return true;
    }

    return false;
}

static bool feature_unit_get_request(uint8_t rhport, audio_control_request_t const *request)
{
    TU_ASSERT(request->bEntityID == UAC2_ENTITY_SPK_FEATURE_UNIT);

    if (request->bControlSelector == AUDIO_FU_CTRL_MUTE && request->bRequest == AUDIO_CS_REQ_CUR)
    {
        audio_control_cur_1_t mute1 = { .bCur = mute[request->bChannelNumber] };
        return tud_audio_buffer_and_schedule_control_xfer(
            rhport, (tusb_control_request_t const *)request, &mute1, sizeof(mute1));
    }
    if (request->bControlSelector == AUDIO_FU_CTRL_VOLUME)
    {
        if (request->bRequest == AUDIO_CS_REQ_RANGE)
        {
            audio_control_range_2_n_t(1) range_vol = {
                .wNumSubRanges = tu_htole16(1),
                .subrange[0] = {
                    .bMin = tu_htole16(-12800),     /* -50 dB */
                    .bMax = tu_htole16(0),          /* 0 dB */
                    .bRes = tu_htole16(256),        /* 1 dB */
                },
            };
            return tud_audio_buffer_and_schedule_control_xfer(
                rhport, (tusb_control_request_t const *)request, &range_vol, sizeof(range_vol));
        }
        if (request->bRequest == AUDIO_CS_REQ_CUR)
        {
            audio_control_cur_2_t cur_vol = { .bCur = tu_htole16(volume[request->bChannelNumber]) };
            return tud_audio_buffer_and_schedule_control_xfer(
                rhport, (tusb_control_request_t const *)request, &cur_vol, sizeof(cur_vol));
        }
    }

    return false;
}

static bool feature_unit_set_request(uint8_t rhport, audio_control_request_t const *request, uint8_t const *buf)
{
    (void)rhport;

    TU_ASSERT(request->bEntityID == UAC2_ENTITY_SPK_FEATURE_UNIT);
    TU_VERIFY(request->bRequest == AUDIO_CS_REQ_CUR);

    if (request->bControlSelector == AUDIO_FU_CTRL_MUTE)
    {
        TU_VERIFY(request->wLength == sizeof(audio_control_cur_1_t));
        mute[request->bChannelNumber] = ((audio_control_cur_1_t const *)buf)->bCur;
        return true;
    }
    if (request->bControlSelector == AUDIO_FU_CTRL_VOLUME)
    {
        TU_VERIFY(request->wLength == sizeof(audio_control_cur_2_t));
        volume[request->bChannelNumber] = ((audio_control_cur_2_t const *)buf)->bCur;
        return true;
    }

    return false;
}

bool tud_audio_get_req_entity_cb(uint8_t rhport, tusb_control_request_t const *p_request)
{
    audio_control_request_t const *request = (audio_control_request_t const *)p_request;

    if (request->bEntityID == UAC2_ENTITY_CLOCK)
    {
        return clock_get_request(rhport, request);
    }
    if (request->bEntityID == UAC2_ENTITY_SPK_FEATURE_UNIT)
    {
        return feature_unit_get_request(rhport, request);
    }
    return false;
}

bool tud_audio_set_req_entity_cb(uint8_t rhport, tusb_control_request_t const *p_request, uint8_t *buf)
{
    audio_control_request_t const *request = (audio_control_request_t const *)p_request;

    if (request->bEntityID == UAC2_ENTITY_SPK_FEATURE_UNIT)
    {
        return feature_unit_set_request(rhport, request, buf);
    }
    if (request->bEntityID == UAC2_ENTITY_CLOCK)
    {
        return clock_set_request(rhport, request, buf);
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* 流开关与 PCM 接收                                                  */
/* ------------------------------------------------------------------ */

bool tud_audio_set_itf_cb(uint8_t rhport, tusb_control_request_t const *p_request)
{
    (void)rhport;

    const uint8_t itf = tu_u16_low(tu_le16toh(p_request->wIndex));
    const uint8_t alt = tu_u16_low(tu_le16toh(p_request->wValue));

    if (itf == ITF_NUM_AUDIO_STREAMING_SPK)
    {
        s_streaming = (alt != 0U);
        if (alt == 2U)
        {
            current_bits = 16U;
            current_bytes_per_sample = 2U;
        }
        else if (alt == 1U)
        {
            current_bits = 24U;
            current_bytes_per_sample = 3U;
        }
        ESP_LOGI(TAG, "AS alt=%u bits=%u", alt, (unsigned)current_bits);
        if (alt != 0U)
        {
            usbpods_usb_format_changed(current_sample_rate, current_bits);
        }
    }
    return true;
}

bool tud_audio_set_itf_close_EP_cb(uint8_t rhport, tusb_control_request_t const *p_request)
{
    (void)rhport;

    const uint8_t itf = tu_u16_low(tu_le16toh(p_request->wIndex));
    const uint8_t alt = tu_u16_low(tu_le16toh(p_request->wValue));

    if (itf == ITF_NUM_AUDIO_STREAMING_SPK)
    {
        /* close 回调拿到的 alt 是新 alt；任何 alt 变化都先停流/清槽。 */
        s_streaming = false;
        usbpods_usb_stream_stop();
        ESP_LOGI(TAG, "AS close/switch, new alt=%u", alt);
    }
    return true;
}

bool tud_audio_rx_done_isr(uint8_t rhport, uint16_t n_bytes_received,
                           uint8_t func_id, uint8_t ep_out, uint8_t cur_alt_setting)
{
    (void)rhport;
    (void)func_id;
    (void)ep_out;

    if (n_bytes_received > sizeof(spk_buf))
    {
        n_bytes_received = sizeof(spk_buf);
    }

    const uint16_t n = tud_audio_read(spk_buf, n_bytes_received);
    s_rx_bytes += n;
    s_rx_packets++;

    /* alt 1 = 24-bit（6 B/帧），alt 2 = 16-bit（4 B/帧）。 */
    const uint8_t bytes_per_sample =
        (cur_alt_setting == 2U) ? 2U : current_bytes_per_sample;
    const uint8_t frame_bytes = (uint8_t)(bytes_per_sample * 2U);
    if (frame_bytes == 0U)
    {
        return true;
    }
    const size_t frames = (size_t)n / frame_bytes;
    if (bytes_per_sample == 2U)
    {
        usbpods_usb_pcm_rx((const int16_t *)spk_buf, frames);
    }
    else
    {
        usbpods_usb_pcm_rx_s24((const uint8_t *)spk_buf, frames);
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* HID 消费类媒体键                                                   */
/* ------------------------------------------------------------------ */

static volatile uint16_t s_hid_pending_usage;
static volatile bool     s_hid_key_down;

uint16_t tud_hid_get_report_cb(uint8_t instance, uint8_t report_id, hid_report_type_t report_type,
                               uint8_t *buffer, uint16_t reqlen)
{
    (void)instance;
    (void)report_id;
    (void)report_type;
    (void)buffer;
    (void)reqlen;
    return 0;
}

void tud_hid_set_report_cb(uint8_t instance, uint8_t report_id, hid_report_type_t report_type,
                           uint8_t const *buffer, uint16_t bufsize)
{
    (void)instance;
    (void)report_id;
    (void)report_type;
    (void)buffer;
    (void)bufsize;
}

void usb_hid_consumer(uint16_t usage)
{
    s_hid_pending_usage = usage;
    s_hid_key_down      = false;
}

void usb_hid_media_task(void)
{
    if (!tud_hid_ready())
    {
        return;
    }

    if (s_hid_pending_usage != 0U)
    {
        uint8_t report[2] = {
            (uint8_t)(s_hid_pending_usage & 0xFFU),
            (uint8_t)((s_hid_pending_usage >> 8) & 0xFFU),
        };
        if (tud_hid_report(1, report, sizeof(report)))
        {
            s_hid_key_down = true;
        }
        s_hid_pending_usage = 0U;
    }
    else if (s_hid_key_down)
    {
        uint8_t release[2] = {0, 0};
        if (tud_hid_report(1, release, sizeof(release)))
        {
            s_hid_key_down = false;
        }
    }
}
