/**
 * @file board_cfg.hpp
 * @brief 宿主板级实例与配置
 *
 * 板级实例只放在宿主（user/main/board/），库内不定义具体板子的对象。
 */

#ifndef __USBPODS_BOARD_CFG_HPP__
#define __USBPODS_BOARD_CFG_HPP__

#include "sdkconfig.h"

#include "bsp/bsp_led.hpp"

/** @brief 板载 WS2812 实例（参数在 board_init() 里绑定） */
inline BspLed bsp_led;

#endif /* __USBPODS_BOARD_CFG_HPP__ */
