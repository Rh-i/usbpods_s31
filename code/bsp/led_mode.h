#pragma once

typedef enum
{
    LED_IDLE = 0,
    LED_CONN_SLOT1,
    LED_CONN_SLOT2,
    LED_PAIRING,
    LED_PLAYING,
} led_mode_t;

void led_set_mode(led_mode_t mode);
