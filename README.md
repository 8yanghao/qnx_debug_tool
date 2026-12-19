# QNX Debug Tool

[简体中文](README.md) | [English](README.en.md)

[![CI](https://github.com/8yanghao/qnx_debug_tool/actions/workflows/ci.yml/badge.svg)](https://github.com/8yanghao/qnx_debug_tool/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)

面向 QNX SDP 8.0（aarch64le）target 的进程调试工具集，当前版本 **1.0.0**（更新记录见
[CHANGELOG.md](CHANGELOG.md)）。

## 工具一览

| 工具 | 运行位置 | 用途 | 详细文档 |
|------|----------|------|----------|
| **qbt** | target | 抓取任意进程所有线程的调用栈（`-c` 冻结快照，输出 `模块+偏移` 和 BuildID） | [docs/qbt.md](docs/qbt.md) |
| **qbt_symbolize.py** | host | 把 qbt 输出、qmd 泄漏报告解析成 `函数+偏移`，并能聚合泄漏 | [docs/qbt.md](docs/qbt.md) |
| **adb** | target（QNX） | 无认证 TCP 连接 Android，支持交互 shell、远程命令、退出码和 adb root | [docs/adb.md](docs/adb.md) |
| **qmd** | target（LD_PRELOAD） | 内存泄漏检测：记录每笔分配的调用栈，退出或收到 SIGUSR2 时输出报告 | [docs/qmd.md](docs/qmd.md) |
| **qnx_ftrace** | host | 把 `tracelogger` 抓的内核 trace（.kev）转成 ftrace 风格的调度报告 | [docs/qnx_ftrace.md](docs/qnx_ftrace.md) |

qbt 和 qmd 在 target 上只输出地址，所以 target 上的 ELF 可以是 strip 过的；函数名在
host 上用带符号的同一份 ELF 解析。

## 目录结构

```
qnx_debug_tool/
├── qnx_backtrace/        # qbt process/thread backtraces
│   ├── qbt.c             #   Target tool (libbacktrace BT_PROCESS)
│   └── qbt_symbolize.py  #   Host symbolization / qmd leak aggregation
├── qnx_adb/              # Minimal adb: unauthenticated TCP connect + shell + root
│   └── src/              #   TCP/ADB protocol, background server, terminal support
├── qmd/                  # qmd memory leak detection
│   └── qmd.c             #   libqmd.so interposition library
├── qnx_ftrace/           # qnx_ftrace scheduling trace analysis
│   └── qnx_ftrace.py     #   Host .kev parser
├── tests/                # Test programs, integration scripts, unit tests
├── build/                # Build output (qbt, libqmd.so, adb, test programs); not committed
├── docs/                 # Detailed tool documentation
├── mk/qnx.mk             # Shared Makefile settings (toolchain, deployment commands)
└── Makefile              # Top-level entry point
```

## 环境要求

| 项 | 要求 |
|----|------|
| host | Linux，Python 3.10+（脚本只用标准库），`make`，`sshpass` |
| QNX SDK | QNX SDP 8.0（含 `qcc -Vgcc_ntoaarch64le` 交叉工具链） |
| target | QNX SDP 8.0，aarch64le，可通过 ssh 登录 |

target 的登录信息只通过环境变量传入，不写在仓库里：

```bash
export TARGET_HOST=root@<target-ip>
export TARGET_PASS=<密码>
```

没有设置这两个变量时，部署和上板测试会直接报错并提示。

## 快速开始

```bash
source <QNX SDP 根目录>/qnxsdp-env.sh    # Export QNX_HOST / QNX_TARGET / qcc
export TARGET_HOST=root@<target-ip> TARGET_PASS=<密码>

make deploy        # Deploy runtime libraries + qbt + libqmd.so + adb + test programs
make test-unit     # Host unit tests (no target required)
make test          # Unit tests + on-target tests
```

### Make 目标

| 目标 | 作用 |
|------|------|
| `make` / `make all` | 编译 qbt、libqmd.so 和 adb |
| `make qnx_adb` | 只编译 adb |
| `make clean` | 删除 `build/` 目录 |
| `make deploy` | 部署到 target 的 `/tmp`，并把运行时库放到 `/system/lib` |
| `make test-unit` | `qbt_symbolize.py`、`qnx_ftrace.py` 的单元测试（不需要 target） |
| `make test` | 单元测试 + qbt 上板测试 + qmd 信号触发和报告目录测试 |
| `make lint` | 代码风格检查（ruff / black / clang-format / shellcheck） |
| `make format` | 自动整理代码格式 |

qbt 依赖的 `libbacktrace.so.1`、`libunwind-*` 不在 target 的 boot 镜像里，`make deploy`
会从 SDK 把它们拷到 `/system/lib`。**target 重启后 `/system/lib` 会还原**，重启后重新
执行 `make deploy`。

## 用法概览

每个工具的完整用法见对应文档，这里只列最常用的命令。

### adb — 从 QNX 连接 Android

Android 侧需预先开启传统 TCP adbd 并关闭认证；shell 需要 `shell_v2`，root 需要 Android 构建允许提权。

```sh
# Build on the host; configure TARGET_HOST / TARGET_PASS for deployment
make qnx_adb
make -C qnx_adb deploy-bin

# On the QNX target
/tmp/adb -h
/tmp/adb connect <Android-IP>:5555
/tmp/adb shell
/tmp/adb shell uname -a
/tmp/adb root             # Restart adbd as root if Android permits it, then reconnect automatically
/tmp/adb shell id
/tmp/adb disconnect
/tmp/adb kill-server
```

只依赖 QNX 的 libc、libsocket 和编译器运行库；不支持 USB、认证、TLS、配对、
push/pull 或 install。单设备、多个并发 shell，无认证连接只用于隔离开发网络。
模拟器经 PC TCP 代理联调的方法见 [docs/adb.md](docs/adb.md)。

### qmd — 内存泄漏检测

LD_PRELOAD 预加载 `libqmd.so`，拦截 malloc 家族，记录每笔分配的大小和分配点调用栈，
进程退出或收到 SIGUSR2 时输出泄漏报告。

```bash
# On the target: report automatically at exit
LD_PRELOAD=/tmp/libqmd.so QMD_OPTIONS="leak_track,backtrace=16,verbose" ./your-app

# Long-running process: request a snapshot at the next allocation without stopping
kill -USR2 <pid>          # stderr: qmd: N leaks, M bytes -> /tmp/qmd.<pid>.txt (signal)
```

在 host 上取回报告并聚合，按分配点合并次数和字节数：

```bash
scp root@<target-ip>:/tmp/qmd.<pid>.txt .
python3 qnx_backtrace/qbt_symbolize.py --leaks --top 20 --stacks qmd.<pid>.txt
```

### qbt — 进程线程回溯

在 target 上抓任意进程的线程调用栈（libbacktrace `BT_PROCESS` 模式）。

```bash
# On the target
/tmp/qbt -p <pid|name> -c               # Frozen snapshot (SIGSTOP -> backtrace -> SIGCONT)
/tmp/qbt -p <pid> -m                    # Show memory mappings only
/tmp/qbt -p <pid> -n 5 -i 1000          # Take 5 samples at 1s intervals
/tmp/qbt -p <pid> -c -f                 # Print function names on target when the ELF has symbols

# Symbolize on the host
ssh root@<target-ip> "/tmp/qbt -p <进程名> -c" | python3 qnx_backtrace/qbt_symbolize.py
```

`qbt_symbolize.py` 按模块名和 BuildID 在 SDK 里自动找带符号的 ELF。自己的程序和 so
不在 SDK 里，用 `--lib 目录:目录` 给出所在的目录（含子目录，按模块文件名查找）；
target 上的 ELF 可以是 strip 过的，指定
strip 之前的同一份 ELF 即可。抓取时目标进程会停顿约 0.2 s（带不带 `-c` 都一样）。

### qnx_ftrace — 调度 trace 分析

```bash
ssh root@<target-ip> "tracelogger -w -s 3 -f /tmp/sched.kev"    # Capture on the target; -w is required
scp root@<target-ip>:/tmp/sched.kev .
python3 qnx_ftrace/qnx_ftrace.py sched.kev --wakeup
```

输出 Linux ftrace 风格的 `sched_switch` 报告：哪个线程在哪个 CPU 上运行、何时因何
让出 CPU。

## 测试

测试代码集中在 `tests/`：单元测试在 host 上运行，集成测试需要连接 target。
各测试覆盖的内容见 [docs/testing.md](docs/testing.md)。

```bash
make test-unit     # qbt_symbolize.py: 25 cases; qnx_ftrace: 15 cases
make test          # Also run qbt target tests (4 cases) and qmd SIGUSR2-triggered tests
```

## 文档

各工具的详细文档都在 [`docs/`](docs/README.md) 下：

| 文档 | 内容 |
|------|------|
| [docs/adb.md](docs/adb.md) | adb：无认证 TCP、shell、后台服务、协议结构、构建部署及模拟器联调 |
| [docs/qbt.md](docs/qbt.md) | qbt：架构、实现关键点、抓取和符号化的用法、输出格式、查错、已知限制 |
| [docs/qmd.md](docs/qmd.md) | qmd：架构、实现关键点、用法、报告的符号化与聚合、已知限制、验证记录 |
| [docs/qnx_ftrace.md](docs/qnx_ftrace.md) | qnx_ftrace：QNX 到 ftrace 的事件映射、用法、`.kev` 二进制格式 |
| [docs/testing.md](docs/testing.md) | 测试的目录内容、运行方法和覆盖范围 |
| [docs/qnx-notes.md](docs/qnx-notes.md) | QNX 平台备忘：开发这些工具时踩过的坑 |

## 参与开发

代码风格、提交约定和测试方法见 [CONTRIBUTING.md](CONTRIBUTING.md)。CI 只运行 host 上的
代码风格检查和单元测试；交叉编译和上板测试需要在有 QNX SDK 和 target 的环境里本地执行。

## 许可证

主体为 [MIT](LICENSE)；新增的 `qnx_adb/` 保留 Apache-2.0，见 [qnx_adb/LICENSE](qnx_adb/LICENSE)。
