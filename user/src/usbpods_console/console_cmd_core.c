#include "console_internal.h"
#include "console.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "btstack.h"
#include "device/bt/a2dp_engine.h"
#include "device/bt/btstack_avdtp_source.h"
#include "device/bt/codec/codec.h"
#include "device/usb/uac2.h"
#include "device/usb/usb_serial.h"
#include "service/system/cpu_stats.h"
#include "service/system/mem_stats.h"
#include "service/system/chip_temp.h"
#include "service/system/audio_trace.h"
#include "service/mode/input_mode.h"
#include "service/mode/bt_core_mode.h"
#include "service/settings/bt_volume.h"
#include "service/settings/pair_slots.h"
#include "service/settings/settings.h"
#include "service/settings/tx_power.h"
#include "device/bt/usbpods_asrc.h"

#include "esp_bt.h"
#include "esp_heap_caps.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "nvs.h"

static int console_hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return (int)(c - '0');
    if (c >= 'a' && c <= 'f') return (int)(c - 'a' + 10);
    if (c >= 'A' && c <= 'F') return (int)(c - 'A' + 10);
    return -1;
}

extern void hci_transport_esp32_vhci_s31_repro_set_fail_acl(int count);
extern void hci_transport_esp32_vhci_s31_repro_get_stats(int *remaining, uint32_t *acl_total,
                                                         uint32_t *acl_failed, uint32_t *check_false);
extern void a2dp_source_repro_btstack(void);

bool console_cmd_core(const char *line)
{
    if (strcmp(line, "trace clear") == 0)
    {
        audio_trace_clear();
        console_out("OK trace clear\r\n");
        return true;
    }

    if (strcmp(line, "mark") == 0)
    {
        audio_trace_add(AUDIO_TRACE_MARK, 0U, 0U, 0U);
        console_out("OK mark\r\n");
        return true;
    }

    if (strcmp(line, "trace") == 0 || strncmp(line, "trace ", 6U) == 0)
    {
        uint32_t want = 32U;
        if (line[5] == ' ')
        {
            want = (uint32_t)strtoul(line + 6, NULL, 10);
        }
        const uint32_t total = audio_trace_count();
        if (want == 0U || want > total)
        {
            want = total;
        }
        console_printf("TRACE_BEGIN total=%lu showing=%lu\r\n",
                       (unsigned long)total, (unsigned long)want);
        for (uint32_t i = total - want; i < total; ++i)
        {
            audio_trace_entry_t e = {0};
            if (!audio_trace_get(i, &e))
            {
                break;
            }
            console_printf("TRACE seq=%lu t=%lu ev=%s a=%u b=%lu c=%lu\r\n",
                           (unsigned long)e.seq, (unsigned long)e.t_ms,
                           audio_trace_name(e.ev), (unsigned)e.a,
                           (unsigned long)e.b, (unsigned long)e.c);
        }
        console_printf("TRACE_END total=%lu\r\n", (unsigned long)total);
        return true;
    }

    if (strcmp(line, "help") == 0)
    {
        console_show_menu();
        return true;
    }

    if (strcmp(line, "status") == 0)
    {
        char mac[18] = "--";
        const uint8_t *peer = a2dp_source_peer_addr();
        if (a2dp_source_con_handle() != HCI_CON_HANDLE_INVALID && peer != NULL)
        {
            snprintf(mac, sizeof(mac), "%02X:%02X:%02X:%02X:%02X:%02X",
                     peer[0], peer[1], peer[2], peer[3], peer[4], peer[5]);
        }
#ifdef HAVE_LDAC
        int ldac_live = codec_ldac_live_kbps();
        const int ldac_mode = codec_ldac_setting_kbps();
#else
        const int ldac_live = 0;
        const int ldac_mode = 0;
#endif
        console_printf("status: connected=%d handle=0x%04x slot=%u mac=%s codec=%u vol=%u volpct=%u ldac=%d ldac_mode=%d stream=%d playing=%d\r\n",
                       get_a2dp_connected_flag() ? 1 : 0,
                       a2dp_source_con_handle(),
                       (unsigned)pair_slots_cur(),
                       mac,
                       (unsigned)(get_a2dp_connected_flag() ? get_cur_codec() : 0U),
                       (unsigned)get_bt_volume(),
                       (unsigned)get_bt_volume_pct(),
                       ldac_live,
                       ldac_mode,
                       check_is_streaming() ? 1 : 0,
                       a2dp_source_is_playing() ? 1 : 0);
        return true;
    }

    if (strncmp(line, "usbfmt", 6) == 0)
    {
        unsigned rate = 0U, bits = 0U;
        char extra = '\0';
        if (sscanf(line + 6, "%u %u %c", &rate, &bits, &extra) != 2 ||
            (bits != 16U && bits != 24U))
        {
            console_out("ERR usbfmt\r\n");
            return true;
        }
        if (!usb_audio_request_format((uint32_t)rate, (uint8_t)bits))
        {
            console_out("ERR usbfmt (unsupported rate/bit)\r\n");
            return true;
        }
        console_printf("OK usbfmt %u %u (host TUI applies)\r\n", rate, bits);
        return true;
    }

    if (strncmp(line, "pkt ", 4) == 0)
    {
        if (a2dp_source_con_handle() == HCI_CON_HANDLE_INVALID)
        {
            console_out("ERR no link\r\n");
            return true;
        }
        uint16_t types = 0U;
        /* HCI Change_Connection_Packet_Type（EDR 位为禁止位 NO_xx，
           BR 位为允许位，合法掩码至少保留一个 BR 位）：
           0x230E = BR DM1 占位 + 仅 EDR2 5-slot (2-DH5)；
           0x130E = BR DM1 占位 + 仅 EDR3 5-slot (3-DH5)；
           0x030E = BR DM1 占位 + 2-DH5/3-DH5；
           0xCC18 = 全部 BR + 全部 EDR（远端支持 EDR3 才接受）。 */
        if (strcmp(line + 4, "2dh5") == 0)      types = 0x230EU;
        else if (strcmp(line + 4, "3dh5") == 0) types = 0x130EU;
        else if (strcmp(line + 4, "edr5") == 0) types = 0x030EU;
        else if (strcmp(line + 4, "all") == 0)  types = 0xCC18U;
        else
        {
            console_out("ERR pkt\r\n");
            return true;
        }
        if (!a2dp_source_console_pkt(types))
        {
            console_out("ERR pkt\r\n");
            return true;
        }
        console_printf("OK pkt 0x%04x\r\n", (unsigned)types);
        return true;
    }

    if (strcmp(line, "afh") == 0 || strncmp(line, "afh ", 4) == 0)
    {
        uint8_t map[10] = {0};
        uint8_t status = 0xFFU;
        bool sent = false;
        uint8_t rf[8] = {0};
        bool rv = false;
        a2dp_source_get_afh_info(map, &status, &sent, rf, &rv);
        if (line[3] == '\0')
        {
            char hex[21];
            for (int i = 0; i < 10; ++i)
            {
                snprintf(&hex[i * 2], 3, "%02x", (unsigned)map[i]);
            }
            hex[20] = '\0';
            char out[160];
            if (rv)
            {
                snprintf(out, sizeof(out),
                         "afh: map=%s sent=%d status=0x%02x "
                         "remote_afh_cap=%u remote_afh_class=%u\r\n",
                         hex, sent ? 1 : 0, (unsigned)status,
                         (rf[4] & 0x08U) ? 1U : 0U,
                         (rf[4] & 0x10U) ? 1U : 0U);
            }
            else
            {
                snprintf(out, sizeof(out),
                         "afh: map=%s sent=%d status=0x%02x remote=unknown\r\n",
                         hex, sent ? 1 : 0, (unsigned)status);
            }
            console_out(out);
            return true;
        }
        const char *arg = line + 4;
        if (strcmp(arg, "all") == 0 || strcmp(arg, "reset") == 0)
        {
            for (int i = 0; i < 9; ++i) map[i] = 0xFFU;
            map[9] = 0x7FU;
        }
        else if (strncmp(arg, "set ", 4) == 0)
        {
            const char *hex = arg + 4;
            if (strlen(hex) != 20U)
            {
                console_out("ERR afh hex\r\n");
                return true;
            }
            unsigned bits = 0U;
            for (int i = 0; i < 20; ++i)
            {
                const int nib = console_hex_nibble(hex[i]);
                if (nib < 0)
                {
                    console_out("ERR afh hex\r\n");
                    return true;
                }
                if ((i & 1) == 0)
                {
                    map[i / 2] = (uint8_t)((unsigned)nib << 4);
                }
                else
                {
                    map[i / 2] = (uint8_t)(map[i / 2] | (uint8_t)nib);
                }
            }
            if ((map[9] & 0x80U) != 0U)
            {
                console_out("ERR afh reserved bit\r\n");
                return true;
            }
            for (int i = 0; i < 79; ++i)
            {
                if ((map[i / 8] & (1U << (i % 8))) != 0U)
                {
                    ++bits;
                }
            }
            if (bits < 20U)
            {
                console_out("ERR afh <20 channels\r\n");
                return true;
            }
        }
        else
        {
            console_out("ERR afh usage\r\n");
            return true;
        }
        /* ESP32-S31 Controller 在有 ACL 连接时对 0x0C3F 返回
           0x0C Command Disallowed；先给出明确提示，避免误以为已生效。 */
        if (a2dp_source_con_handle() != HCI_CON_HANDLE_INVALID)
        {
            console_out("ERR afh link active\r\n");
            return true;
        }
        if (!a2dp_source_console_afh_set(map))
        {
            console_out("ERR afh busy\r\n");
            return true;
        }
        console_out("OK afh\r\n");
        return true;
    }

    if (strncmp(line, "vhcifail", 8U) == 0)
    {
        if (line[8] != ' ')
        {
            console_out("ERR vhcifail\r\n");
            return true;
        }
        long count = 0;
        if (!console_parse_int(line + 9, 0L, 100000L, &count))
        {
            console_out("ERR vhcifail\r\n");
            return true;
        }
        hci_transport_esp32_vhci_s31_repro_set_fail_acl((int)count);
        console_printf("OK vhcifail %ld\r\n", count);
        return true;
    }

    if (strcmp(line, "vhcistat") == 0)
    {
        int remaining = 0;
        uint32_t acl_total = 0U, acl_failed = 0U, check_false = 0U;
        hci_transport_esp32_vhci_s31_repro_get_stats(&remaining, &acl_total, &acl_failed, &check_false);
        console_printf("vhcistat: status=%d check=%d fail_remaining=%d acl_total=%lu acl_failed=%lu check_false=%lu\r\n",
                       (int)esp_bt_controller_get_status(),
                       esp_vhci_host_check_send_available() ? 1 : 0,
                       remaining, (unsigned long)acl_total,
                       (unsigned long)acl_failed, (unsigned long)check_false);
        return true;
    }

    if (strcmp(line, "bterrortest") == 0)
    {
        a2dp_source_repro_btstack();
        console_out("OK bterrortest\r\n");
        return true;
    }

    if (strcmp(line, "btinfo") == 0)
    {
        console_printf("btinfo: acl_max=%u usable_types=0x%04x\n",
                       (unsigned)hci_max_acl_data_packet_length(),
                       (unsigned)hci_usable_acl_packet_types());
        return true;
    }

    if (strcmp(line, "rssi") == 0)
    {
        a2dp_source_read_rssi();
        console_out("OK rssi\r\n");
        return true;
    }

    if (strcmp(line, "stats") == 0)
    {
        console_printf("stats: tx_pkts=%lu push_drops=%lu send_fails=%lu\r\n",
                       (unsigned long)a2dp_source_tx_packets(),
                       (unsigned long)a2dp_source_push_drops(),
                       (unsigned long)a2dp_source_send_failures());
        return true;
    }

    if (strcmp(line, "asrcstat") == 0)
    {
        uint32_t in_frames = 0U, out_frames = 0U, dropped = 0U, errors = 0U;
        usbpods_asrc_get_stats(&in_frames, &out_frames, &dropped, &errors);
        console_printf("asrcstat: in=%lu out=%lu drops=%lu errors=%lu\r\n",
                       (unsigned long)in_frames, (unsigned long)out_frames,
                       (unsigned long)dropped, (unsigned long)errors);
        return true;
    }

    if (strncmp(line, "btmode", 6U) == 0)
    {
        const bt_core_mode_t cur = bt_core_mode_load();
        if (line[6] == '\0')
        {
            console_printf("BTMODE %s controller_core=%u btstack_core=%u\r\n",
                           bt_core_mode_name(cur),
                           (unsigned)bt_core_mode_controller_core(cur),
                           (unsigned)bt_core_mode_btstack_core(cur));
            return true;
        }
        if (line[6] == ' ')
        {
            bt_core_mode_t want;
            if (!bt_core_mode_parse(line + 7, &want))
            {
                console_out("ERR btmode unified\r\n");
                return true;
            }
            /* 统一布局：旧 normal/lhdc-high 都映射到同一套核心分配，
               不需要保存 NVS，也不需要重启。 */
            console_printf("OK btmode %s (no reboot)\r\n",
                           bt_core_mode_name(want));
            return true;
        }
    }

    if (strncmp(line, "mode", 4U) == 0)
    {
        const input_mode_t cur = input_mode_load();
        if (line[4] == '\0')
        {
            console_printf("MODE %s i2s_available=%u\r\n",
                           input_mode_name(cur),
                           (unsigned)(input_mode_i2s_available() ? 1U : 0U));
            return true;
        }
        if (line[4] == ' ')
        {
            input_mode_t want;
            if (!input_mode_parse(line + 5, &want))
            {
                console_out("ERR mode usb|i2s\r\n");
                return true;
            }
            if (want == INPUT_MODE_I2S_UART && !input_mode_i2s_available())
            {
                console_out("ERR i2s backend not enabled\r\n");
                return true;
            }
            if (!input_mode_save(want))
            {
                console_out("ERR mode save\r\n");
                return true;
            }
            console_printf("OK mode %s, rebooting\r\n", input_mode_name(want));
            vTaskDelay(pdMS_TO_TICKS(150));
            bt_volume_flush();
            pair_slots_flush();
            (void)tx_power_flush();
            (void)settings_flush();
            esp_restart();
        }
    }

    if (strcmp(line, "tasks") == 0)
    {
        console_print_tasks();
        return true;
    }

    if (strcmp(line, "rates") == 0)
    {
        /* 固定 1 秒窗口在固件内采样，避免主机查询延迟把速率算错。 */
        uint32_t rx0 = 0U, rxp0 = 0U;
        uint32_t tx0 = a2dp_source_tx_packets();
        uint32_t drop0 = a2dp_source_push_drops();
        uint32_t fail0 = a2dp_source_send_failures();
        a2dp_source_tx_diag_t diag0 = {0}, diag1 = {0};
        a2dp_source_get_tx_diag(&diag0);
        usb_audio_get_rx_stats(&rx0, &rxp0);
        const int64_t t0 = esp_timer_get_time();
        vTaskDelay(pdMS_TO_TICKS(1000));
        const int64_t t1 = esp_timer_get_time();
        uint32_t rx1 = 0U, rxp1 = 0U;
        usb_audio_get_rx_stats(&rx1, &rxp1);
        const uint32_t tx1 = a2dp_source_tx_packets();
        const uint32_t drop1 = a2dp_source_push_drops();
        const uint32_t fail1 = a2dp_source_send_failures();
        a2dp_source_get_tx_diag(&diag1);
        /* 先组装完整一行再一次写入；分多次 console_printf 会被 CPU1
           的异步 EVT 行插进中间，破坏 rates 文本与 UI 解析。 */
        char linebuf[400];
        int used = snprintf(linebuf, sizeof(linebuf),
                            "rates: ms=%u rx_bytes=%lu rx_pkts=%lu tx_pkts=%lu "
                            "push_drops=%lu send_fails=%lu slot_ready=%u "
                            "nocp_pkts=%lu nocp_evt=%lu can_evt=%lu "
                            "ring_acl=%lu ring_evt=%lu",
                            (unsigned)((t1 - t0) / 1000),
                            (unsigned long)(rx1 - rx0),
                            (unsigned long)(rxp1 - rxp0),
                            (unsigned long)(tx1 - tx0),
                            (unsigned long)(drop1 - drop0),
                            (unsigned long)(fail1 - fail0),
                            (unsigned)audio_slot_ready_count(),
                            (unsigned long)(diag1.nocp_packets - diag0.nocp_packets),
                            (unsigned long)(diag1.nocp_events - diag0.nocp_events),
                            (unsigned long)(diag1.can_send_events - diag0.can_send_events),
                            (unsigned long)(diag1.ring_drop_acl - diag0.ring_drop_acl),
                            (unsigned long)(diag1.ring_drop_event - diag0.ring_drop_event));
#ifdef HAVE_LHDC
        if (used > 0 && (size_t)used < sizeof(linebuf) &&
            get_cur_codec() == CODEC_ID_LHDC)
        {
            uint32_t enc_calls = 0U, enc_avg = 0U, enc_max = 0U;
            uint32_t over45 = 0U, over5 = 0U;
            codec_lhdc_get_encode_stats(&enc_calls, &enc_avg, &enc_max,
                                        &over45, &over5);
            const int n = snprintf(linebuf + used,
                                   sizeof(linebuf) - 2U - (size_t)used,
                                   " enc_avg_us=%lu enc_max_us=%lu enc_over4_5=%lu "
                                   "enc_over5=%lu pktq=%u",
                                   (unsigned long)enc_avg, (unsigned long)enc_max,
                                   (unsigned long)over45, (unsigned long)over5,
                                   (unsigned)codec_lhdc_pktq_depth());
            if (n > 0)
            {
                used += n;
                if ((size_t)used >= sizeof(linebuf) - 2U)
                {
                    used = (int)sizeof(linebuf) - 3U;
                }
            }
        }
#endif
        if (used > 0 && (size_t)used + 2U < sizeof(linebuf))
        {
            if ((size_t)used >= sizeof(linebuf) - 2U)
            {
                used = (int)(sizeof(linebuf) - 3U);
            }
            linebuf[used++] = '\r';
            linebuf[used++] = '\n';
            linebuf[used] = '\0';
            console_out(linebuf);
        }
        return true;
    }

    if (strcmp(line, "metrics") == 0)
    {
        uint32_t usb_rate = 0U;
        uint8_t  usb_bits = 0U;
        uint8_t  usb_ch = 0U;
        usb_audio_get_format(&usb_rate, &usb_bits, &usb_ch);

        const uint8_t codec = get_cur_codec();
        const int codec_rate = a2dp_source_current_sample_rate();
        int kbps = 0;
#ifdef HAVE_LDAC
        if (codec == CODEC_ID_LDAC)
        {
            kbps = codec_ldac_live_kbps();
        }
        const int ldac_mode = codec_ldac_setting_kbps();
#else
        const int ldac_mode = 0;
#endif
#ifdef HAVE_AAC_FDK
        if (codec == CODEC_ID_AAC)
        {
            kbps = codec_aac_live_kbps();
        }
#endif
#ifdef HAVE_LHDC
        if (codec == CODEC_ID_LHDC)
        {
            kbps = codec_lhdc_live_kbps();
        }
#endif
#ifdef HAVE_AACELD
        if (codec == CODEC_ID_AACELD)
        {
            kbps = codec_aaceld_live_kbps();
        }
#endif
        char txpwr[10];
        if (tx_power_is_auto())
        {
            snprintf(txpwr, sizeof(txpwr), "auto");
        }
        else
        {
            snprintf(txpwr, sizeof(txpwr), "%d", (int)tx_power_dbm());
        }
        const size_t int_total = heap_caps_get_total_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        const size_t int_free  = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        const size_t int_large = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        const size_t ps_total  = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
        const size_t ps_free   = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
        uint32_t req_rate = 0U;
        uint8_t  req_bits = 0U;
        usb_audio_get_requested_format(&req_rate, &req_bits);
        uint32_t rx_bytes = 0U;
        uint32_t rx_pkts = 0U;
        usb_audio_get_rx_stats(&rx_bytes, &rx_pkts);
        int16_t chip_temp_c = -128;
        if (!chip_temp_get_celsius(&chip_temp_c))
        {
            chip_temp_c = -128;
        }
        console_printf("metrics: cpu0=%u cpu1=%u temp_c=%d usb_rate=%lu usb_bits=%u usb_ch=%u codec=%u codec_rate=%d codec_bits=%u kbps=%d ldac_mode=%d sbc_bp=%d txpwr=%s req_rate=%lu req_bits=%u rx_bytes=%lu rx_pkts=%lu slot_ready=%u\r\n",
                       (unsigned)cpu_stats_core0(),
                       (unsigned)cpu_stats_core1(),
                       (int)chip_temp_c,
                       (unsigned long)usb_rate,
                       (unsigned)usb_bits,
                       (unsigned)usb_ch,
                       (unsigned)codec,
                       codec_rate,
                       (unsigned)a2dp_source_current_bits(),
                       kbps,
                       ldac_mode,
                       codec_sbc_bitpool(),
                       txpwr,
                       (unsigned long)req_rate,
                       (unsigned)req_bits,
                       (unsigned long)rx_bytes,
                       (unsigned long)rx_pkts,
                       (unsigned)audio_slot_ready_count());
        console_printf("MEM ram_used=%u ram_total=%u ram_largest=%u ps_used=%u ps_total=%u\r\n",
                       (unsigned)(int_total - int_free), (unsigned)int_total,
                       (unsigned)int_large,
                       (unsigned)(ps_total - ps_free), (unsigned)ps_total);

        /* Extended memory map. IRAM is part of the same 512 KiB SRAM as
           the DRAM heap; sram_used/iram_used must not be added by the UI. */
        mem_stats_t ms = {0};
        mem_stats_get(&ms);
        console_printf("MEM2 sram_phys=%lu sram_app=%lu sram_static=%lu "
                       "sram_heap_used=%lu sram_heap_total=%lu "
                       "sram_free=%lu sram_largest=%lu sram_min=%lu slot_arena=%lu\r\n",
                       (unsigned long)ms.sram_phys,
                       (unsigned long)ms.sram_app,
                       (unsigned long)ms.sram_static,
                       (unsigned long)ms.sram_heap_used,
                       (unsigned long)ms.sram_heap_total,
                       (unsigned long)ms.sram_heap_free,
                       (unsigned long)ms.sram_heap_largest,
                       (unsigned long)ms.sram_heap_min_free,
                       (unsigned long)audio_slot_arena_bytes());
        console_printf("IRAM used=%lu total=%lu text=%lu data=%lu\r\n",
                       (unsigned long)ms.iram_used,
                       (unsigned long)ms.iram_total,
                       (unsigned long)ms.iram_text,
                       (unsigned long)ms.iram_data);
        console_printf("PSRAM used=%lu total=%lu free=%lu largest=%lu phys=%lu\r\n",
                       (unsigned long)ms.psram_used,
                       (unsigned long)ms.psram_total,
                       (unsigned long)ms.psram_free,
                       (unsigned long)ms.psram_largest,
                       (unsigned long)ms.psram_phys);
        return true;
    }

#ifdef HAVE_LHDC
    if (strncmp(line, "lhdcbench", 9) == 0)
    {
        uint32_t rate = 96000U, bits = 24U, inx = 5U;
        const char *arg = line + 9;
        if (arg[0] == ' ')
        {
            char extra = '\0';
            if (sscanf(arg, "%lu %lu %lu %c", (unsigned long *)&rate,
                       (unsigned long *)&bits, (unsigned long *)&inx, &extra) != 3)
            {
                console_out("ERR lhdcbench rate bits index\r\n");
                return true;
            }
        }
        else if (arg[0] != '\0')
        {
            console_out("ERR lhdcbench rate bits index\r\n");
            return true;
        }
        if (bits > 24U || inx > 8U ||
            (rate != 44100U && rate != 48000U && rate != 96000U) ||
            (bits != 16U && bits != 24U) ||
            !codec_lhdc_bench(rate, (uint8_t)bits, (uint8_t)inx))
        {
            console_out("ERR lhdcbench\r\n");
            return true;
        }
        console_out("OK lhdcbench\r\n");
        return true;
    }
#endif

    if (strcmp(line, "store") == 0)
    {
        nvs_stats_t stats = {0};
        size_t used_entries = 0U;
        nvs_handle_t h;

        if (nvs_get_stats(NULL, &stats) != ESP_OK)
        {
            console_out("ERR store\r\n");
            return true;
        }
        if (nvs_open("usbpods", NVS_READONLY, &h) == ESP_OK)
        {
            (void)nvs_get_used_entry_count(h, &used_entries);
            nvs_close(h);
        }
        console_printf("STORE nvs_used=%u nvs_free=%u nvs_total=%u entries=%u slots=%u linkkeys_est=%u\r\n",
                       (unsigned)stats.used_entries,
                       (unsigned)stats.free_entries,
                       (unsigned)stats.total_entries,
                       (unsigned)used_entries,
                       (unsigned)pair_slots_blob_size(),
                       (unsigned)(pair_slots_count() * 67U));
        return true;
    }

    if (strcmp(line, "slots") == 0)
    {
        for (uint8_t i = 1U; i <= PAIR_SLOT_COUNT; ++i)
        {
            pair_slot_t ps;
            if (pair_slots_get(i, &ps))
            {
                char caps[40];
                codec_caps_text(pair_slots_caps_get(i), caps, sizeof(caps));
                console_printf("SLOT %u used=1 cur=%u mac=%02X:%02X:%02X:%02X:%02X:%02X caps=%s name=%s\r\n",
                               (unsigned)i,
                               (pair_slots_cur() == i) ? 1U : 0U,
                               ps.mac[0], ps.mac[1], ps.mac[2],
                               ps.mac[3], ps.mac[4], ps.mac[5],
                               caps, ps.name);
            }
            else
            {
                console_printf("SLOT %u used=0 cur=%u mac=-- caps=-- name=\r\n",
                               (unsigned)i,
                               (pair_slots_cur() == i) ? 1U : 0U);
            }
        }
        return true;
    }

    if (strcmp(line, "list") == 0)
    {
        /* saved[] 会在 BTstack 任务的 settings_saved_add/remove 中 memmove，
           先在锁内拷贝快照，再在锁外打印。 */
        struct {
            uint8_t mac[6];
            char    name[SETTINGS_SAVED_NAME_LEN];
        } rows[SETTINGS_SAVED_N];
        uint8_t count = 0U;
        settings_lock();
        user_settings_t *cfg = settings();
        for (uint8_t i = 0U; i < SETTINGS_SAVED_N; ++i)
        {
            const uint8_t *mac = cfg->saved[i].mac;
            if ((mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) == 0U)
            {
                break;
            }
            memcpy(rows[count].mac, mac, 6U);
            memcpy(rows[count].name, cfg->saved[i].name, sizeof(rows[count].name));
            rows[count].name[sizeof(rows[count].name) - 1U] = '\0';
            ++count;
        }
        settings_unlock();
        for (uint8_t i = 0U; i < count; ++i)
        {
            const uint8_t *mac = rows[i].mac;
            console_printf("%u: %02X:%02X:%02X:%02X:%02X:%02X %s\r\n",
                           (unsigned)(i + 1U),
                           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
                           rows[i].name);
        }
        if (count == 0U)
        {
            console_out("list: empty\r\n");
        }
        return true;
    }


    return false;
}
