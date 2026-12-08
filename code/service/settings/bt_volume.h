#pragma once

#include <stdint.h>

/* AVRCP absolute volume 0..127, persisted across reboots.
   Independent of the USB software-volume setting. */
uint8_t bt_volume_load(void);
void    bt_volume_save(uint8_t volume);
