# 文档索引

本目录记录 USBPods S31 的目录结构、开发流程、回归测试、代码审查与待办。
仓库根目录的 [README.md](../../README.md) 是项目总入口。

| 文档 | 内容 |
|---|---|
| [layout.md](layout.md) | 目录结构、构建方式、双核任务布局、内存与同步模型 |
| [development.md](development.md) | 开发环境、串口权限、配置锁定、clangd、WebUI/TUI 使用与排错 |
| [testing/headsets.md](testing/headsets.md) | 三副耳机的回归矩阵、历史实测结果与当前需要复测的项目 |
| [roadmap.md](roadmap.md) | 当前状态、待办与下一步验证计划 |
| [review.md](review.md) | 全工程代码审查结论、已修复问题和剩余修改建议 |

维护约定：

- 涉及硬件实测的结论必须写明固件版本/日期；代码修复后未上板验证的项目要标为“待复测”。
- 临时本机路径、个人串口和生成产物不要写进文档，统一放到 `user/tools/env/` 或被 `.gitignore` 忽略的文件。
