# QNX Debug Tool

[![CI](https://github.com/8yanghao/qnx_debug_tool/actions/workflows/ci.yml/badge.svg)](https://github.com/8yanghao/qnx_debug_tool/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)

面向 QNX SDP 8.0（aarch64le）target 的进程调试工具集，当前版本 **1.0.0**（更新记录见
[CHANGELOG.md](CHANGELOG.md)）。

| 工具 | 运行位置 | 用途 | 文档 |
|------|----------|------|------|
| **qbt** | target | 抓取任意进程所有线程的调用栈（`-c` 冻结快照，输出 `模块+偏移` 和 BuildID） | [`qnx_backtrace/README.md`](qnx_backtrace/README.md) |
| **qbt_symbolize.py** | host | 把 qbt 输出、qmd 泄漏报告解析成 `函数+偏移`；聚合泄漏 | 同上 |
| **qmd** | target（LD_PRELOAD） | 内存泄漏检测：记录每笔分配的调用栈，退出或收到 SIGUSR2 时输出报告 | [`qmd/README.md`](qmd/README.md) |
| **qnx_ftrace** | host | 把 `tracelogger` 抓的内核 trace（.kev）转成 ftrace 风格的调度报告 | [`qnx_ftrace/README.md`](qnx_ftrace/README.md) |

qbt 和 qmd 在 target 上只输出地址，所以 target 上的 ELF 可以是 strip 过的；函数名在
host 上用带符号的同一份 ELF 解析。

## 目录结构

```
qnx_debug_tool/
├── qnx_backtrace/        # qbt: 进程线程回溯
│   ├── qbt.c             #   target 端工具 (libbacktrace BT_PROCESS)
│   ├── qbt_symbolize.py  #   host 端符号化 / qmd 泄漏聚合
│   └── README.md         #   架构 / 实现关键点 / 使用说明
├── qmd/                  # qmd: LD_PRELOAD 内存泄漏检测
│   ├── qmd.c             #   libqmd.so 拦截库
│   └── README.md         #   架构 / 实现关键点 / 使用说明
├── qnx_ftrace/           # qnx_ftrace: 调度 trace 分析
│   ├── qnx_ftrace.py     #   host 端 .kev 解析器
│   └── README.md         #   .kev 格式 / 用法 / 事件映射
├── tests/                # 测试程序和测试用例 (见 tests/README.md)
│   ├── qmd/              #   qmd 的测试程序, SIGUSR2 信号触发测试
│   ├── qnx_backtrace/    #   qbt 集成测试, 符号化脚本单元测试
│   └── qnx_ftrace/       #   qnx_ftrace 单元测试
├── mk/qnx.mk             # 各 Makefile 的公共部分 (工具链, 部署命令)
└── Makefile              # 顶层入口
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
source <QNX SDP 根目录>/qnxsdp-env.sh    # 导出 QNX_HOST / QNX_TARGET / qcc
export TARGET_HOST=root@<target-ip> TARGET_PASS=<密码>

make deploy        # 部署运行时库 + qbt + libqmd.so + 测试程序到 target
make test-unit     # host 上的单元测试 (不需要 target)
make test          # 单元测试 + 上板测试
```

### Make 目标

| 目标 | 作用 |
|------|------|
| `make` / `make all` | 编译 qbt 和 libqmd.so |
| `make deploy` | 部署到 target 的 `/tmp`，并把运行时库放到 `/system/lib` |
| `make test-unit` | `qbt_symbolize.py`、`qnx_ftrace.py` 的单元测试（不需要 target） |
| `make test` | 单元测试 + qbt 上板测试 + qmd 信号触发测试 |
| `make lint` | 代码风格检查（ruff / black / clang-format / shellcheck） |
| `make format` | 自动整理代码格式 |
| `make clean` | 删除编译产物 |

qbt 依赖的 `libbacktrace.so.1`、`libunwind-*` 不在 target 的 boot 镜像里，`make deploy`
会从 SDK 把它们拷到 `/system/lib`。**target 重启后 `/system/lib` 会还原**，重启后重新
执行 `make deploy`。

## qmd — 内存泄漏检测

本节是概要，架构、实现细节和完整使用说明见 [`qmd/README.md`](qmd/README.md)。

### 原理

LD_PRELOAD 预加载 `libqmd.so`，拦截 malloc 家族（malloc/free/calloc/realloc/
memalign/aligned_alloc/posix_memalign/valloc），在自有 mmap 哈希表中记录每笔分配
（大小、线程、分配点回溯），进程退出或收到 SIGUSR2 时输出泄漏报告。
libc 内部分配（strdup、stdio 缓冲）同样经过拦截符号。

### 使用

```bash
# target 上: 基本用法 (退出时自动 dump)
LD_PRELOAD=/tmp/libqmd.so QMD_OPTIONS="leak_track,backtrace=16,verbose" ./your-app

# 常驻进程: 随时抓快照 (在下一次分配时执行, 进程不中断)
kill -USR2 <pid>          # stderr 打印: qmd: N leaks, M bytes -> /tmp/qmd.<pid>.txt (signal)
```

`QMD_OPTIONS` 选项（逗号分隔）：

| 选项 | 说明 |
|------|------|
| `leak_track` | 启用跟踪与泄漏报告（不设置则完全旁路，零开销） |
| `backtrace[=N]` | 分配点回溯帧数，默认 16，上限 32，0 关闭 |
| `verbose` | stderr 打印初始化横幅 |

环境变量 `QMD_DUMP_FILE` 可改报告路径（默认 `/tmp/qmd.<pid>.txt`，路径可含 `%d`）。

### 报告符号化与聚合（host 侧）

```bash
scp root@<target-ip>:/tmp/qmd.<pid>.txt .
# 全量逐帧符号化 (qbt 兼容格式)
python3 qnx_backtrace/qbt_symbolize.py qmd.<pid>.txt
# 泄漏聚合: 按分配点合并次数/字节, 一眼看出泄漏大头
python3 qnx_backtrace/qbt_symbolize.py --leaks --top 20 --stacks qmd.<pid>.txt
```

报告只记录 `模块+偏移` 和 BuildID，在 host 侧用 `--lib 名称=strip 前的 ELF` 指定带符号
的文件即可解析。聚合 key 为首个非 libqmd、非 `operator new` 的帧（真实调用方），所以
C++ 程序的泄漏会归到 `new` 所在的函数上。样例输出：

```
==== qmd 泄漏聚合: 1079 条泄漏, 22 个分配点, 642837 字节 ====
  #     次数         字节  分配点 (首个非 qmd 帧)
  1      1     288892  gawk!r_tree_eval+0xba0
  2    512     262144  gawk!format_tree+0x3c
  3     12      76800  gawk!more_nodes+0x14
```

### 已知限制

- **`_exit()` 绕过 atexit**：用 `_exit()` 退出的程序没有退出 dump。对策：退出前
  `kill -USR2` 自身，或改用正常 `return`/`exit()`。
- **stdio 类误报**：dump 早于 stdio 清理执行，stdout 缓冲区、FILE 结构、locale 初始化
  会出现在报告中，帧指向 libc 一眼可辨。
- **调用栈深度受编译选项影响**：程序或 so 使用 `-fomit-frame-pointer` 时，回溯进入
  无帧指针的代码后一两层就截断（最内层的分配点总能得到）。调试时不要加该选项。
- setuid 二进制会忽略 LD_PRELOAD（QNX 文档注明）。

## qbt — 进程线程回溯

在 target 上抓任意进程的线程调用栈（libbacktrace BT_PROCESS 模式，含 `-c` 冻结
快照、按进程名/tid 过滤、内存映射 + BuildID 输出）。本节是概要，架构、实现细节和
完整使用说明见 [`qnx_backtrace/README.md`](qnx_backtrace/README.md)。

```bash
# target 上
/tmp/qbt -p <pid|name> -c               # coherent 快照 (SIGSTOP → 回溯 → SIGCONT)
/tmp/qbt -p <pid> -m                    # 只看内存映射
/tmp/qbt -p <pid> -n 5 -i 1000          # 采样 5 次, 间隔 1s
/tmp/qbt -p <pid> -c -f                # 在 target 上直接打印函数名 (ELF 有符号时)

# host 侧符号化 (target 上的 ELF 可以是 strip 过的)
ssh root@<target-ip> "/tmp/qbt -p <进程名> -c" | python3 qnx_backtrace/qbt_symbolize.py
ssh root@<target-ip> "/tmp/qbt -p <pid> -c" | python3 qnx_backtrace/qbt_symbolize.py --lib myapp=/path/to/myapp
```

抓取时目标进程会停顿约 0.2 s（带不带 `-c` 都一样）。

## qbt_symbolize.py

host 侧符号化：按模块 basename + buildid 在 SDK 的 `target/qnx/<arch>/`
（lib/usr/lib/bin/sbin/usr/bin/usr/sbin/lib/dll/usr/libexec）中自动匹配 ELF，
纯 Python 解析 ELF 符号表（symtab → .sym 伴随文件 → dynsym），无第三方依赖。

常用参数：`--lib NAME=PATH` 手动指定 ELF、`--dir DIR` 加搜索目录、
`--leaks/--top/--stacks` 泄漏聚合视图、`--no-demangle` 保留 C++ mangled 名字、
`--arch` 切架构、`--sdk` 指定 SDP 根目录（默认 `$QNX_HOME`）。

注意：符号化要求**报告采集时的二进制与 host 侧 ELF 一致**（buildid 校验，
不匹配会给出 `[BUILDID MISMATCH]` 警告并强制解析）。重新编译后旧的报告可能
解析出 `?`，属预期。

## qnx_ftrace — 调度 trace 分析

```bash
ssh root@<target-ip> "tracelogger -w -s 3 -f /tmp/sched.kev"    # target 上抓取 (必须 -w)
scp root@<target-ip>:/tmp/sched.kev .
python3 qnx_ftrace/qnx_ftrace.py sched.kev --wakeup
```

输出 Linux ftrace 风格的 `sched_switch` 报告，格式说明、`.kev` 二进制格式和过滤
参数见 [`qnx_ftrace/README.md`](qnx_ftrace/README.md)。

## 测试

测试代码集中在 [`tests/`](tests/README.md)：单元测试在 host 上运行，集成测试需要
连接 target。

```bash
make test-unit     # qbt_symbolize.py 17 个 + qnx_ftrace 15 个用例
make test          # 另加 qbt 上板测试 (4 个用例) 和 qmd SIGUSR2 触发测试
```

## 参与开发

代码风格检查、提交约定见 [CONTRIBUTING.md](CONTRIBUTING.md)。CI 只运行 host 上的
检查和单元测试，交叉编译和上板测试需要在有 QNX SDK 和 target 的环境里本地执行。

## 技术备忘（踩过的坑）

- QNX 无 `-ldl`（dlsym 在 libc）；ELF 头文件是 `<sys/elf.h>` 而非 `<elf.h>`
- libbacktrace 的 `BT_SELF`/`BT_THREAD` accessor 在 QNX 8 上 `bt_init_accessor`
  返回 EINVAL；`btl_get_backtrace`/`bt_acc_self` 未从 .so 导出。
  **当前线程自回溯用 `libunwind.so.8` 的 `unw_backtrace()`**
- QNX gcc 对“分配后只 free 不使用”的代码会死代码消除（-O2），测试程序用 -O0
- QNX 库的 dump 帧 ID 格式 `#%-2d`（单数字帧号后双空格），写解析正则时注意
- 加载器调试：`DL_DEBUG=all`；加载顺序实测为 exec → LD_PRELOAD → ldqnx → libc
- 大栈数组放函数栈帧会触发 SIGDOOM(32)，需用 static

## 许可证

[MIT](LICENSE)
