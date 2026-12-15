# 文档索引

[简体中文](README.md) | [English](README.en.md)

各工具的详细说明都放在 `docs/` 下，项目首页见[根目录的 README](../README.md)。

| 文档 | 内容 |
|------|------|
| [adb.md](adb.md) | adb：QNX 上无认证 TCP 连接 Android、shell、协议结构、构建部署及模拟器联调 |
| [qbt.md](qbt.md) | qbt 进程线程回溯：架构、实现关键点、抓取和符号化的用法、输出格式、查错、已知限制 |
| [qmd.md](qmd.md) | qmd 内存泄漏检测：架构、实现关键点、用法、报告的符号化与聚合、已知限制、验证记录 |
| [qnx_ftrace.md](qnx_ftrace.md) | qnx_ftrace 调度 trace 分析：QNX 到 ftrace 的事件映射、用法、`.kev` 二进制格式 |
| [testing.md](testing.md) | 测试：目录内容、运行方法、各测试覆盖的内容和预期输出 |
| [qnx-notes.md](qnx-notes.md) | QNX 平台备忘：开发这些工具时踩过的坑 |

源码位置：

| 目录 | 内容 |
|------|------|
| `qnx_adb/` | 精简 adb：`src/main.c`、`src/adb.c`、`src/adb.h` |
| `qnx_backtrace/` | `qbt.c`（target 端）、`qbt_symbolize.py`（host 端） |
| `qmd/` | `qmd.c`，编译成 `libqmd.so` |
| `qnx_ftrace/` | `qnx_ftrace.py` |
| `tests/` | 测试程序、集成测试脚本、单元测试 |

## 建议阅读顺序

- 想尽快用起来：[根目录的 README](../README.md) 的“快速开始”，再到对应工具文档的“使用说明”一节。
- 从 QNX 连接 Android 执行 shell：[adb.md](adb.md)。
- 调试内存泄漏：[qmd.md](qmd.md) 3.2 运行 → 3.4 符号化与聚合 → 3.5 解读报告时的注意事项。
- 查看进程卡在哪里：[qbt.md](qbt.md) 3.2 在 target 上抓取 → 3.4 在 host 上符号化。
- 分析 CPU 占用和调度：[qnx_ftrace.md](qnx_ftrace.md) 的“用法”一节。
- 要改代码或加功能：[qnx-notes.md](qnx-notes.md) 和 [CONTRIBUTING.md](../CONTRIBUTING.md)。
