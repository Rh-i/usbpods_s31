#include "console_internal.h"
#include "console.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "btstack.h"
#include "device/bt/btstack_avdtp_source.h"
#include "device/bt/codec/codec.h"
#include "device/usb/uac2.h"
#include "device/usb/usb_serial.h"
#include "service/system/cpu_stats.h"
#include "service/mode/input_mode.h"
#include "service/mode/bt_core_mode.h"
#include "service/settings/bt_volume.h"
#include "service/settings/pair_slots.h"
#include "service/settings/settings.h"
#include "service/settings/tx_power.h"

#include "esp_heap_caps.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "nvs.h"

bool console_cmd_slots(const char *line)
{
    if (strncmp(line, "forget ", 7) == 0)
    {
        const char *arg = line + 7;
        char *end = NULL;
        const unsigned long slot = strtoul(arg, &end, 10);
        pair_slot_t ps;
        if (end != arg && *end == '\0' &&
            slot >= 1U && slot <= PAIR_SLOT_COUNT)
        {
            if (!pair_slots_get((uint8_t)slot, &ps))
            {
                console_out("ERR slot\r\n");
                return true;
            }
            a2dp_source_forget_slot((uint8_t)slot);
            console_printf("OK forget %lu\r\n", slot);
            return true;
        }

        uint8_t mac[6];
        if (!parse_mac(arg, mac))
        {
            console_out("ERR mac\r\n");
            return true;
        }
        a2dp_source_forget_addr(mac);
        console_out("OK forget\r\n");
        return true;
    }

    if (strcmp(line, "codec") == 0)
    {
        console_printf("CODEC SBC on -\r\n");
        console_printf("CODEC AAC-ELD %s -\r\n",
                       codec_enabled(CODEC_ID_AACELD) ? "on" : "off");
        console_printf("CODEC AAC %s -\r\n",
                       codec_enabled(CODEC_ID_AAC) ? "on" : "off");
        const int ldac_mode = codec_ldac_setting_kbps();
        char ldac_text[12];
        if (ldac_mode == 0)
        {
            snprintf(ldac_text, sizeof(ldac_text), "auto");
        }
        else
        {
            snprintf(ldac_text, sizeof(ldac_text), "%d", ldac_mode);
        }
        console_printf("CODEC LDAC %s %s\r\n",
                       codec_enabled(CODEC_ID_LDAC) ? "on" : "off", ldac_text);
        const int lhdc_mode = codec_lhdc_setting_mode_kbps();
        char lhdc_text[12];
        if (lhdc_mode == 0)
        {
            snprintf(lhdc_text, sizeof(lhdc_text), "auto");
        }
        else
        {
            snprintf(lhdc_text, sizeof(lhdc_text), "%d", lhdc_mode);
        }
        console_printf("CODEC LHDC %s %s\r\n",
                       codec_enabled(CODEC_ID_LHDC) ? "on" : "off", lhdc_text);
        return true;
    }

    if (strncmp(line, "codec ", 6) == 0)
    {
        const char *arg = line + 6;
        if (strcmp(arg, "aac on") == 0)
        {
            a2dp_source_set_aac_enabled(true);
            console_out("OK codec aac on\r\n");
        }
        else if (strcmp(arg, "aac off") == 0)
        {
            a2dp_source_set_aac_enabled(false);
            console_out("OK codec aac off\r\n");
        }
        else if (strcmp(arg, "aac-eld on") == 0)
        {
            a2dp_source_set_aaceld_enabled(true);
            console_out("OK codec aac-eld on\r\n");
        }
        else if (strcmp(arg, "aac-eld off") == 0)
        {
            a2dp_source_set_aaceld_enabled(false);
            console_out("OK codec aac-eld off\r\n");
        }
        else if (strcmp(arg, "ldac on") == 0)
        {
            a2dp_source_set_ldac_enabled(true);
            console_out("OK codec ldac on\r\n");
        }
        else if (strcmp(arg, "ldac off") == 0)
        {
            a2dp_source_set_ldac_enabled(false);
            console_out("OK codec ldac off\r\n");
        }
        else if (strcmp(arg, "lhdc on") == 0)
        {
            a2dp_source_set_lhdc_enabled(true);
            console_out("OK codec lhdc on\r\n");
        }
        else if (strcmp(arg, "lhdc off") == 0)
        {
            a2dp_source_set_lhdc_enabled(false);
            console_out("OK codec lhdc off\r\n");
        }
        else
        {
            console_out("ERR codec\r\n");
        }
        return true;
    }

    if (strncmp(line, "ldac ", 5) == 0)
    {
        const char *arg = line + 5;
        long kbps = 0L;
        if (strcmp(arg, "auto") != 0)
        {
            if (!console_parse_int(arg, 0L, 990L, &kbps) ||
                (kbps != 330L && kbps != 660L && kbps != 990L))
            {
                console_out("ERR ldac\r\n");
                return true;
            }
        }
        a2dp_source_set_ldac_quality((uint16_t)kbps);
        if (kbps == 0)
        {
            console_out("OK ldac auto\r\n");
        }
        else
        {
            console_printf("OK ldac %ld\r\n", kbps);
        }
        return true;
    }

    if (strncmp(line, "lhdc ", 5) == 0)
    {
        const char *arg = line + 5;
        long kbps = 0L;
        if (strcmp(arg, "auto") != 0)
        {
            if (!console_parse_int(arg, 0L, 1000L, &kbps) ||
                (kbps != 256L && kbps != 400L && kbps != 500L &&
                 kbps != 900L && kbps != 1000L))
            {
                console_out("ERR lhdc\r\n");
                return true;
            }
        }
        if (!a2dp_source_set_lhdc_bitrate((uint16_t)kbps))
        {
            console_out("ERR lhdc\r\n");
            return true;
        }
        if (kbps == 0)
        {
            console_out("OK lhdc auto\r\n");
        }
        else
        {
            console_printf("OK lhdc %ld\r\n", kbps);
        }
        return true;
    }

    if (strcmp(line, "scan") == 0)
    {
        a2dp_source_scan_manual();
        console_out("OK scan\r\n");
        return true;
    }

    if (strncmp(line, "connect ", 8) == 0)
    {
        const char *arg = line + 8;
        char *end = NULL;
        const unsigned long slot = strtoul(arg, &end, 10);
        pair_slot_t ps;
        if (end == arg || *end != '\0' ||
            slot < 1U || slot > PAIR_SLOT_COUNT ||
            !pair_slots_get((uint8_t)slot, &ps))
        {
            console_out("ERR slot\r\n");
            return true;
        }
        a2dp_source_connect_slot((uint8_t)slot);
        console_printf("OK connect %lu\r\n", slot);
        return true;
    }

    if (strncmp(line, "pair ", 5) == 0)
    {
        const char *arg = line + 5;
        char *end = NULL;
        const unsigned long slot = strtoul(arg, &end, 10);

        /* 新格式：pair <slot> <mac> */
        if (end != arg && *end == ' ' &&
            slot >= 1U && slot <= PAIR_SLOT_COUNT)
        {
            uint8_t mac[6];
            if (!parse_mac(end + 1, mac))
            {
                console_out("ERR mac\r\n");
                return true;
            }
            a2dp_source_pair_slot((uint8_t)slot, mac);
            console_printf("OK pair %lu\r\n", slot);
            return true;
        }

        /* 旧格式：pair <mac> */
        uint8_t mac[6];
        if (!parse_mac(arg, mac))
        {
            console_out("ERR mac\r\n");
            return true;
        }
        if (a2dp_source_con_handle() != HCI_CON_HANDLE_INVALID)
        {
            console_out("ERR pair busy (disconnect first)\r\n");
            return true;
        }
        a2dp_source_connect_addr(mac);
        console_out("OK pair\r\n");
        return true;
    }

    if (strncmp(line, "slotcfg ", 8) == 0)
    {
        char *end = NULL;
        const unsigned long slot = strtoul(line + 8, &end, 10);
        if (end == line + 8 || (*end != '\0' && *end != ' ') ||
            slot < 1U || slot > PAIR_SLOT_COUNT)
        {
            console_out("ERR slotcfg\r\n");
            return true;
        }
        pair_slot_t ps;
        if (!pair_slots_get((uint8_t)slot, &ps))
        {
            console_out("ERR slot\r\n");
            return true;
        }
        pair_slot_audio_t cfg;
        (void)pair_slots_audio_get((uint8_t)slot, &cfg);

        const char *sub = end;
        while (*sub == ' ') ++sub;
        if (*sub == '\0')
        {
            char codecs[40], ldac[12], lhdc[12], lhz[12], lbits[8];
            char hz[12], bits[8], tx[12], lpkt[8], hpkt[8];
            slot_codec_text(cfg.codec_dis, codecs, sizeof(codecs));
            const int lk = slot_ldac_kbps(cfg.ldac_quality);
            const int hk = slot_lhdc_kbps(cfg.lhdc_rate);
            if (lk == 0) snprintf(ldac, sizeof(ldac), "auto");
            else snprintf(ldac, sizeof(ldac), "%d", lk);
            if (hk == 0) snprintf(lhdc, sizeof(lhdc), "auto");
            else snprintf(lhdc, sizeof(lhdc), "%d", hk);
            switch (cfg.ldac_hz)
            {
                case 1: snprintf(lhz, sizeof(lhz), "44100"); break;
                case 2: snprintf(lhz, sizeof(lhz), "48000"); break;
                case 3: snprintf(lhz, sizeof(lhz), "88200"); break;
                case 4: snprintf(lhz, sizeof(lhz), "96000"); break;
                default: snprintf(lhz, sizeof(lhz), "auto"); break;
            }
            switch (cfg.ldac_bits)
            {
                case 1: snprintf(lbits, sizeof(lbits), "16"); break;
                case 2: snprintf(lbits, sizeof(lbits), "24"); break;
                default: snprintf(lbits, sizeof(lbits), "auto"); break;
            }
            switch (cfg.lhdc_hz)
            {
                case 1: snprintf(hz, sizeof(hz), "44100"); break;
                case 2: snprintf(hz, sizeof(hz), "48000"); break;
                case 3: snprintf(hz, sizeof(hz), "96000"); break;
                default: snprintf(hz, sizeof(hz), "auto"); break;
            }
            switch (cfg.lhdc_bits)
            {
                case 1: snprintf(bits, sizeof(bits), "16"); break;
                case 2: snprintf(bits, sizeof(bits), "24"); break;
                default: snprintf(bits, sizeof(bits), "auto"); break;
            }
            if (cfg.tx_mode == 0U) snprintf(tx, sizeof(tx), "auto");
            else snprintf(tx, sizeof(tx), "%d", (int)cfg.tx_dbm);
            const char *lp = cfg.ldac_pkt == PAIR_PKT_2DH5 ? "2dh5" :
                             (cfg.ldac_pkt == PAIR_PKT_3DH5 ? "3dh5" : "auto");
            const char *hp = cfg.lhdc_pkt == PAIR_PKT_2DH5 ? "2dh5" :
                             (cfg.lhdc_pkt == PAIR_PKT_3DH5 ? "3dh5" : "auto");
            snprintf(lpkt, sizeof(lpkt), "%s", lp);
            snprintf(hpkt, sizeof(hpkt), "%s", hp);
            console_printf("SLOTCFG %lu codec_dis=%u codecs=%s ldac=%s "
                           "ldac_hz=%s ldac_bits=%s ldac_pkt=%s lhdc=%s "
                           "lhdc_hz=%s lhdc_bits=%s lhdc_pkt=%s tx=%s\r\n",
                           slot, (unsigned)cfg.codec_dis, codecs, ldac,
                           lhz, lbits, lpkt, lhdc, hz, bits, hpkt, tx);
            return true;
        }

        bool changed = false;
        bool apply_pkt_type = false;
        if (strncmp(sub, "codec ", 6) == 0)
        {
            char name[12] = {0}, state[8] = {0}, extra = '\0';
            if (sscanf(sub + 6, "%11s %7s %c", name, state, &extra) != 2)
            {
                console_out("ERR slotcfg codec\r\n");
                return true;
            }
            uint8_t id = 0xFFU;
            if (strcmp(name, "ldac") == 0) id = CODEC_ID_LDAC;
            else if (strcmp(name, "lhdc") == 0) id = CODEC_ID_LHDC;
            else if (strcmp(name, "aac-eld") == 0) id = CODEC_ID_AACELD;
            else if (strcmp(name, "aac") == 0) id = CODEC_ID_AAC;
            if (id == 0xFFU || (strcmp(state, "on") != 0 && strcmp(state, "off") != 0))
            {
                console_out("ERR slotcfg codec\r\n");
                return true;
            }
            const bool on = strcmp(state, "on") == 0;
            if (on) cfg.codec_dis &= (uint8_t)~(1U << id);
            else    cfg.codec_dis |= (uint8_t)(1U << id);
            if (pair_slots_cur() == (uint8_t)slot)
            {
                if (id == CODEC_ID_LDAC) a2dp_source_set_ldac_enabled(on);
                else if (id == CODEC_ID_LHDC) a2dp_source_set_lhdc_enabled(on);
                else if (id == CODEC_ID_AACELD) a2dp_source_set_aaceld_enabled(on);
                else a2dp_source_set_aac_enabled(on);
            }
            changed = true;
        }
        else if (strncmp(sub, "ldac ", 5) == 0)
        {
            const char *v = sub + 5;
            long kbps = 0L;
            if (strcmp(v, "auto") != 0)
            {
                if (!console_parse_int(v, 0L, 990L, &kbps) ||
                    (kbps != 330L && kbps != 660L && kbps != 990L))
                {
                    console_out("ERR slotcfg ldac\r\n");
                    return true;
                }
            }
            cfg.ldac_quality = (kbps == 0) ? 4U : (kbps == 330 ? 1U :
                               (kbps == 990 ? 3U : 2U));
            if (pair_slots_cur() == (uint8_t)slot)
            {
                a2dp_source_set_ldac_quality((uint16_t)kbps);
            }
            changed = true;
        }
        else if (strncmp(sub, "ldac_hz ", 8) == 0)
        {
            const char *v = sub + 8;
            if (strcmp(v, "auto") == 0) cfg.ldac_hz = 0U;
            else if (strcmp(v, "44100") == 0) cfg.ldac_hz = 1U;
            else if (strcmp(v, "48000") == 0) cfg.ldac_hz = 2U;
            else if (strcmp(v, "88200") == 0) cfg.ldac_hz = 3U;
            else if (strcmp(v, "96000") == 0) cfg.ldac_hz = 4U;
            else
            {
                console_out("ERR slotcfg ldac_hz\r\n");
                return true;
            }
            changed = true;
        }
        else if (strncmp(sub, "ldac_bits ", 10) == 0)
        {
            const char *v = sub + 10;
            if (strcmp(v, "auto") == 0) cfg.ldac_bits = 0U;
            else if (strcmp(v, "16") == 0) cfg.ldac_bits = 1U;
            else if (strcmp(v, "24") == 0) cfg.ldac_bits = 2U;
            else
            {
                console_out("ERR slotcfg ldac_bits\r\n");
                return true;
            }
            changed = true;
        }
        else if (strncmp(sub, "ldac_pkt ", 9) == 0)
        {
            const char *v = sub + 9;
            if (strcmp(v, "auto") == 0) cfg.ldac_pkt = PAIR_PKT_AUTO;
            else if (strcmp(v, "2dh5") == 0) cfg.ldac_pkt = PAIR_PKT_2DH5;
            else if (strcmp(v, "3dh5") == 0) cfg.ldac_pkt = PAIR_PKT_3DH5;
            else
            {
                console_out("ERR slotcfg ldac_pkt\r\n");
                return true;
            }
            apply_pkt_type = true;
            changed = true;
        }
        else if (strncmp(sub, "lhdc_hz ", 8) == 0)
        {
            const char *v = sub + 8;
            if (strcmp(v, "auto") == 0) cfg.lhdc_hz = 0U;
            else if (strcmp(v, "44100") == 0) cfg.lhdc_hz = 1U;
            else if (strcmp(v, "48000") == 0) cfg.lhdc_hz = 2U;
            else if (strcmp(v, "96000") == 0) cfg.lhdc_hz = 3U;
            else
            {
                console_out("ERR slotcfg lhdc_hz\r\n");
                return true;
            }
            changed = true;
        }
        else if (strncmp(sub, "lhdc_bits ", 10) == 0)
        {
            const char *v = sub + 10;
            if (strcmp(v, "auto") == 0) cfg.lhdc_bits = 0U;
            else if (strcmp(v, "16") == 0) cfg.lhdc_bits = 1U;
            else if (strcmp(v, "24") == 0) cfg.lhdc_bits = 2U;
            else
            {
                console_out("ERR slotcfg lhdc_bits\r\n");
                return true;
            }
            changed = true;
        }
        else if (strncmp(sub, "lhdc_pkt ", 9) == 0)
        {
            const char *v = sub + 9;
            if (strcmp(v, "auto") == 0) cfg.lhdc_pkt = PAIR_PKT_AUTO;
            else if (strcmp(v, "2dh5") == 0) cfg.lhdc_pkt = PAIR_PKT_2DH5;
            else if (strcmp(v, "3dh5") == 0) cfg.lhdc_pkt = PAIR_PKT_3DH5;
            else
            {
                console_out("ERR slotcfg lhdc_pkt\r\n");
                return true;
            }
            apply_pkt_type = true;
            changed = true;
        }
        else if (strncmp(sub, "lhdc ", 5) == 0)
        {
            const char *v = sub + 5;
            long kbps = 0L;
            if (strcmp(v, "auto") != 0)
            {
                if (!console_parse_int(v, 0L, 1000L, &kbps) ||
                    (kbps != 256L && kbps != 400L && kbps != 500L &&
                     kbps != 900L && kbps != 1000L))
                {
                    console_out("ERR slotcfg lhdc\r\n");
                    return true;
                }
            }
            cfg.lhdc_rate = (kbps == 0) ? 0U : (kbps == 256 ? 1U :
                            (kbps == 400 ? 2U : (kbps == 500 ? 3U :
                            (kbps == 900 ? 4U : 5U))));
            if (pair_slots_cur() == (uint8_t)slot)
            {
                (void)a2dp_source_set_lhdc_bitrate((uint16_t)kbps);
            }
            changed = true;
        }
        else if (strncmp(sub, "tx ", 3) == 0)
        {
            const char *v = sub + 3;
            if (strcmp(v, "auto") == 0)
            {
                cfg.tx_mode = 0U;
                if (pair_slots_cur() == (uint8_t)slot) tx_power_set_auto();
            }
            else
            {
                long dbm = 0L;
                if (!console_parse_int(v, -18L, 18L, &dbm))
                {
                    console_out("ERR slotcfg tx\r\n");
                    return true;
                }
                cfg.tx_mode = 1U;
                cfg.tx_dbm = (int8_t)dbm;
                if (pair_slots_cur() == (uint8_t)slot) (void)tx_power_set_dbm((int8_t)dbm);
            }
            changed = true;
        }

        if (!changed || !pair_slots_audio_set((uint8_t)slot, &cfg))
        {
            console_out("ERR slotcfg\r\n");
            return true;
        }
        if (apply_pkt_type && pair_slots_cur() == (uint8_t)slot)
        {
            a2dp_source_force_packet_type();
        }
        console_printf("OK slotcfg %lu\r\n", slot);
        return true;
    }


    return false;
}
