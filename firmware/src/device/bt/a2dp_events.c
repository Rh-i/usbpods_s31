#include "a2dp_internal.h"
#include "btstack_avdtp_source.h"

#include "service/settings/pair_slots.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static a2dp_source_event_cb_t s_event_cb;

#define SCAN_NAME_CACHE 16
typedef struct
{
    uint8_t mac[6];
    char    name[PAIR_SLOT_NAME_LEN];
} scan_name_entry_t;

static scan_name_entry_t s_scan_names[SCAN_NAME_CACHE];
static uint8_t           s_scan_name_count;

void emit_event(const char *fmt, ...)
{
    if (s_event_cb == NULL)
    {
        return;
    }
    char    line[192];
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (n > 0)
    {
        s_event_cb(line);
    }
}


void scan_name_add(const uint8_t mac[6], const char *name)
{
    if (name == NULL || name[0] == '\0')
    {
        return;
    }
    for (uint8_t i = 0U; i < s_scan_name_count; ++i)
    {
        if (memcmp(s_scan_names[i].mac, mac, 6U) == 0)
        {
            snprintf(s_scan_names[i].name, sizeof(s_scan_names[i].name), "%s", name);
            return;
        }
    }
    uint8_t index = s_scan_name_count;
    if (index >= SCAN_NAME_CACHE)
    {
        index = 0U;
    }
    else
    {
        ++s_scan_name_count;
    }
    memcpy(s_scan_names[index].mac, mac, 6U);
    snprintf(s_scan_names[index].name, sizeof(s_scan_names[index].name), "%s", name);
}

const char *scan_name_lookup(const uint8_t mac[6])
{
    for (uint8_t i = 0U; i < s_scan_name_count; ++i)
    {
        if (memcmp(s_scan_names[i].mac, mac, 6U) == 0)
        {
            return s_scan_names[i].name;
        }
    }
    return "";
}


void a2dp_source_set_event_callback(a2dp_source_event_cb_t callback)
{
    s_event_cb = callback;
}
