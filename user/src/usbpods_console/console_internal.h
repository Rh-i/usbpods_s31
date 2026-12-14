#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

void console_out(const char *text);
void console_printf(const char *fmt, ...);
const char *codec_caps_text(uint8_t caps, char *buf, size_t len);
int slot_ldac_kbps(uint8_t q);
int slot_lhdc_kbps(uint8_t r);
void slot_codec_text(uint8_t dis, char *buf, size_t len);
bool parse_mac(const char *text, uint8_t mac[6]);
bool console_parse_int(const char *text, long min, long max, long *out);
void console_print_tasks(void);

bool console_cmd_core(const char *line);
bool console_cmd_slots(const char *line);
bool console_cmd_tail(const char *line);
