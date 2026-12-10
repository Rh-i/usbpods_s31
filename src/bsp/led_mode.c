#include "bsp/led_mode.h"

/* 状态灯由 status_led_task 统一刷新。A2DP 引擎只需要上报当前模式，
   当前版本不在这里直接操作 WS2812。 */
void led_set_mode(led_mode_t mode)
{
    (void)mode;
}
