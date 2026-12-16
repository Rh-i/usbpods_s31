/**
 * @file uac2.c
 * @brief UAC2 播放类 + HID 消费类 — ESP32-S31 移植版
 *
 * 保留 Clock Source、Feature Unit、alt-setting、PCM 回调和 HID 键。
 * USB 音量与 A2DP 联动通过弱钩子由 BT 引擎覆盖。
 *
 * 提供给 BT 层的钩子：
 *   usbpods_usb_pcm_rx(pcm, frames)  收到 PCM（int16 交错）
 *   usbpods_usb_stream_stop()        主机关闭 alt 1
 */

#include "uac2.h"
#include "service/log/usbpods_log.h"

#include <math.h>
#include <stdatomic.h>
#include <string.h>

#include "tusb.h"
#include "usb_descriptors.h"

#include "esp_err.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "service/system/audio_trace.h"
#include "esp_private/usb_phy.h"
#include "device/usb/usb_serial.h"

static const char *TAG = "uac2";

/* ------------------------------------------------------------------ */
/* 设备状态                                                           */
/* ------------------------------------------------------------------ */

static usb_phy_handle_t s_phy;
static _Atomic bool     s_streaming;
static _Atomic uint8_t s_alt_setting;
static _Atomic uint32_t s_rx_bytes;
static _Atomic uint32_t s_rx_packets;

static int32_t spk_buf[CFG_TUD_AUDIO_FUNC_1_EP_OUT_SZ_MAX / 4];

/* master + 2 声道 */
static _Atomic int8_t  mute[CFG_TUD_AUDIO_FUNC_1_N_CHANNELS_RX + 1];
static _Atomic int16_t volume[CFG_TUD_AUDIO_FUNC_1_N_CHANNELS_RX + 1];
static _Atomic bool    s_volume_zero;

_Atomic uint32_t current_sample_rate = 48000U;
static _Atomic uint8_t current_bits = 24U;
static _Atomic uint8_t current_bytes_per_sample = 3U;

/* codec 希望主机使用的格式。0 = 还没请求，主机可自选。
   请求通过 CDC 事件通知 TUI 去改 PipeWire；固件接受任意支持的 rate：
   16-bit 编码在 USB 回调里重采样，24-bit 编码要求 rate 匹配。 */
static _Atomic uint32_t s_req_rate;
static _Atomic uint8_t  s_req_bits;

static const uint32_t s_supported_rates[] = {16000U, 32000U, 44100U, 48000U, 88200U, 96000U};
#define N_SUPPORTED_RATES (sizeof(s_supported_rates) / sizeof(s_supported_rates[0]))

/* ------------------------------------------------------------------ */
/* 弱钩子：由 BT/A2DP 层提供强定义                                    */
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

__attribute__((weak)) void usbpods_usb_stream_start(void)
{
}

/* 主机改变 UAC2 rate/位深（SET_CUR 或 alt 切换）时通知 BT 层。 */
__attribute__((weak)) void usbpods_usb_format_changed(uint32_t rate, uint8_t bits)
{
    (void)rate;
    (void)bits;
}

/* 主机 UAC2 Feature Unit 音量变化，0..127（AVRCP 绝对音量刻度）。 */
__attribute__((weak)) void usbpods_usb_volume_changed(uint8_t volume_0_127)
{
    (void)volume_0_127;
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

    const esp_err_t phy_err = usb_new_phy(&phy_conf, &s_phy);
    if (phy_err != ESP_OK)
    {
        ESP_LOGE(TAG, "usb_new_phy failed: %s", esp_err_to_name(phy_err));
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
    audio_trace_add(AUDIO_TRACE_USB_MOUNT, 0U, 0U, 0U);
    ESP_LOGI(TAG, "USB mounted");
}

void tud_umount_cb(void)
{
    s_streaming = false;
    s_alt_setting = 0U;
    audio_trace_add(AUDIO_TRACE_USB_UMOUNT, 0U, 0U, 0U);
    ESP_LOGI(TAG, "USB unmounted");
}

void tud_suspend_cb(bool remote_wakeup_en)
{
    (void)remote_wakeup_en;
    s_streaming = false;
    audio_trace_add(AUDIO_TRACE_USB_SUSPEND, s_alt_setting, 0U, 0U);
    ESP_LOGI(TAG, "USB suspended (alt=%u)", (unsigned)s_alt_setting);
}

void tud_resume_cb(void)
{
    if (s_alt_setting != 0U)
    {
        s_streaming = true;
        usbpods_usb_stream_start();
    }
    audio_trace_add(AUDIO_TRACE_USB_RESUME, s_alt_setting, s_streaming ? 1U : 0U, 0U);
    ESP_LOGI(TAG, "USB resumed (alt=%u)", (unsigned)s_alt_setting);
}

bool usb_audio_is_streaming(void)
{
    return s_streaming;
}

void usb_audio_get_rx_stats(uint32_t *bytes, uint32_t *packets)
{
    if (bytes != NULL)
    {
        *bytes = atomic_load(&s_rx_bytes);
    }
    if (packets != NULL)
    {
        *packets = atomic_load(&s_rx_packets);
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

void usb_audio_get_requested_format(uint32_t *rate, uint8_t *bits)
{
    if (rate != NULL)
    {
        *rate = s_req_rate;
    }
    if (bits != NULL)
    {
        *bits = s_req_bits;
    }
}

/* 由 codec 在协商完成后调用（BTstack 任务上下文）。登记请求，并向
   主机侧 TUI/助手发一条 CDC 事件；由主机把 PipeWire 重采样到该格式。
   设备不断开 USB——运行时 tusb_disconnect/connect 在 S31 上会让 CDC 卡死。 */
bool usb_audio_request_format(uint32_t rate, uint8_t bits)
{
    bool rate_ok = false;
    for (size_t i = 0U; i < N_SUPPORTED_RATES; ++i)
    {
        if (rate == s_supported_rates[i])
        {
            rate_ok = true;
            break;
        }
    }
    if (!rate_ok || (bits != 16U && bits != 24U))
    {
        /* 无效/当前 USB 速度承载不了的请求：清掉旧请求，避免 TUI 继续
           把主机锁在一个 codec 根本收不到的格式上。 */
        s_req_rate = 0U;
        s_req_bits = 0U;
        return false;
    }
    const bool host_already_matches =
        (current_sample_rate == rate && current_bits == bits);
    s_req_rate = rate;
    s_req_bits = bits;

    /* 主机已经是目标格式时不要再发 USBREQ：TUI/WebUI 收到后会做一次
       Pause/Start，和 A2DP START/链路爬坡撞在一起，放大启动断音。 */
    if (host_already_matches)
    {
        return true;
    }

    char line[64];
    const int n = snprintf(line, sizeof(line),
                           "EVT USBREQ rate=%lu bits=%u\r\n",
                           (unsigned long)rate, (unsigned)bits);
    if (n > 0)
    {
        usb_serial_write(line, (size_t)n);
    }
    return true;
}

void usb_audio_set_host_volume(uint8_t volume_0_127)
{
    if (volume_0_127 > 127U) volume_0_127 = 127U;
    int32_t db;
    if (volume_0_127 == 0U)
    {
        db = -15360;   /* 与 Feature Unit 公告范围一致：-60 dB 作为静音下限 */
    }
    else
    {
        db = (int32_t)(60.0f * log10f((float)volume_0_127 / 127.0f) * 256.0f);
        if (db < -15360) db = -15360;
        if (db > 0) db = 0;
    }
    for (uint8_t ch = 0U; ch < CFG_TUD_AUDIO_FUNC_1_N_CHANNELS_RX + 1U; ++ch)
    {
        atomic_store(&volume[ch], (int16_t)db);
    }
    atomic_store(&s_volume_zero, volume_0_127 == 0U);
}

bool usb_audio_is_muted(void)
{
    /* 主机 MUTE（master 或双声道同时静音）或 AVRCP 音量为 0 时静音。 */
    const bool host_mute = atomic_load(&mute[0]) != 0 ||
                           (atomic_load(&mute[1]) != 0 && atomic_load(&mute[2]) != 0);
    return host_mute || atomic_load(&s_volume_zero);
}

void usb_audio_clear_request(void)
{
    s_req_rate = 0U;
    s_req_bits = 0U;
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
            /* codec 已请求时向主机只暴露那一个 rate，引导 PipeWire 对齐；
               未请求时暴露常用集合。固件本身接受任意支持的 rate。 */
            if (s_req_rate != 0U)
            {
                audio_control_range_4_n_t(1) rangef;
                rangef.wNumSubRanges = tu_htole16(1);
                rangef.subrange[0].bMin = (int32_t)s_req_rate;
                rangef.subrange[0].bMax = (int32_t)s_req_rate;
                rangef.subrange[0].bRes = 0;
                return tud_audio_buffer_and_schedule_control_xfer(
                    rhport, (tusb_control_request_t const *)request, &rangef,
                    (uint16_t)(2U + sizeof(rangef.subrange[0])));
            }

            static const uint32_t defaults[] = {
                44100U, 48000U, 88200U, 96000U
            };
            audio_control_range_4_n_t(4) rangef;
            uint8_t count = 0U;
            for (uint8_t i = 0U;
                 i < (uint8_t)(sizeof(defaults) / sizeof(defaults[0])); ++i)
            {
                rangef.subrange[count].bMin = (int32_t)defaults[i];
                rangef.subrange[count].bMax = (int32_t)defaults[i];
                rangef.subrange[count].bRes = 0;
                ++count;
            }
            rangef.wNumSubRanges = tu_htole16(count);
            return tud_audio_buffer_and_schedule_control_xfer(
                rhport, (tusb_control_request_t const *)request, &rangef,
                (uint16_t)(2U + count * sizeof(rangef.subrange[0])));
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
        for (size_t i = 0U; i < N_SUPPORTED_RATES; ++i)
        {
            if (requested == s_supported_rates[i])
            {
                supported = true;
                break;
            }
        }
        /* 不再拒绝“与 codec 请求不同”的 rate。主机侧 PipeWire 可能
           被 TUI 强制到一个旧采样率（例如 AirPods 留下的 44.1k）；
           在这里 stall 会让 ALSA set_hw_params 直接 EPIPE，整个 sink
           进入 error，之后所有编码都无声。16-bit codec 由 USB 回调
           重采样；LDAC/LHDC 由 usbpods_usb_format_changed 触发重连对齐。 */
        if (!supported)
        {
            ESP_LOGW(TAG, "reject sample rate %u (requested %lu)",
                     (unsigned)requested, (unsigned long)s_req_rate);
            return false;
        }
        if (s_req_rate != 0U && requested != s_req_rate)
        {
            ESP_LOGW(TAG, "host rate %u != codec request %lu, accepting",
                     (unsigned)requested, (unsigned long)s_req_rate);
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
    TU_VERIFY(request->bChannelNumber < CFG_TUD_AUDIO_FUNC_1_N_CHANNELS_RX + 1U);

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
                    .bMin = tu_htole16(-15360),     /* -60 dB */
                    .bMax = tu_htole16(0),          /* 0 dB */
                    .bRes = tu_htole16(256),        /* 1 dB */
                },
            };
            return tud_audio_buffer_and_schedule_control_xfer(
                rhport, (tusb_control_request_t const *)request, &range_vol, sizeof(range_vol));
        }
        if (request->bRequest == AUDIO_CS_REQ_CUR)
        {
            audio_control_cur_2_t cur_vol = { .bCur = tu_htole16((uint16_t)atomic_load(&volume[request->bChannelNumber])) };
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
    TU_VERIFY(request->bChannelNumber < CFG_TUD_AUDIO_FUNC_1_N_CHANNELS_RX + 1U);

    if (request->bControlSelector == AUDIO_FU_CTRL_MUTE)
    {
        TU_VERIFY(request->wLength == sizeof(audio_control_cur_1_t));
        const int8_t muted = ((audio_control_cur_1_t const *)buf)->bCur;
        atomic_store(&mute[request->bChannelNumber], muted);
        return true;
    }
    if (request->bControlSelector == AUDIO_FU_CTRL_VOLUME)
    {
        TU_VERIFY(request->wLength == sizeof(audio_control_cur_2_t));
        {
            const int16_t q8 = ((audio_control_cur_2_t const *)buf)->bCur;
            int32_t db = q8;
            if (db < -15360) db = -15360;
            if (db > 0) db = 0;
            atomic_store(&volume[request->bChannelNumber], (int16_t)db);
            uint8_t vol = 0U;
            if (db > -15360)
            {
                const float amp = powf(10.0f, (float)db / (256.0f * 60.0f));
                vol = (uint8_t)(amp * 127.0f + 0.5f);
                if (vol > 127U) vol = 127U;
            }
            atomic_store(&s_volume_zero, db <= -15360);
            usbpods_usb_volume_changed(vol);
        }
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
        s_alt_setting = alt;
        audio_trace_add(AUDIO_TRACE_USB_ALT, alt,
                        (alt == 2U) ? 16U : 24U, current_sample_rate);
        if (alt == 0U)
        {
            s_streaming = false;
            usbpods_usb_stream_stop();
            return true;
        }
        /* alt1 = 24-bit，alt2 = 16-bit。主机选哪个就按哪个解析；格式请求
           由主机侧 TUI/WebUI 通过 PipeWire（或 Windows 声音设置）完成。
           固件不拒绝 alt（拒绝会让 TinyUSB/CDC 在 S31 上卡死）；同采样率
           16-bit 主机输入会在 A2DP PCM 回调中扩展为 S24 兜底。 */
        const uint8_t alt_bits = (alt == 2U) ? 16U : 24U;
        current_bits = alt_bits;
        current_bytes_per_sample = (current_bits == 24U) ? 3U : 2U;
        s_streaming = true;
        ESP_LOGI(TAG, "AS alt=%u bits=%u", alt, (unsigned)current_bits);
        usbpods_usb_stream_start();
        usbpods_usb_format_changed(current_sample_rate, current_bits);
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
        s_alt_setting = alt;
        audio_trace_add(AUDIO_TRACE_USB_ALT, alt, 0x8000U, 0U);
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
    (void)cur_alt_setting;

    if (n_bytes_received > sizeof(spk_buf))
    {
        n_bytes_received = sizeof(spk_buf);
    }

    const uint16_t n = tud_audio_read(spk_buf, n_bytes_received);
    atomic_fetch_add(&s_rx_bytes, n);
    atomic_fetch_add(&s_rx_packets, 1U);

    /* 两个 alt 的位深都由当前描述符决定。 */
    const uint8_t bytes_per_sample = current_bytes_per_sample;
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
static bool              s_hid_release_sent;
static portMUX_TYPE      s_hid_mux = portMUX_INITIALIZER_UNLOCKED;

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
    /* 不在这里清 s_hid_key_down：如果上一键还没 release，直接清标志会
       丢掉 release 报告，主机会把 Next/PlayPause 当成“按住”而自动重复。 */
    taskENTER_CRITICAL(&s_hid_mux);
    s_hid_pending_usage = usage;
    taskEXIT_CRITICAL(&s_hid_mux);
    char line[40];
    const int n = snprintf(line, sizeof(line), "EVT HID use %04x\r\n",
                           (unsigned)usage);
    if (n > 0)
    {
        usb_serial_write(line, (size_t)n);
    }
}

void usb_hid_media_task(void)
{
    if (!tud_hid_ready())
    {
        return;
    }

    bool release_sent;
    bool key_down;
    uint16_t pending;
    taskENTER_CRITICAL(&s_hid_mux);
    release_sent = s_hid_release_sent;
    key_down = s_hid_key_down;
    pending = s_hid_pending_usage;
    taskEXIT_CRITICAL(&s_hid_mux);

    /* 第一次 HID ready 时强制发一次全 0 release。旧固件可能丢过
       key-up，主机输入层会一直 key-repeat（表现为自动切歌/暂停）。 */
    if (!release_sent)
    {
        uint8_t release[2] = {0, 0};
        if (tud_hid_report(1, release, sizeof(release)))
        {
            taskENTER_CRITICAL(&s_hid_mux);
            s_hid_release_sent = true;
            taskEXIT_CRITICAL(&s_hid_mux);
            usb_serial_write("EVT HID bootrel\r\n", sizeof("EVT HID bootrel\r\n") - 1U);
        }
        return;
    }

    /* 先释放上一键，再发新键；保证 Next/PlayPause 是干净的单击。 */
    if (key_down)
    {
        uint8_t release[2] = {0, 0};
        if (tud_hid_report(1, release, sizeof(release)))
        {
            taskENTER_CRITICAL(&s_hid_mux);
            s_hid_key_down = false;
            taskEXIT_CRITICAL(&s_hid_mux);
            usb_serial_write("EVT HID rel\r\n", sizeof("EVT HID rel\r\n") - 1U);
        }
        return;
    }

    if (pending != 0U)
    {
        uint8_t report[2] = {
            (uint8_t)(pending & 0xFFU),
            (uint8_t)((pending >> 8) & 0xFFU),
        };
        if (tud_hid_report(1, report, sizeof(report)))
        {
            taskENTER_CRITICAL(&s_hid_mux);
            /* BTstack 任务可能在报告发送期间写入新的按键；只在值未被
               替换时清掉，避免吞掉下一次按键。 */
            if (s_hid_pending_usage == pending)
            {
                s_hid_pending_usage = 0U;
            }
            s_hid_key_down = true;
            taskEXIT_CRITICAL(&s_hid_mux);
            char line[40];
            const int n = snprintf(line, sizeof(line), "EVT HID press %04x\r\n",
                                   (unsigned)pending);
            if (n > 0)
            {
                usb_serial_write(line, (size_t)n);
            }
        }
    }
}
