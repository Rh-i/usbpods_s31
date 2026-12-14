#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    INPUT_MODE_USB = 0,       /* UAC2 + CDC + HID */
    INPUT_MODE_I2S_UART = 1,  /* I2S audio + UART console (future backend) */
} input_mode_t;

/* Load persisted mode; invalid/absent falls back to USB. */
input_mode_t input_mode_load(void);
const char *input_mode_name(input_mode_t mode);
bool input_mode_parse(const char *text, input_mode_t *out);

/* Persist mode. Returns false on NVS failure. */
bool input_mode_save(input_mode_t mode);

/* True only when the I2S+UART backend is compiled and wired. */
bool input_mode_i2s_available(void);

#ifdef __cplusplus
}
#endif
