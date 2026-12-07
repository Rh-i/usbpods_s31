/**
 * @file status_code.hpp
 * @brief 统一状态码 Status — 各层共享（bsp / device / service / tasks 都可包含）
 *
 * 枚举值即错误位号（见 status_bit()），顺序不要随意调整。
 */

#ifndef __USBPODS_STATUS_CODE_HPP__
#define __USBPODS_STATUS_CODE_HPP__

#include <stdint.h>

enum class Status : uint8_t
{
  OK = 0,        ///< 成功
  BUSY,          ///< 资源被占用 / 上一次传输未完成
  TIMEOUT,       ///< 等待超时
  FULL,          ///< 缓冲满
  IO_ERROR,      ///< 总线或硬件错误
  BAD_ARG,       ///< 参数非法
  NOT_INIT,      ///< 未初始化
  NOT_SUPPORTED, ///< 不支持的操作
};

/** @brief 状态码对应的错误位掩码 */
constexpr uint32_t status_bit(Status statu)
{
  return 1U << static_cast<uint8_t>(statu);
}

#endif /* __USBPODS_STATUS_CODE_HPP__ */
