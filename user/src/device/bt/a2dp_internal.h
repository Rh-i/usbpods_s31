#pragma once

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

typedef enum
{
    BT_CMD_CONNECT_SLOT = 1,
    BT_CMD_PAIR_SLOT,
    BT_CMD_CONNECT_ADDR,
    BT_CMD_FORGET_SLOT,
    BT_CMD_FORGET_ADDR,
    BT_CMD_SCAN,
    BT_CMD_USER_DISCONNECT,
    BT_CMD_READ_RSSI,
    BT_CMD_CONSOLE_DISCONNECT,
    BT_CMD_SET_VOLUME,
    BT_CMD_FORCE_2DH5,
    BT_CMD_FORCE_3DH5,
    BT_CMD_USB_FORMAT,
    BT_CMD_USB_STREAM_STOP,
    BT_CMD_USB_STREAM_START,
    BT_CMD_CONSOLE_PKT,
    BT_CMD_AFH_SET,
    BT_CMD_REPRO_BTSTACK,
} bt_cmd_op_t;

typedef struct
{
    uint8_t  op;
    uint8_t  slot;
    uint8_t  mac[6];
    uint32_t rate;
    uint8_t  bits;
    int16_t  volume;
} bt_cmd_t;

bool bt_on_main_thread(void);
bool bt_cmd_post(const bt_cmd_t *cmd);
void bt_cmd_init(TaskHandle_t task);
bool bt_post_simple(bt_cmd_op_t op);
bool bt_post_slot(bt_cmd_op_t op, uint8_t slot);
bool bt_post_mac(bt_cmd_op_t op, const uint8_t mac[6]);
bool bt_post_volume(int16_t volume);
bool bt_post_usb_format(uint32_t rate, uint8_t bits);
void a2dp_source_apply_afh_pending(void);
void a2dp_source_repro_btstack(void);

extern _Atomic bool s_streaming;

void emit_event(const char *fmt, ...);
void emit_state(const char *state);
void scan_name_add(const uint8_t mac[6], const char *name);
const char *scan_name_lookup(const uint8_t mac[6]);

void a2dp_usb_stream_stop(void);
void a2dp_usb_stream_start(void);
void audio_pump_start(void);
void audio_pump_stop(void);
