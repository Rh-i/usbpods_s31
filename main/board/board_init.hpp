/**
 * @file board_init.hpp
 * @brief 宿主板级初始化入口
 */

#ifndef __USBPODS_BOARD_INIT_HPP__
#define __USBPODS_BOARD_INIT_HPP__

#include "service/system/status_code.hpp"

/** @brief 初始化板载外设（当前：WS2812） */
Status board_init(void);

#endif /* __USBPODS_BOARD_INIT_HPP__ */
