# 更新记录

[简体中文](CHANGELOG.md) | [English](CHANGELOG.en.md)

本文件记录 qnx_debug_tool 各版本的变化，格式参照 [Keep a Changelog](https://keepachangelog.com/zh-CN/1.1.0/)，
版本号遵循 [语义化版本](https://semver.org/lang/zh-CN/)。

## [未发布]

### 新增

- adb 支持多个并发 shell：每个会话使用独立 worker 和 TCP 连接，独立回收；
  disconnect/kill-server 清理全部会话，单个会话失败不再影响其他会话。

- adb 运行目录按 `/tmp`、`/var`、当前目录回退，逐项打印失败路径和原因，
  并保持后台服务与后续命令的路径选择一致；`adb -h` 及全部路径失败时
  显示 `QADB_RUNTIME_DIR` 的说明和设置示例。

- 精简 adb 增加 `root`：请求 Android root 服务，处理 adbd 重启后的有界重连，
  不新增依赖库；Android 拒绝或重连失败时返回非零状态。

- 中英文双语文档和语言切换导航；代码注释、文档字符串统一使用英文。

- 精简 adb `qnx_adb`：QNX8 上的无认证 TCP connect、交互/非交互 shell，
  接入统一 QNX 构建和部署；文档见 `docs/adb.md`。

- qmd 可以用环境变量 `QMD_REPORT_DIR` 指定泄漏报告的目录（默认 `/tmp`）。在该目录下无法
  创建报告时，改写到 `/var`，并在 stderr 上提示。`QMD_DUMP_FILE` 仍然用来指定完整路径。
  新增上板测试 `make -C tests test-report-dir`。
- `qbt_symbolize.py` 的 `--lib` 改为接收目录：多个目录用 `:` 分隔，`~` 会展开，例如
  `--lib ~/qnx800:~/workspace/qnx/qnx_debug_tool/build`。每个目录及其子目录都按模块的文件名
  查找 ELF，不再需要逐个模块写 `--lib 名字=路径`。没有找到的模块仍在结果末尾提示。

### 变更

- 所有二进制（`qbt`、`libqmd.so`、`adb` 和测试程序）统一编译到项目根目录的 `build/`，
  不再输出到各自的源码目录；位置由 `mk/qnx.mk` 的 `BUILD_DIR` 定义，可用
  `make BUILD_DIR=<目录>` 修改，`make clean` 删除整个目录。
- 工具文档从各目录的 `README.md` 移到 `docs/` 下：`qbt.md`、`qmd.md`、`qnx_ftrace.md`、
  `testing.md`，并新增文档索引和 QNX 平台备忘。内容只有少量调整，主要是统一了命令的
  执行目录，并把测试说明合并到 `testing.md`。

## [1.0.0] - 2026-12-08

初始版本。

### qbt（`qnx_backtrace/`）

- 抓取 QNX 上任意进程所有线程的调用栈（libbacktrace `BT_PROCESS` 模式），
  输出 `模块+偏移` 和带 BuildID 的内存映射表。
- `-c` 冻结快照（SIGSTOP → 回溯 → SIGCONT），`-f` 在 target 上直接打印函数名，
  另有按进程名 / tid 过滤、只看内存映射、定时采样。
- `qbt_symbolize.py`：在 host 上把 qbt 输出解析成 `函数+偏移`，target 上的 ELF 可以是
  strip 过的；按模块名和 BuildID 在 SDK 中自动查找 ELF，C++ 名字用 `c++filt` 还原。

### qmd（`qmd/`）

- LD_PRELOAD 预加载 `libqmd.so`，拦截 malloc 家族，记录每笔分配的大小、线程和分配点调用栈。
- 进程退出时（atexit）或收到 `SIGUSR2` 时输出泄漏报告到 `/tmp/qmd.<pid>.txt`。
- `qbt_symbolize.py --leaks` 按分配点聚合泄漏（次数、字节数、样例调用栈）。

### qnx_ftrace（`qnx_ftrace/`）

- 解析 `tracelogger` 抓取的内核 trace（`.kev`），输出 ftrace 风格的 `sched_switch` 调度报告。
- 支持 `--cpu`、`--pid`、`--tid`、`--last`、`--wakeup` 过滤和输出参数。

### 测试（`tests/`）

- `qbt_symbolize.py` 的 17 个单元测试，`qnx_ftrace.py` 的 15 个单元测试。
- qbt 集成测试：未 strip / strip 的 C++ 测试程序各抓取并校验调用链，共 4 个用例。
- qmd 信号触发测试：循环泄漏的测试程序连发 3 次 `SIGUSR2`，校验每份报告。
- C / C++ 测试程序 `qmd_test`、`qmd_test_cxx`、`bt_self_test`。

### 工程

- 顶层 `Makefile`：编译、部署、测试、代码风格检查的统一入口。
- 代码风格配置：`.clang-format`、`.editorconfig`、`pyproject.toml`（black、ruff）。
- GitHub Actions CI：代码风格检查和 host 上的单元测试。

[1.0.0]: https://github.com/8yanghao/qnx_debug_tool/releases/tag/v1.0.0
