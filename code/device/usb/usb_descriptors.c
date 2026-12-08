/**
 * @file usb_descriptors.c
 * @brief USBPods S31 复合设备描述符 — 单配置 UAC2 + CDC + HID
 *
 * 高速配置与全速 other-speed 配置的接口/端点拓扑相同，只有包长和
 * bInterval 不同；Device Qualifier 与 Other Speed Configuration 都是
 * HS-capable 设备的必需项，缺失时 Windows 可能报 Code 10/43。
 */

#include <stdio.h>
#include "service/log/usbpods_log.h"
#include <string.h>

#include "tusb.h"
#include "usb_descriptors.h"

#include "esp_mac.h"

//--------------------------------------------------------------------+
// 端点号
//--------------------------------------------------------------------+
#define EPNUM_AUDIO_OUT   0x01
#define EPNUM_AUDIO_INT   0x83
#define EPNUM_CDC_NOTIF   0x84
#define EPNUM_CDC_IN      0x85
#define EPNUM_CDC_OUT     0x04
#define EPNUM_HID         0x86

/* 产品形态独立 PID：不要与 参考工程 的 0x60xx 共用，避免主机缓存旧描述符。 */
#define USBPODS_S31_PID   0x7015

//--------------------------------------------------------------------+
// 设备描述符
//--------------------------------------------------------------------+
static tusb_desc_device_t const desc_device =
{
    .bLength            = sizeof(tusb_desc_device_t),
    .bDescriptorType    = TUSB_DESC_DEVICE,
    .bcdUSB             = 0x0200,
    .bDeviceClass       = TUSB_CLASS_MISC,
    .bDeviceSubClass    = MISC_SUBCLASS_COMMON,
    .bDeviceProtocol    = MISC_PROTOCOL_IAD,
    .bMaxPacketSize0    = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor           = 0xCafe,
    .idProduct          = USBPODS_S31_PID,
    .bcdDevice          = 0x0100,
    .iManufacturer      = 0x01,
    .iProduct           = 0x02,
    .iSerialNumber      = 0x03,
    .bNumConfigurations = 0x01,
};

uint8_t const *tud_descriptor_device_cb(void)
{
    return (uint8_t const *)&desc_device;
}

//--------------------------------------------------------------------+
// 配置描述符
//--------------------------------------------------------------------+
#define CONFIG_TOTAL_LEN (TUD_CONFIG_DESC_LEN + TUD_AUDIO_HEADSET_STEREO_DESC_LEN + \
                          TUD_CDC_DESC_LEN + TUD_HID_DESC_LEN)

/* HID：只保留消费类媒体键，report ID 1，无 vendor 集合。 */
static uint8_t const desc_hid_report[] =
{
    TUD_HID_REPORT_DESC_CONSUMER(HID_REPORT_ID(1)),
};

/* 高速：音频 96k/24bit 612 B / bInterval=1（1 ms），CDC bulk 512 B。 */
static uint8_t const desc_configuration_hs[] =
{
    TUD_CONFIG_DESCRIPTOR(1, ITF_NUM_TOTAL, 0, CONFIG_TOTAL_LEN, 0x00, 250),

    TUD_AUDIO_HEADSET_STEREO_DESCRIPTOR(5, EPNUM_AUDIO_OUT, EPNUM_AUDIO_INT, 612, 388, 1),

    TUD_CDC_DESCRIPTOR(ITF_NUM_CDC, 4, EPNUM_CDC_NOTIF, 16,
                       EPNUM_CDC_OUT, EPNUM_CDC_IN, 512),

    TUD_HID_DESCRIPTOR(ITF_NUM_HID, 0, HID_ITF_PROTOCOL_NONE,
                       sizeof(desc_hid_report), EPNUM_HID, 8, 6),
};

/* 全速 other-speed：音频 96k/24bit 612 B / bInterval=1，CDC bulk 64 B。 */
static uint8_t const desc_configuration_fs[] =
{
    TUD_CONFIG_DESCRIPTOR(1, ITF_NUM_TOTAL, 0, CONFIG_TOTAL_LEN, 0x00, 250),

    TUD_AUDIO_HEADSET_STEREO_DESCRIPTOR(5, EPNUM_AUDIO_OUT, EPNUM_AUDIO_INT, 612, 388, 1),

    TUD_CDC_DESCRIPTOR(ITF_NUM_CDC, 4, EPNUM_CDC_NOTIF, 16,
                       EPNUM_CDC_OUT, EPNUM_CDC_IN, 64),

    TUD_HID_DESCRIPTOR(ITF_NUM_HID, 0, HID_ITF_PROTOCOL_NONE,
                       sizeof(desc_hid_report), EPNUM_HID, 8, 6),
};

_Static_assert(TUD_AUDIO_HEADSET_STEREO_DESC_LEN == CFG_TUD_AUDIO_FUNC_1_DESC_LEN,
               "audio descriptor length mismatch with tusb_config.h");
_Static_assert(sizeof(desc_configuration_hs) == CONFIG_TOTAL_LEN,
               "HS config descriptor length arithmetic broken");
_Static_assert(sizeof(desc_configuration_fs) == CONFIG_TOTAL_LEN,
               "FS other-speed descriptor length arithmetic broken");

uint8_t const *tud_descriptor_configuration_cb(uint8_t index)
{
    (void)index;
    return desc_configuration_hs;
}

/* HS-capable 设备必须提供 Device Qualifier。 */
static uint8_t const desc_device_qualifier[] =
{
    10, TUSB_DESC_DEVICE_QUALIFIER,
    0x00, 0x02,                         /* bcdUSB 0x0200 */
    TUSB_CLASS_MISC, MISC_SUBCLASS_COMMON, MISC_PROTOCOL_IAD,
    CFG_TUD_ENDPOINT0_SIZE,
    0x01,                               /* bNumConfigurations */
    0x00,                               /* bReserved */
};

uint8_t const *tud_descriptor_device_qualifier_cb(void)
{
    return desc_device_qualifier;
}

uint8_t const *tud_descriptor_other_speed_configuration_cb(uint8_t index)
{
    (void)index;
    return desc_configuration_fs;
}

uint8_t const *tud_hid_descriptor_report_cb(uint8_t instance)
{
    (void)instance;
    return desc_hid_report;
}

//--------------------------------------------------------------------+
// 字符串描述符
//--------------------------------------------------------------------+
enum
{
    STRID_LANGID = 0,
    STRID_MANUFACTURER,
    STRID_PRODUCT,
    STRID_SERIAL,
    STRID_CDC,
    STRID_AUDIO,
};

static char const *string_desc_arr[] =
{
    (const char[]) { 0x09, 0x04 },      /* 0: en-US */
    "USBPods",                          /* 1: Manufacturer */
    "USBPods S31",                      /* 2: Product */
    NULL,                               /* 3: Serial, filled at runtime */
    "USBPods Console",                  /* 4: CDC */
    "USBPods Audio",                    /* 5: Audio */
};

static uint16_t _desc_str[32 + 1];
static char     s_serial[32];

/** @brief 用 eFuse 基址 MAC 生成稳定序列号，主机按 VID/PID/序列号缓存描述符 */
static const char *serial_string(void)
{
    uint8_t mac[6] = {};
    if (esp_read_mac(mac, ESP_MAC_BT) != ESP_OK)
    {
        return "S31-000000000000";
    }
    snprintf(s_serial, sizeof(s_serial), "S31-%02X%02X%02X%02X%02X%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return s_serial;
}

uint16_t const *tud_descriptor_string_cb(uint8_t index, uint16_t langid)
{
    (void)langid;

    size_t chr_count;

    switch (index)
    {
        case STRID_LANGID:
            memcpy(&_desc_str[1], string_desc_arr[0], 2);
            chr_count = 1;
            break;

        case STRID_SERIAL:
        {
            const char *serial = serial_string();
            chr_count = strlen(serial);
            if (chr_count > 32U)
            {
                chr_count = 32U;
            }
            for (size_t i = 0; i < chr_count; ++i)
            {
                _desc_str[1 + i] = (uint16_t)serial[i];
            }
            break;
        }

        default:
        {
            if (index >= sizeof(string_desc_arr) / sizeof(string_desc_arr[0]))
            {
                return NULL;
            }

            const char *str = string_desc_arr[index];
            if (str == NULL)
            {
                return NULL;
            }

            chr_count = strlen(str);
            if (chr_count > 32U)
            {
                chr_count = 32U;
            }
            for (size_t i = 0; i < chr_count; ++i)
            {
                _desc_str[1 + i] = (uint16_t)str[i];
            }
            break;
        }
    }

    _desc_str[0] = (uint16_t)((TUSB_DESC_STRING << 8) | (2U * chr_count + 2U));
    return _desc_str;
}
