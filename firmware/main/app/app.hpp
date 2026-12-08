/**
 * @file app.hpp
 * @brief 宿主应用入口 — 创建业务任务
 */

#ifndef __USBPODS_APP_HPP__
#define __USBPODS_APP_HPP__

#include "service/system/status_code.hpp"

/** @brief 创建应用任务（M0：状态灯任务） */
Status app_init(void);

#endif /* __USBPODS_APP_HPP__ */
