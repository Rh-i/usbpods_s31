# 文档索引

本目录记录 USBPods S31 的目录结构、开发流程、回归测试、代码审查与下一项目硬件规划。
仓库根目录的 [README.md](../../README.md) 是项目总入口。

> 范围说明（2026-12-16）：本仓库只实现 USBPods USB 声卡固件（下一步最多扩展 I2S/UART
> 输入）。`companion-board-plan.md` / `pinout.html` 中的方屏副机、LVGL、触摸、TCA9555、
> PMU 等属于下一项目、下一工作区的规划，不在本工程实现；本工程的代码审查与修订不涉及
> 这些功能的实现。

| 文档 | 内容 |
|---|---|
| [layout.md](layout.md) | 目录结构、构建方式、双核任务布局、内存与同步模型 |
| [development.md](development.md) | 开发环境、串口权限、配置锁定、clangd、WebUI/TUI 使用与排错 |
| [companion-board-plan.md](companion-board-plan.md) | 下一项目规划：ESP32-S31 方屏副机硬件方案、引脚分配、TCA9555 与供电/烧录（本工程不实现） |
| [pinout.html](pinout.html) | 可交互的 64-pin 引脚图、模块卡片和筛选表（浏览器直接打开；含下一项目规划） |
| [testing/headsets.md](testing/headsets.md) | 三副耳机的回归矩阵、历史实测结果与当前需要复测的项目 |
| [roadmap.md](roadmap.md) | 当前状态、待办与下一步验证计划 |
| [review.md](review.md) | 全工程代码审查结论、已修复问题和剩余修改建议 |

维护约定：

- 引脚/模块分配以 `pinout.html` 和 `companion-board-plan.md` 保持一致为准。
- 涉及硬件实测的结论必须写明固件版本/日期；代码修复后未上板验证的项目要标为“待复测”。
- 临时本机路径、个人串口和生成产物不要写进文档，统一放到 `user/tools/env/` 或被 `.gitignore` 忽略的文件。
