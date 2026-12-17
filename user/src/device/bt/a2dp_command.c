#include "a2dp_internal.h"
#include "btstack_avdtp_source.h"

#include "a2dp_engine.h"
#include "codec/codec.h"
#include "service/settings/bt_volume.h"

#include "btstack.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <string.h>

void usbpods_usb_format_changed(uint32_t rate, uint8_t bits);

#define BT_CMD_QUEUE 16
static bt_cmd_t          s_cmdq[BT_CMD_QUEUE];
static volatile uint8_t  s_cmd_head;
static volatile uint8_t  s_cmd_tail;
static volatile uint8_t  s_cmd_count;
static portMUX_TYPE      s_cmd_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool     s_cmd_scheduled;
static TaskHandle_t      s_btstack_task_handle;
static volatile bool     s_btstack_ready;
static btstack_context_callback_registration_t s_cmd_cb;

static void bt_cmd_drain(void *context);

bool bt_on_main_thread(void)
{
    return s_btstack_ready &&
           (xTaskGetCurrentTaskHandle() == s_btstack_task_handle);
}

bool bt_cmd_post(const bt_cmd_t *cmd)
{
    if (!s_btstack_ready) return false;
    bool posted = false;
    bool schedule = false;
    taskENTER_CRITICAL(&s_cmd_mux);
    if (s_cmd_count < BT_CMD_QUEUE)
    {
        s_cmdq[s_cmd_head] = *cmd;
        s_cmd_head = (uint8_t)((s_cmd_head + 1U) % BT_CMD_QUEUE);
        ++s_cmd_count;
        posted = true;
        if (!s_cmd_scheduled)
        {
            s_cmd_scheduled = true;
            schedule = true;
        }
    }
    taskEXIT_CRITICAL(&s_cmd_mux);
    if (schedule) btstack_run_loop_execute_on_main_thread(&s_cmd_cb);
    return posted;
}

static void bt_cmd_drain(void *context)
{
    (void)context;
    for (;;)
    {
        bt_cmd_t cmd;
        bool have = false;
        taskENTER_CRITICAL(&s_cmd_mux);
        if (s_cmd_count > 0U)
        {
            cmd = s_cmdq[s_cmd_tail];
            s_cmd_tail = (uint8_t)((s_cmd_tail + 1U) % BT_CMD_QUEUE);
            --s_cmd_count;
            have = true;
        }
        else
        {
            s_cmd_scheduled = false;
        }
        taskEXIT_CRITICAL(&s_cmd_mux);
        if (!have) return;

        switch (cmd.op)
        {
            case BT_CMD_CONNECT_SLOT:       a2dp_source_connect_slot(cmd.slot); break;
            case BT_CMD_PAIR_SLOT:          a2dp_source_pair_slot(cmd.slot, cmd.mac); break;
            case BT_CMD_CONNECT_ADDR:       a2dp_source_connect_addr(cmd.mac); break;
            case BT_CMD_FORGET_SLOT:        a2dp_source_forget_slot(cmd.slot); break;
            case BT_CMD_FORGET_ADDR:        a2dp_source_forget_addr(cmd.mac); break;
            case BT_CMD_SCAN:               a2dp_source_scan_manual(); break;
            case BT_CMD_USER_DISCONNECT:    a2dp_source_user_disconnect(); break;
            case BT_CMD_READ_RSSI:          a2dp_source_read_rssi(); break;
            case BT_CMD_CONSOLE_DISCONNECT: a2dp_source_console_disconnect(); break;
            case BT_CMD_SET_VOLUME:         set_bt_volume(cmd.volume); break;
            case BT_CMD_FORCE_2DH5:         a2dp_source_set_2dh5_only(); break;
            case BT_CMD_FORCE_3DH5:         a2dp_source_set_3dh5_only(); break;
            case BT_CMD_USB_FORMAT:         usbpods_usb_format_changed(cmd.rate, cmd.bits); break;
            case BT_CMD_USB_STREAM_STOP:    a2dp_usb_stream_stop(); break;
            case BT_CMD_USB_STREAM_START:   a2dp_usb_stream_start(); break;
            case BT_CMD_CONSOLE_PKT:        a2dp_source_console_pkt((uint16_t)cmd.rate); break;
            case BT_CMD_AFH_SET:            a2dp_source_apply_afh_pending(); break;
            case BT_CMD_REPRO_BTSTACK:      a2dp_source_repro_btstack(); break;
            default: break;
        }
    }
}

void bt_cmd_init(TaskHandle_t task)
{
    s_btstack_task_handle = task;
    s_cmd_cb.callback = bt_cmd_drain;
    s_cmd_cb.context  = NULL;
    s_cmd_cb.item     = NULL;
    s_btstack_ready = true;
}

bool bt_post_simple(bt_cmd_op_t op)
{
    bt_cmd_t c = { .op = (uint8_t)op };
    return bt_cmd_post(&c);
}

bool bt_post_slot(bt_cmd_op_t op, uint8_t slot)
{
    bt_cmd_t c = { .op = (uint8_t)op, .slot = slot };
    return bt_cmd_post(&c);
}

bool bt_post_mac(bt_cmd_op_t op, const uint8_t mac[6])
{
    bt_cmd_t c = { .op = (uint8_t)op };
    memcpy(c.mac, mac, 6U);
    return bt_cmd_post(&c);
}

bool bt_post_volume(int16_t volume)
{
    bt_cmd_t c = { .op = (uint8_t)BT_CMD_SET_VOLUME, .volume = volume };
    return bt_cmd_post(&c);
}

bool bt_post_usb_format(uint32_t rate, uint8_t bits)
{
    bt_cmd_t c = { .op = (uint8_t)BT_CMD_USB_FORMAT, .rate = rate, .bits = bits };
    return bt_cmd_post(&c);
}
