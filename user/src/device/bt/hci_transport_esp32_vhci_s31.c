/*
 * Copyright (C) 2025 BlueKitchen GmbH
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 * 3. Neither the name of the copyright holders nor the names of
 *    contributors may be used to endorse or promote products derived
 *    from this software without specific prior written permission.
 * 4. Any redistribution, use, or modification is done solely for
 *    personal benefit and not for any commercial purpose or for
 *    monetary gain.
 *
 * THIS SOFTWARE IS PROVIDED BY BLUEKITCHEN GMBH AND CONTRIBUTORS
 * ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
 * FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL BLUEKITCHEN
 * GMBH OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
 * BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS
 * OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED
 * AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
 * OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF
 * THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 *
 * Please inquire about commercial licensing options at
 * contact@bluekitchen-gmbh.com
 *
 */

#define BTSTACK_FILE__ "hci_transport_esp32_vhci.c"

#include "sdkconfig.h"
#include "../../service/log/usbpods_log.h"
#include "../../service/mode/bt_core_mode.h"

#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "btstack_config.h"
#include "btstack_event.h"
#include "btstack_memory.h"
#include "btstack_run_loop.h"
#include "btstack_run_loop_freertos.h"
#include "btstack_ring_buffer.h"
#include "btstack_tlv.h"
#include "btstack_tlv_esp32.h"
#include "ble/le_device_db_tlv.h"
#include "classic/btstack_link_key_db.h"
#include "classic/btstack_link_key_db_tlv.h"
#include "hci.h"
#include "hci_cmd.h"

#include "hci_dump.h"
#include "esp_bt.h"
#include "btstack_debug.h"
#include "btstack_audio.h"
#include "hci_transport_esp32_vhci.h"
#include "service/system/audio_trace.h"
#include "esp_timer.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

// ESP32 and next generation ESP32-C3 + ESP32-S3 provide an asynchronous VHCI interface with
// a callback when the packet was accepted by the Controller. 
// Newer Controller only rely on the regular Host to Controller Flow Control and can be 
// considered synchronous

#if defined(CONFIG_IDF_TARGET_ESP32) || defined (CONFIG_IDF_TARGET_ESP32C3) || defined (CONFIG_IDF_TARGET_ESP32S3)
#define ENABLE_ESP32_VHCI_ASYNCHRONOUS
#endif

// assert pre-buffer for packet type is available
#if !defined(HCI_OUTGOING_PRE_BUFFER_SIZE) || (HCI_OUTGOING_PRE_BUFFER_SIZE < 1)
#error HCI_OUTGOING_PRE_BUFFER_SIZE not defined or smaller than 1. Please update hci.h
#endif

static void (*transport_packet_handler)(uint8_t packet_type, uint8_t *packet, uint16_t size);

// ring buffer for incoming HCI packets. Each packet has 2 byte len tag + H4 packet type + packet itself
#define MAX_NR_HOST_EVENT_PACKETS 4
static uint8_t hci_ringbuffer_storage[HCI_HOST_ACL_PACKET_NUM   * (2 + 1 + HCI_ACL_HEADER_SIZE + HCI_HOST_ACL_PACKET_LEN) +
                                      HCI_HOST_SCO_PACKET_NUM   * (2 + 1 + HCI_SCO_HEADER_SIZE + HCI_HOST_SCO_PACKET_LEN) +
                                      (2U * MAX_NR_HOST_EVENT_PACKETS) * (2 + 1 + HCI_EVENT_BUFFER_SIZE)];

static btstack_ring_buffer_t hci_ringbuffer;

/* 给 HCI 事件预留空间：ACL 数据包（尤其发送完成事件之后的连续音频包）
   不能用满整个 ring，否则 Number_Of_Completed_Packets / Command_Complete
   等事件一旦被丢弃会让 credit 或状态机永久卡死。ring 额外容纳
   2*MAX_NR_HOST_EVENT_PACKETS 个最大事件：最多 4 个事件已在队列里时，
   仍为后续 4 个事件预留空间，同时 4 个最大 ACL 包不会被拒绝。 */
#define HCI_EVENT_RING_RESERVE ((uint32_t)(2U + 1U + HCI_EVENT_BUFFER_SIZE) * MAX_NR_HOST_EVENT_PACKETS)
static volatile uint32_t s_ring_drop_acl;
static volatile uint32_t s_ring_drop_event;
/* 诊断计数：从 Controller 收到的 NOCP 事件/ACL credit 数；只读统计，
   不改变流控路径。用于区分“Controller 完成速率不足”与主机发送节拍。 */
static volatile uint32_t s_nocp_events;
static volatile uint32_t s_nocp_packets;

/* BUG-branch reproduction instrumentation: count status/check and allow
   forcing ACL transport send failures from the console. */
static _Atomic int      s_repro_fail_acl;
static _Atomic uint32_t s_repro_acl_total;
static _Atomic uint32_t s_repro_acl_failed;
static _Atomic uint32_t s_repro_check_false;

void hci_transport_esp32_vhci_s31_repro_set_fail_acl(int count)
{
    if (count < 0) count = 0;
    atomic_store(&s_repro_fail_acl, count);
}

void hci_transport_esp32_vhci_s31_repro_get_stats(int *remaining, uint32_t *acl_total,
                                                  uint32_t *acl_failed, uint32_t *check_false)
{
    if (remaining)  *remaining  = atomic_load(&s_repro_fail_acl);
    if (acl_total)  *acl_total  = atomic_load(&s_repro_acl_total);
    if (acl_failed) *acl_failed = atomic_load(&s_repro_acl_failed);
    if (check_false) *check_false = atomic_load(&s_repro_check_false);
}

// incoming packet buffer
static uint8_t hci_packet_with_pre_buffer[HCI_INCOMING_PRE_BUFFER_SIZE + HCI_INCOMING_PACKET_BUFFER_SIZE]; // packet type + max(acl header + acl payload, event header + event data)
static uint8_t * hci_receive_buffer = &hci_packet_with_pre_buffer[HCI_INCOMING_PRE_BUFFER_SIZE];

static SemaphoreHandle_t ring_buffer_mutex;

static void transport_notify_packet_send(void *context);
static btstack_context_callback_registration_t packet_send_callback_context = {
        .callback = transport_notify_packet_send,
        .context = NULL,
};

static void transport_deliver_packets(void *context);
static btstack_context_callback_registration_t packet_receive_callback_context = {
        .callback = transport_deliver_packets,
        .context = NULL,
};

/* ring 满时如果丢掉的是 ACL 包，控制器已经扣掉了 host buffer credit；
   必须通过 Host_Number_of_Completed_Packets 归还，否则 4 次丢弃就会
   永久卡死 controller->host ACL 流控。VHCI 回调在控制器任务里，归还
   命令通过 main-thread callback 发回 BTstack。 */
#define HCI_DROP_CREDIT_SLOTS 4U
typedef struct {
    uint16_t handle;
    uint32_t count;
} hci_drop_credit_entry_t;

static portMUX_TYPE s_drop_credit_mux = portMUX_INITIALIZER_UNLOCKED;
static hci_drop_credit_entry_t s_drop_credits[HCI_DROP_CREDIT_SLOTS];
static bool       s_drop_credit_scheduled;

static btstack_timer_source_t s_credit_retry_timer;
static void transport_return_dropped_acl_credit(void *context);
static int transport_send_packet(uint8_t packet_type, uint8_t *packet, int size);

static void transport_credit_retry_handler(btstack_timer_source_t *ts)
{
    (void)ts;
    transport_return_dropped_acl_credit(NULL);
}

/* 手工发送 Host_Number_Of_Completed_Packets(0x0C35)，不经过 hci_send_cmd：
   该命令成功时没有 Command Complete/Status 事件，走 hci_send_cmd 会永久
   扣掉一个 HCI command credit，最终导致后续命令全部发不出去。上游
   hci_host_num_completed_packets() 也是在命令流控之外手工组包。 */
static int transport_send_host_completed_packets(uint16_t handle, uint16_t count)
{
    uint8_t raw[1U + 8U];
    raw[0] = HCI_COMMAND_DATA_PACKET;
    uint8_t *packet = &raw[1];
    packet[0] = 0x35;   /* HCI_OPCODE_HOST_NUMBER_OF_COMPLETED_PACKETS (OGF 0x03, OCF 0x0035) */
    packet[1] = 0x0c;
    packet[2] = 5;      /* param len: num_handles + 1 * (handle, count) */
    packet[3] = 1;
    little_endian_store_16(packet, 4, handle);
    little_endian_store_16(packet, 6, count);
    return transport_send_packet(HCI_COMMAND_DATA_PACKET, packet, 8);
}

static void transport_return_dropped_acl_credit(void *context)
{
    (void)context;
    bool retry = false;
    for (;;)
    {
        uint16_t handle = 0U;
        uint32_t count = 0U;
        bool found = false;
        portENTER_CRITICAL(&s_drop_credit_mux);
        for (uint32_t i = 0U; i < HCI_DROP_CREDIT_SLOTS; ++i)
        {
            if (s_drop_credits[i].count > 0U)
            {
                handle = s_drop_credits[i].handle;
                count = s_drop_credits[i].count;
                found = true;
                break;
            }
        }
        if (!found)
        {
            s_drop_credit_scheduled = false;
        }
        portEXIT_CRITICAL(&s_drop_credit_mux);
        if (!found)
        {
            break;
        }

        const uint16_t chunk = (count > 0xFFFFU) ? 0xFFFFU : (uint16_t)count;
        const int rc = transport_send_host_completed_packets(handle, chunk);
        if (rc != 0)
        {
            log_error("return ACL credit failed rc=%d handle=0x%04x remaining=%u",
                      rc, (unsigned)handle, (unsigned)count);
            retry = true;
            break;
        }

        bool more = false;
        portENTER_CRITICAL(&s_drop_credit_mux);
        for (uint32_t i = 0U; i < HCI_DROP_CREDIT_SLOTS; ++i)
        {
            if (s_drop_credits[i].handle == handle && s_drop_credits[i].count > 0U)
            {
                s_drop_credits[i].count -= chunk;
                if (s_drop_credits[i].count == 0U)
                {
                    s_drop_credits[i].handle = 0U;
                }
                break;
            }
        }
        for (uint32_t i = 0U; i < HCI_DROP_CREDIT_SLOTS; ++i)
        {
            if (s_drop_credits[i].count > 0U)
            {
                more = true;
                break;
            }
        }
        if (!more)
        {
            s_drop_credit_scheduled = false;
        }
        portEXIT_CRITICAL(&s_drop_credit_mux);
        if (!more)
        {
            break;
        }
    }

    if (retry)
    {
        btstack_run_loop_remove_timer(&s_credit_retry_timer);
        btstack_run_loop_set_timer_handler(&s_credit_retry_timer,
                                           transport_credit_retry_handler);
        btstack_run_loop_set_timer(&s_credit_retry_timer, 10);
        btstack_run_loop_add_timer(&s_credit_retry_timer);
    }
}

static btstack_context_callback_registration_t drop_credit_callback_context = {
        .callback = transport_return_dropped_acl_credit,
        .context = NULL,
};

static void host_recv_note_dropped_acl(const uint8_t *data, uint16_t len)
{
    if (len < 4U || data[0] != HCI_ACL_DATA_PACKET)
    {
        return;
    }
    const uint16_t handle = (uint16_t)((data[1] | ((uint16_t)data[2] << 8)) & 0x0FFFU);
    /* HCI 连接句柄 0x0000 是合法值，不能把 0 当作“无连接”。只过滤
       保留范围（0x0F00+），避免把损坏包的 handle 计入 credit 表。 */
    if (handle > 0x0EFFU)
    {
        return;
    }
    bool schedule = false;
    portENTER_CRITICAL(&s_drop_credit_mux);
    uint32_t slot = HCI_DROP_CREDIT_SLOTS;
    for (uint32_t i = 0U; i < HCI_DROP_CREDIT_SLOTS; ++i)
    {
        if (s_drop_credits[i].count > 0U && s_drop_credits[i].handle == handle)
        {
            slot = i;
            break;
        }
    }
    if (slot == HCI_DROP_CREDIT_SLOTS)
    {
        for (uint32_t i = 0U; i < HCI_DROP_CREDIT_SLOTS; ++i)
        {
            if (s_drop_credits[i].count == 0U)
            {
                s_drop_credits[i].handle = handle;
                s_drop_credits[i].count = 0U;
                slot = i;
                break;
            }
        }
    }
    if (slot < HCI_DROP_CREDIT_SLOTS)
    {
        if (s_drop_credits[slot].count < 0xFFFF0000U)
        {
            ++s_drop_credits[slot].count;
        }
        if (!s_drop_credit_scheduled)
        {
            s_drop_credit_scheduled = true;
            schedule = true;
        }
    }
    portEXIT_CRITICAL(&s_drop_credit_mux);
    if (schedule)
    {
        btstack_run_loop_execute_on_main_thread(&drop_credit_callback_context);
    }
}

// never supposed to happen, just panic if it does happen anyway
static void panic_recv_called_from_isr(void) {
    btstack_assert(0);
    ULOG_LITE("host_recv_pkt_cb called from ISR!\n");
}

static void panic_sent_called_from_isr(void) {
    btstack_assert(0);
    ULOG_LITE("host_send_pkt_available_cb called from ISR!\n");
}

// VHCI callbacks, run from VHCI Task "BT Controller"

static void host_send_pkt_available_cb(void){

    if (xPortInIsrContext()) {
        panic_sent_called_from_isr();
        return;
    }

    btstack_run_loop_execute_on_main_thread(&packet_send_callback_context);
}

static int host_recv_pkt_cb(uint8_t *data, uint16_t len){

    if (xPortInIsrContext()){
        panic_recv_called_from_isr();
        return 0;
    }

    const uint32_t rx_max = (uint32_t)(sizeof(hci_packet_with_pre_buffer) - HCI_INCOMING_PRE_BUFFER_SIZE);
    if (len == 0U || len > rx_max){
        log_error("transport_recv_pkt_cb invalid packet len %u", len);
        return 0;
    }

    /* 统计 Number_Of_Completed_Packets(0x13) 归还的 ACL credit。
       data: [H4 type=0x04][event=0x13][plen][num_handles][handle(2),count(2)]... */
    if (len >= 8U && data[0] == HCI_EVENT_PACKET &&
        data[1] == HCI_EVENT_NUMBER_OF_COMPLETED_PACKETS){
        const uint8_t plen = data[2];
        const uint8_t num_handles = data[3];
        if (((uint32_t)plen + 3U) <= len &&
            ((uint32_t)num_handles * 4U + 4U) <= len){
            uint32_t completed = 0U;
            for (uint8_t i = 0U; i < num_handles; ++i){
                completed += little_endian_read_16(data, 6U + (uint32_t)i * 4U);
            }
            s_nocp_events++;
            s_nocp_packets += completed;
        }
    }

    xSemaphoreTake(ring_buffer_mutex, portMAX_DELAY);

    // check space: 2-byte length tag + payload
    const uint32_t need = (uint32_t)len + 2U;
    const bool is_acl = (len >= 1U && data[0] == HCI_ACL_DATA_PACKET);
    const uint32_t reserve = is_acl ? HCI_EVENT_RING_RESERVE : 0U;
    uint16_t space = btstack_ring_buffer_bytes_free(&hci_ringbuffer);
    if ((uint32_t)space < need + reserve){
        xSemaphoreGive(ring_buffer_mutex);
        if (is_acl){
            s_ring_drop_acl++;
            host_recv_note_dropped_acl(data, len);
        } else {
            s_ring_drop_event++;
            log_error("transport_recv_pkt_cb dropped event type 0x%02x len %u space %u",
                      (len >= 2U) ? data[1] : 0U, len, space);
        }
        {
            static uint32_t last_drop_trace_ms;
            const uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000LL);
            if (now_ms - last_drop_trace_ms >= 500U) {
                last_drop_trace_ms = now_ms;
                audio_trace_add(AUDIO_TRACE_SEND_FAIL, is_acl ? 0x0100U : 0x0200U,
                                is_acl ? s_ring_drop_acl : s_ring_drop_event,
                                (uint32_t)space);
            }
        }
        if (((s_ring_drop_acl + s_ring_drop_event) & 0x3FU) == 1U){
            ULOG_LITE("VHCI ring drop acl=%lu event=%lu\n",
                      (unsigned long)s_ring_drop_acl,
                      (unsigned long)s_ring_drop_event);
        }
        return 0;
    }

    // store size in ringbuffer
    uint8_t len_tag[2];
    little_endian_store_16(len_tag, 0, len);
    if (btstack_ring_buffer_write(&hci_ringbuffer, len_tag, sizeof(len_tag)) != 0){
        btstack_ring_buffer_reset(&hci_ringbuffer);
        xSemaphoreGive(ring_buffer_mutex);
        log_error("transport_recv_pkt_cb tag write failed");
        return 0;
    }

    // store in ringbuffer
    if (btstack_ring_buffer_write(&hci_ringbuffer, data, len) != 0){
        btstack_ring_buffer_reset(&hci_ringbuffer);
        xSemaphoreGive(ring_buffer_mutex);
        log_error("transport_recv_pkt_cb payload write failed");
        return 0;
    }

    xSemaphoreGive(ring_buffer_mutex);

    btstack_run_loop_execute_on_main_thread(&packet_receive_callback_context);
    return 0;
}

static const esp_vhci_host_callback_t vhci_host_cb = {
    .notify_host_send_available = host_send_pkt_available_cb,
    .notify_host_recv = host_recv_pkt_cb,
};

// run from main thread

static void transport_notify_packet_send(void *context){
    UNUSED(context);
    // notify upper stack that it might be possible to send again
    uint8_t event[] = { HCI_EVENT_TRANSPORT_PACKET_SENT, 0};
    transport_packet_handler(HCI_EVENT_PACKET, &event[0], sizeof(event));
}

static void transport_deliver_packets(void *context){
    UNUSED(context);
    const uint32_t rx_max = (uint32_t)(sizeof(hci_packet_with_pre_buffer) - HCI_INCOMING_PRE_BUFFER_SIZE);
    xSemaphoreTake(ring_buffer_mutex, portMAX_DELAY);
    while (btstack_ring_buffer_bytes_available(&hci_ringbuffer) >= 2U){
        uint32_t number_read = 0U;
        uint8_t len_tag[2] = {0U, 0U};
        btstack_ring_buffer_read(&hci_ringbuffer, len_tag, 2U, &number_read);
        if (number_read != 2U){
            break;
        }
        uint32_t len = little_endian_read_16(len_tag, 0);
        if (len < 1U || len > rx_max ||
            btstack_ring_buffer_bytes_available(&hci_ringbuffer) < len){
            log_error("transport_deliver_packets corrupt frame len %lu (avail %lu) -> reset ring",
                      (unsigned long)len,
                      (unsigned long)btstack_ring_buffer_bytes_available(&hci_ringbuffer));
            btstack_ring_buffer_reset(&hci_ringbuffer);
            break;
        }
        number_read = 0U;
        btstack_ring_buffer_read(&hci_ringbuffer, hci_receive_buffer, len, &number_read);
        if (number_read != len){
            log_error("transport_deliver_packets short read %lu/%lu -> reset ring",
                      (unsigned long)number_read, (unsigned long)len);
            btstack_ring_buffer_reset(&hci_ringbuffer);
            break;
        }
        xSemaphoreGive(ring_buffer_mutex);
        transport_packet_handler(hci_receive_buffer[0], &hci_receive_buffer[1], (uint16_t)(len - 1U));
        xSemaphoreTake(ring_buffer_mutex, portMAX_DELAY);
    }
    xSemaphoreGive(ring_buffer_mutex);
}


/**
 * init transport
 * @param transport_config
 */
static void transport_init(const void *transport_config){
    log_info("transport_init");
    ring_buffer_mutex = xSemaphoreCreateMutex();
}

uint32_t hci_transport_esp32_vhci_get_nocp_packets(void){
    return s_nocp_packets;
}

uint32_t hci_transport_esp32_vhci_get_nocp_events(void){
    return s_nocp_events;
}

uint32_t hci_transport_esp32_vhci_get_ring_drop_acl(void){
    return s_ring_drop_acl;
}

uint32_t hci_transport_esp32_vhci_get_ring_drop_event(void){
    return s_ring_drop_event;
}

/**
 * open transport connection
 */
static int bt_controller_initialized;
static int transport_open(void){
    esp_err_t ret;

#ifdef ENABLE_ESP32_VHCI_ASYNCHRONOUS
    log_info("transport_open: using asynchronous VHCI");
#else
    log_info("transport_open: using synchronous VHCI");
#endif

    btstack_ring_buffer_init(&hci_ringbuffer, hci_ringbuffer_storage, sizeof(hci_ringbuffer_storage));

    // http://esp-idf.readthedocs.io/en/latest/api-reference/bluetooth/controller_vhci.html (2017104)
    // - "esp_bt_controller_init: ... This function should be called only once, before any other BT functions are called."
    // - "esp_bt_controller_deinit" .. This function should be called only once, after any other BT functions are called. 
    //    This function is not whole completed, esp_bt_controller_init cannot called after this function."
    // -> esp_bt_controller_init can only be called once after boot
    if (!bt_controller_initialized){
        bt_controller_initialized = 1;


#if CONFIG_IDF_TARGET_ESP32
#ifndef ENABLE_CLASSIC
        //  LE-only on ESP32 - release memory used for classic mode
        ret = esp_bt_controller_mem_release(ESP_BT_MODE_CLASSIC_BT);
        if (ret) {
            log_error("Bluetooth controller release classic bt memory failed: %s", esp_err_to_name(ret));
            return -1;
        }
#endif
#endif

        esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
        bt_cfg.btdm.task_run_cpu = bt_core_mode_controller_core(bt_core_mode_load());
        ret = esp_bt_controller_init(&bt_cfg);
        if (ret) {
            log_error("transport: esp_bt_controller_init failed");
            return -1;
        }

    }

    {
        const int st = (int)esp_bt_controller_get_status();
        const int chk = esp_vhci_host_check_send_available() ? 1 : 0;
        uint8_t probe[4] = { HCI_COMMAND_DATA_PACKET, 0x03, 0x0c, 0x00 };
        const int rc = transport_send_packet(HCI_COMMAND_DATA_PACKET, &probe[1], 3);
        ULOG_LITE("VHCI_REPRO before_enable: status=%d check=%d transport_send_packet_rc=%d\n",
                  st, chk, rc);
        esp_vhci_host_send_packet(probe, sizeof(probe));
        ULOG_LITE("VHCI_REPRO before_enable: esp_vhci_host_send_packet(Reset) called, void return, status=%d check=%d (silently dropped)\n",
                  (int)esp_bt_controller_get_status(),
                  esp_vhci_host_check_send_available() ? 1 : 0);
    }

    // Enable LE mode by default
    esp_bt_mode_t bt_mode = ESP_BT_MODE_BLE;
#if CONFIG_BTDM_CTRL_MODE_BTDM
    bt_mode = ESP_BT_MODE_BTDM;
#elif CONFIG_BTDM_CTRL_MODE_BR_EDR_ONLY
    bt_mode = ESP_BT_MODE_CLASSIC_BT;
#endif

    ret = esp_bt_controller_enable(bt_mode);
    if (ret) {
        log_error("transport: esp_bt_controller_enable failed");
        return -1;
    }

#if CONFIG_BT_CTRL_BR_EDR_DYNAMIC_TX_PWR_EN
    /* 默认 ACL 功率范围是 -13..+4 dBm，控制器会按对端 LMP 请求下调。
       LDAC 高码率对链路余量敏感，这里把后续 ACL 默认功率锁到芯片
       支持的最大值；新连接生效。 */
    {
        int8_t tx_min_dbm = 0;
        int8_t tx_max_dbm = 0;
        esp_err_t range_err = esp_bredr_tx_power_range_get(&tx_min_dbm, &tx_max_dbm);
        if (range_err == ESP_OK) {
            ULOG_LITE("BR/EDR TX power range: %d..%d dBm\n", tx_min_dbm, tx_max_dbm);
            esp_err_t tx_err = esp_bredr_acl_dft_tx_power_range_set(tx_max_dbm, tx_max_dbm);
            ULOG_LITE("BR/EDR ACL TX power forced to %d dBm: %s\n",
                   tx_max_dbm, esp_err_to_name(tx_err));
        } else {
            ULOG_LITE("BR/EDR TX power range query failed: %s\n", esp_err_to_name(range_err));
        }
    }
#endif

    ULOG_LITE("VHCI_REPRO after_enable: status=%d check=%d\n",
              (int)esp_bt_controller_get_status(),
              esp_vhci_host_check_send_available() ? 1 : 0);
    esp_err_t reg_rc = esp_vhci_host_register_callback(&vhci_host_cb);
    ULOG_LITE("VHCI_REPRO register_callback rc=%d status=%d\n",
              (int)reg_rc, (int)esp_bt_controller_get_status());

    return 0;
}

/**
 * close transport connection
 */
static int transport_close(void){
    log_info("transport_close");

    // disable controller
    esp_bt_controller_disable();
    return 0;
}

/**
 * register packet handler for HCI packets: ACL, SCO, and Events
 */
static void transport_register_packet_handler(void (*handler)(uint8_t packet_type, uint8_t *packet, uint16_t size)){
    log_info("transport_register_packet_handler");
    transport_packet_handler = handler;
}

#ifdef ENABLE_ESP32_VHCI_ASYNCHRONOUS
static int transport_can_send_packet_now(uint8_t packet_type) {
    return esp_vhci_host_check_send_available();
}
#endif

static int transport_send_packet(uint8_t packet_type, uint8_t *packet, int size){
    /* S31 的 esp_vhci_host_check_send_available() 在 Controller 处于
       ENABLED 时返回 true（同步 VHCI，没有 notify_host_send_available）。
       此前在不可用时 vTaskDelay 循环等待 100 ms，会在 BTstack 任务里阻塞
       音频泵和定时器。这里改为快速失败：控制器未使能时直接返回错误，由
       BTstack 按硬件发送失败处理；正常播放路径不会进入等待。 */
    if (!esp_vhci_host_check_send_available()){
        atomic_fetch_add(&s_repro_check_false, 1);
        log_error("VHCI send unavailable, packet type 0x%02x size %d",
                  packet_type, size);
        return -1;
    }

    if (packet_type == HCI_ACL_DATA_PACKET) {
        atomic_fetch_add(&s_repro_acl_total, 1);
        int remaining = atomic_load(&s_repro_fail_acl);
        if (remaining > 0) {
            atomic_fetch_sub(&s_repro_fail_acl, 1);
            const uint32_t n = atomic_fetch_add(&s_repro_acl_failed, 1) + 1;
            if (n <= 64U) {
                const uint16_t handle = (uint16_t)((packet[0] | ((uint16_t)packet[1] << 8)) & 0x0FFFU);
                ULOG_LITE("VHCI_REPRO injected ACL send failure #%lu handle=0x%04x size=%d remaining=%d\n",
                          (unsigned long)n, (unsigned)handle, size, remaining - 1);
            }
            return -1;
        }
    }

    // store packet type before actual data and increase size
    size++;
    packet--;
    *packet = packet_type;

    // send packet
    esp_vhci_host_send_packet(packet, size);
    return 0;
}

static const hci_transport_t transport = {
    .name  = "esp32-vhci",
    .init  = &transport_init,
    .open  = &transport_open,
    .close = &transport_close,
    .register_packet_handler = &transport_register_packet_handler,
#ifdef ENABLE_ESP32_VHCI_ASYNCHRONOUS
    // asynchronous
    .can_send_packet_now = &transport_can_send_packet_now,
#else
    // synchronous <=> can_send_packet_now == NULL
#endif
    .send_packet = &transport_send_packet,
};

const hci_transport_t *hci_transport_esp32_vhci_get_instance(void){
    return &transport;
}
