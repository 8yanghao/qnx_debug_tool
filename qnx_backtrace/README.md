# qbt — QNX 进程线程回溯工具

抓取 QNX（SDP 8.0，aarch64le）上任意进程所有线程的调用栈。它由两部分组成：

| 组件 | 运行位置 | 作用 |
|------|----------|------|
| `qbt`（`qbt.c`） | target | 通过 `/proc/<pid>/ctl` 附着到目标进程，用 libbacktrace 的 `BT_PROCESS` 模式回溯每个线程，输出 `模块+偏移` 和带 BuildID 的内存映射表 |
| `qbt_symbolize.py` | host | 把 qbt 的输出（或 qmd 的泄漏报告）解析成 `函数+偏移`，并能聚合 qmd 的泄漏 |

qbt 只输出地址，所以 target 上的 ELF 可以是 strip 过的；函数名在 host 上用带符号的
ELF 解析。带符号的 ELF 就在 target 上时，也可以用 `-f` 直接在 target 上打印函数名。

## 1. 架构

```
target                                            host
┌──────────────────────────────────┐    ┌───────────────────────────────────────┐
│  目标进程                        │    │  qbt_symbolize.py                     │
│                                  │    │                                       │
│  qbt -p <pid|name> [-c] [-f]     │    │  ① 解析 "# map" 行                    │
│   ├─ /proc/<pid>/ctl             │    │     按模块名找 ELF (--lib/--dir/SDK)   │
│   │   DCMD_PROC_MAPDEBUG_BASE    │    │     校验 BuildID                      │
│   │   DCMD_PROC_THREADCTL        │    │  ② 解析栈帧行                        │
│   │   DCMD_PROC_TIDSTATUS        │    │     target 已命名的帧 → 原样保留      │
│   ├─ SIGSTOP (仅 -c)             │───▶│     其余帧 → 在 ELF 符号表里查偏移     │
│   ├─ bt_init_accessor(BT_PROCESS)│ssh │  ③ C++ 名字用 c++filt 还原            │
│   │   bt_get_backtrace()         │    │  ④ qmd 报告: --leaks 按分配点聚合     │
│   ├─ bt_load_memmap()            │    │                                       │
│   │   bt_translate_addrs()       │    │  ELF: SDK 自带 / --lib 指定           │
│   ├─ unw_nto_get_proc_name (-f)  │    │  (symtab → .sym 伴随文件 → dynsym)     │
│   └─ SIGCONT (仅 -c)             │    │                                       │
└──────────────────────────────────┘    └───────────────────────────────────────┘
```

一次抓取的流程（`dump_process`）：

1. 打开 `/proc/<pid>/ctl`，用 `DCMD_PROC_MAPDEBUG_BASE` 取可执行文件路径。
2. `bt_init_accessor(BT_PROCESS, pid, tid=1)` + `bt_load_memmap` 取目标进程的内存映射。
3. `list_threads` 用 `DCMD_PROC_TIDSTATUS` 从 tid 1 起逐个枚举线程。
4. 带 `-c` 时先 `SIGSTOP` 整个进程，最多等 200 ms 让所有线程进入 STOPPED。
5. 打印 `=== pid ...` 头和 `# map N 路径 vaddr= reloc= buildid=` 映射表（每个映射读一次 ELF 的 BuildID）。
6. 对每个线程：`bt_init_accessor(BT_PROCESS, pid, tid)` → `bt_get_backtrace` → `bt_translate_addrs`
   把 PC 换算成 `模块+链接期虚拟地址`；带 `-f` 时再调 `unw_nto_get_proc_name` 取函数名。
7. `SIGCONT` 恢复进程（带 `-c` 时）。qbt 被信号杀死或异常退出时也会恢复：`atexit(thaw)`
   加上对 SIGINT/SIGTERM/SIGSEGV 等的处理函数。

`qbt.c` 的模块划分：

| 函数 | 作用 |
|------|------|
| `main` | 解析参数，按 `-n`/`-i` 循环采样，逐个进程调用 `dump_process` |
| `resolve_targets` | `-p` 参数是数字就当 pid，否则遍历 `/proc` 按可执行文件名（basename）匹配 |
| `dump_process` | 单个进程的抓取流程（上面的 1~7） |
| `freeze` / `thaw` / `on_fatal_signal` | `-c` 的 SIGSTOP / SIGCONT 和异常退出保护 |
| `list_threads` | 枚举线程 |
| `proc_exe_path`、`thread_name`、`open_ctl` | procfs 辅助函数 |
| `dump_thread` | 回溯单个线程并打印栈帧 |
| `print_mmap`、`read_buildid` | 打印内存映射；读 ELF 的 `NT_GNU_BUILD_ID` note |

`qbt_symbolize.py` 的模块划分（纯标准库，无第三方依赖）：

| 类 / 函数 | 作用 |
|-----------|------|
| `ElfInfo` | 解析 ELF64：BuildID 和符号表（`symtab`，找不到再用 `dynsym`），`lookup(地址)` 返回 `函数名, 函数内偏移` |
| `ModuleResolver` | 按模块 basename 找 ELF：`--lib` → `--dir` → SDK 的 `target/qnx/<arch>/{lib,usr/lib,bin,sbin,usr/bin,usr/sbin,lib/dll,usr/libexec}` → 当前目录；BuildID 一致的优先 |
| `Demangler` / `demangle_frame` | 调 host 上的 `c++filt` 还原 C++ 名字，按名字缓存 |
| `LeakAggregator` | `--leaks`：把 qmd 的泄漏记录按分配点合并次数和字节数 |
| `symbolize` | 主流程：逐行识别 `# map`、栈帧、`--- leak` 行 |
| `main` | 命令行参数 |

## 2. 实现关键点

- **偏移就是 ELF 虚拟地址。** 栈帧里的 `模块+0xoff` 是 `PC - 映射基址`（reloc），等于链接时的
  ELF 虚拟地址，所以可以直接拿去查符号表，也可以直接交给 `addr2line`。
- **BuildID 用来保证 ELF 对得上。** qbt 对每个映射读 `NT_GNU_BUILD_ID`，符号化脚本在候选 ELF 里
  优先选 BuildID 一致的；不一致时会打警告并强制解析，结果仅供参考。`strip` 不改变 BuildID，
  所以 strip 前的 ELF 可以用来解析 strip 后的程序。
- **`-c` 先冻结再回溯。** 不冻结时线程还在跑，各线程的栈之间可能不一致，单个线程的栈也可能
  在回溯过程中变化。`-c` 用 SIGSTOP 冻结整个进程，抓完再 SIGCONT，最多等 200 ms
  让所有线程停下。
- **`-f` 的函数名来自 libunwind-nto。** libbacktrace 本身不查符号名（`bt_sprnf_addrs` 只能
  格式化地址、文件、偏移），`qbt -f` 用的是下一层的 `unw_nto_get_proc_name`，它读目标进程
  映射的 ELF（依次找 symtab、dynsym、`.gnu_debugdata`）。target 上的 ELF 没有符号表时，
  这一帧打印 `[?+0x0]`。
- **`BT_PROCESS` 是 QNX 8 上可用的 accessor。** `BT_SELF`/`BT_THREAD` 的 `bt_init_accessor`
  返回 EINVAL（进程内自回溯要改用 `libunwind.so.8` 的 `unw_backtrace()`，qmd 就是这样做的）。
- **大数组不能放在栈上。** 线程状态表有 4096 项（约 750 KB），放在函数栈上会在进入函数时
  触发 SIGDOOM，所以声明成 `static`。
- **`bt_sprn_memmap` 在 SDP 8.0 的 libbacktrace 里是空实现**（只 `return 0`，不写缓冲区）。
  映射表由 qbt 自己的 `# map` 行输出，输出里带有符号化需要的 BuildID。
- **符号化脚本的两种解析结果。** host 解析的帧在行尾追加 `-> 函数+偏移`；`-f` 已在 target
  上命名的帧保持原样，只在方括号里就地还原 C++ 名字，不重复追加。这样同一条命令对
  `qbt -f` 和不带 `-f` 的输出都能处理。
- **C++ 名字。** 符号表里是 mangled 名（`_Z11leak_stringv`），脚本用 host 的 `c++filt`
  还原（每个不同的名字调一次，带缓存）；host 没装 `c++filt` 或加了 `--no-demangle` 时保留
  mangled 名。GCC 的克隆函数（`.isra.0`、`.constprop.0`）还原后带有 `[clone .isra.0]` 标记。

## 3. 使用说明

### 3.1 构建和部署

```bash
source <QNX SDP 根目录>/qnxsdp-env.sh
export TARGET_HOST=root@<target-ip> TARGET_PASS=<密码>   # target 的登录信息
cd qnx_debug_tool/qnx_backtrace
make deploy          # 编译 + 部署运行时库 + 把 qbt 放到 target 的 /tmp/qbt
```

| 目标 | 作用 |
|------|------|
| `make` | 只编译（默认 aarch64le，`make ARCH=x86_64` 可换架构） |
| `make deploy` | 编译，部署运行时库到 `/system/lib`，部署 qbt 到 `/tmp` |
| `make deploy-libs` | 只部署运行时库 |
| `make deploy-bin` | 只部署 qbt |
| `make test` | 在 target 上验证 qbt（见第 5 节，测试代码在 `../tests/`） |

target 重启后 `/system/lib` 会还原，qbt 依赖的 `libbacktrace.so.1`、`libunwind-nto.so.0`、
`libunwind-aarch64.so.8` 会丢失，每次重启后重新执行 `make deploy`。在项目根目录执行
`make deploy` 可以一次恢复 qbt、libqmd.so、运行时库和测试程序。

### 3.2 在 target 上抓取

```
qbt -p <pid|name> [选项]
  -p <pid|name>   目标进程，可重复；name 匹配可执行文件名
  -t <tid>        只回溯指定线程（默认全部）
  -d <depth>      最大栈深度（默认 64）
  -n <count>      采样次数（默认 1）
  -i <ms>         采样间隔（默认 1000）
  -c              先 SIGSTOP 冻结进程，回溯后 SIGCONT
  -m              只打印内存映射
  -r              精简输出（pidin backtrace 格式，不打印 "=== pid" 头）
  -B              不读 BuildID
  -f              在 target 上解析函数名
```

常用命令：

```bash
/tmp/qbt -p <pid> -c                  # 冻结后抓一次，最常用
/tmp/qbt -p io-sock -c                # 按进程名
/tmp/qbt -p <pid> -c -f               # 同时在 target 上打印函数名
/tmp/qbt -p <pid> -c -t 5             # 只看 tid 5
/tmp/qbt -p <pid> -n 5 -i 1000        # 每秒抓一次，共 5 次（看哪个栈反复出现）
/tmp/qbt -p <pid> -m                  # 只看加载了哪些模块
/tmp/qbt -p <pid> -c > /tmp/bt.txt    # 存成文件，稍后拷到 host 上解析
```

没有 `-c` 时也可以抓，但目标进程在回溯期间继续运行，栈可能不一致。

抓取期间目标进程会停顿一下。用一个每毫秒打印时间戳的测试程序实测，单次抓取时它有
180~210 ms 没有输出；不带 `-c` 时也有同样长度的停顿，而没有被抓取的另一个相同程序不受
影响。不带 `-c` 时停顿的原因没有查明。对时序敏感的进程要考虑这 0.2 s 左右的停顿。

### 3.3 输出格式

未 strip 的 C++ 测试程序 `qmd_test_cxx` 的实际输出（`qbt -p <pid> -c -f`）：

```
=== pid 11653140 (/tmp/qbt_test/qmd_test_cxx) threads: 1 time: 2026-12-07 16:19:36.583 [coherent]
--- tid 1 "" RUNNING prio 10
  #0  0x000000413966fa10 qmd_test_cxx+0x1a10 (map 5) [_ZL10hold_innerm.isra.0+0x30]
  #1  0x000000413966fa48 qmd_test_cxx+0x1a48 (map 5) [_ZL11hold_middlem.isra.0+0x18]
  #2  0x000000413966fa80 qmd_test_cxx+0x1a80 (map 5) [_ZL10hold_outerv.isra.0+0x20]
  #3  0x000000413966f79c qmd_test_cxx+0x179c (map 5) [main+0xac]
  #4  0x000000413966f938 qmd_test_cxx+0x1938 (map 5) [_start+0x8c]
```

| 字段 | 含义 |
|------|------|
| `=== pid ... threads: N time: ... [coherent]` | 进程、线程数、抓取时间；`[coherent]` 表示带了 `-c` |
| `# map N 路径 vaddr=0x.. reloc=0x.. buildid=..` | 内存映射表，`N` 是映射编号，`buildid=-` 表示没有或带了 `-B` |
| `--- tid 1 "" RUNNING prio 10` | 线程号、线程名、线程状态、优先级。状态有 RUNNING、RECEIVE、NANOSLEEP、MUTEX、SEM 等 |
| `#0 0x... qmd_test_cxx+0x1a10 (map 5)` | 帧号、PC、`模块+偏移`、所属映射编号 |

- `#0` 是最内层帧。偏移 `0x1a10` 是链接期虚拟地址。
- 映射编号在同一个进程的不同次抓取里可能不同（同一个程序有时是 `(map 0)`，有时是 `(map 5)`），
  以同一份输出里的 `# map` 行为准。
- 不带 `-f` 时没有方括号；地址不属于任何映射时打印 `#0 0x... ??`。
- `-f` 的方括号里是 target 上解析的函数名加函数内偏移；`[?+0x0]` 表示 target 上的 ELF 没有符号表。

### 3.4 在 host 上符号化

```bash
# 直接通过管道
ssh root@<target-ip> "/tmp/qbt -p io-sock -c" | python3 qbt_symbolize.py

# 对保存的输出文件
scp root@<target-ip>:/tmp/bt.txt .
python3 qbt_symbolize.py bt.txt
```

`tests/qnx_backtrace/testdata/io-sock_backtrace.txt`（io-sock，39 个线程）的符号化结果节选：

```
--- tid 1 "" NANOSLEEP prio 21
  #0  0x000000504b2302d8 libc.so.6+0x502d8 (map 5) -> SignalWaitinfoMask+0x8
  #1  0x0000001b55afa25c io-sock+0xa425c (map 0) -> main+0x55c
  #2  0x0000001b55afa7ec io-sock+0xa47ec (map 0) -> _start+0x8c
```

```
python3 qbt_symbolize.py [选项] [文件|-]        # 不给文件名时读标准输入
  --lib NAME=PATH   手动指定模块的 ELF，可重复，优先级最高
  --dir DIR         额外的 ELF 搜索目录，可重复
  --sdk DIR         SDP 根目录（默认 $QNX_HOME）
  --arch ARCH       架构目录名（默认 aarch64le）
  --re-resolve      对 -f 已在 target 上命名的帧也用 host 的 ELF 重新解析
  --leaks           聚合 qmd 泄漏报告（qmd 的用法见 qmd/README.md）
  --top N           配合 --leaks：按字节数显示前 N 个分配点（默认 20）
  --stacks          配合 --leaks：每个分配点附带一条样例回溯
  --qmd-lib NAME    配合 --leaks：跳过的 qmd 库名（默认 libqmd.so）
  --no-demangle     保留 C++ mangled 名字
```

符号化后的输出和提示：

- 解析成功的帧在行尾追加 `-> 函数+偏移`，例如 `... libc.so.6+0x502d8 (map 5) -> SignalWaitinfoMask+0x8`。
- `# map` 行后面追加 `elf=<用到的 ELF> symbols=<符号数>`；找不到 ELF 时是 `elf=NOT-FOUND (原因)`。
- 没解析出来的帧：`-> ?`（ELF 里没有对应符号）、`-> [no elf]`（没找到 ELF）、`-> [no module]`（帧的地址不属于任何映射）。
- 提示信息都输出到 stderr，stdout 可以直接重定向保存：

```
---- qbt_symbolize 提示 ----
  ELF 未找到: /data/var/tmp/qbt_test/qmd_test_cxx (no-elf) — 可用 --lib qmd_test_cxx=/path/to/elf 或 --dir 指定
  5 帧已由 target 端解析, 跳过 (--re-resolve 可强制重解析)
```

符号化脚本只查符号表，给出的是函数名和函数内偏移，不包含源文件行号。需要行号时，
用 SDK 的 `addr2line` 处理带调试信息（`-g`）的 ELF，地址就是栈帧里的偏移：

```bash
$QNX_HOST/usr/bin/ntoaarch64-addr2line -f -C -e tests/build/qmd_test_cxx 0x1a10 0x179c
hold_inner(unsigned long) [clone .isra.0]
<仓库路径>/tests/qmd/qmd_test_cxx.cpp:207
main
<仓库路径>/tests/qmd/qmd_test_cxx.cpp:284
```

### 3.5 几种场景

| 场景 | 做法 |
|------|------|
| target 上自带的系统进程和库（io-sock、libc.so 等） | 直接用 `qbt_symbolize.py bt.txt`。脚本按模块名和 BuildID 在 SDK 的 `target/qnx/aarch64le/` 下自动找到带符号的 ELF |
| 自己的程序，target 上有符号 | `qbt -p <pid> -c -f`，在 target 上直接看到函数名 |
| 自己的程序，target 上没有符号 | `qbt -p <pid> -c`，在 host 上用 `--lib 名字=带符号的ELF` 解析 |
| 自己的程序在 target 上被 strip 了 | 同上。`qbt -f` 会打印 `[?+0x0]`，用 strip 之前的 ELF 做 `--lib` 即可解析 |
| 自己的程序加载了自己的 so | 每个模块给一个 `--lib`，或者把所有 ELF 放在一个目录里用 `--dir` |

`--lib` 的名字是模块的 basename，要和 `# map` 行里的文件名一致，例如：

```bash
python3 qbt_symbolize.py --lib myapp=/build/myapp --lib libmine.so=/build/libmine.so bt.txt
```

`qbt -f` 和 `--lib` 可以一起用：target 上有符号的模块直接显示函数名，没有的
（`[?+0x0]`）由 host 上的 ELF 补上。

## 4. 查错

| 现象 | 原因和处理 |
|------|-----------|
| `qbt: cannot find process 'xxx'` | `-p` 给的名称和任何进程的可执行文件名都对不上。用 `pidin ar` 查看进程名 |
| `qbt: open /proc/<pid>/ctl failed: No such file or directory` | 进程已经退出 |
| `qbt: pid 1 (procnto) not supported` | 不支持对 procnto 回溯 |
| `qbt: -c cannot apply to self` | `-p` 指向的是 qbt 自己这个进程，不能冻结自己 |
| `qbt: warning: some threads not stopped within 200ms, backtrace may be inconsistent` | 冻结 200 ms 后仍有线程没停下，这次的回溯可能不一致，可以重抓一次 |
| `(no backtrace: <错误>)` | 这个线程回溯失败，括号里是错误原因 |
| `ELF 未找到: ...` | host 上没有这个模块的 ELF，用 `--lib` 或 `--dir` 指定 |
| `BUILDID 不匹配` | 采集时运行的程序和 host 上的 ELF 不是同一次编译的，用对应版本的 ELF 重新解析 |
| 栈在最内层一两个帧就断了 | 被回溯的代码编译时加了 `-fomit-frame-pointer`，调试用的构建不要加 |

`-p` 找不到进程时退出码是 1。抓取阶段只有目标进程是 pid 1 或打不开 `/proc/<pid>/ctl`
时退出码才是 1；`bt_init_accessor`、`bt_load_memmap` 失败时只打印错误信息，退出码仍是 0。
`-t` 指定了不存在的 tid 时输出里没有线程行，退出码是 0。

## 5. 测试

| 测试 | 命令 | 内容 |
|------|------|------|
| qbt 集成测试 | `make test-qbt`（即 `tests/qnx_backtrace/qbt_test.sh`） | 在 target 上运行 `qmd_test_cxx hold`，它停在固定的调用链 `_start ← main ← hold_outer ← hold_middle ← hold_inner` 里，然后抓取并校验 |
| 符号化脚本单元测试 | `make test-unit`（即 `python3 -m unittest discover -s tests/qnx_backtrace`） | 17 个 unittest，覆盖 ELF 内符号查找的替身、泄漏聚合、C++ 名字还原和符号化流程 |

qbt 集成测试的 4 个用例：

| 用例 | target 上的 ELF | qbt 参数 | 检查内容 |
|------|-----------------|----------|----------|
| 1a | 未 strip | `-c -f` | target 上打印出函数名 `[_ZL10hold_innerm.isra.0+0x30]`，没有 `[?+0x0]`；符号化脚本保留这些帧并还原 C++ 名字 |
| 1b | 未 strip | `-c` | target 上不打印函数名；host 用 `--lib` 解析 |
| 2a | strip | `-c -f` | target 上这些帧是 `[?+0x0]`；host 用 strip 前的 ELF 解析，BuildID 一致 |
| 2b | strip | `-c` | target 上只有地址；host 用 strip 前的 ELF 解析 |

4 个用例都要求解析出的调用链是
`hold_inner(unsigned long) hold_middle(unsigned long) hold_outer() main _start`。

运行前先 `source qnxsdp-env.sh`，并设置 `TARGET_HOST`、`TARGET_PASS`。测试要求 target 上
已经有 qbt（在 `qnx_backtrace/` 下执行过 `make deploy`），并且 host 上的
`tests/build/qmd_test_cxx` 与 target 上运行的是同一次编译的产物（`make test-qbt` 每次都会
重新编译并部署，所以这一点由测试本身保证）。在 `qnx_backtrace/` 下执行 `make test`，
或者在项目根目录执行 `make test`，效果相同。
脚本结束时（包括失败时）会结束测试进程并删除 target 上的 `/tmp/qbt_test`。

用例 2a 的实际输出（strip 后在 target 上是 `[?+0x0]`，host 解析后带函数名）：

```
==== [stripped-f] target 上: qbt -p 13545492 -c -f ====
  #0  0x0000001c43f02a10 qmd_test_cxx+0x1a10 (map 0) [?+0x0]
  #1  0x0000001c43f02a48 qmd_test_cxx+0x1a48 (map 0) [?+0x0]
  #2  0x0000001c43f02a80 qmd_test_cxx+0x1a80 (map 0) [?+0x0]
  #3  0x0000001c43f0279c qmd_test_cxx+0x179c (map 0) [?+0x0]
  #4  0x0000001c43f02938 qmd_test_cxx+0x1938 (map 0) [?+0x0]

==== [stripped-f] host 侧符号化 ====
  #0  0x0000001c43f02a10 qmd_test_cxx+0x1a10 (map 0) [?+0x0] -> hold_inner(unsigned long) [clone .isra.0]+0x30
  #1  0x0000001c43f02a48 qmd_test_cxx+0x1a48 (map 0) [?+0x0] -> hold_middle(unsigned long) [clone .isra.0]+0x18
  #2  0x0000001c43f02a80 qmd_test_cxx+0x1a80 (map 0) [?+0x0] -> hold_outer() [clone .isra.0]+0x20
  #3  0x0000001c43f0279c qmd_test_cxx+0x179c (map 0) [?+0x0] -> main+0xac
  #4  0x0000001c43f02938 qmd_test_cxx+0x1938 (map 0) [?+0x0] -> _start+0x8c
```

自动化测试只覆盖单线程的 C++ 程序。多线程的抓取在 `tests/qnx_backtrace/testdata/io-sock_backtrace.txt`（io-sock，39 个线程）里
有实际输出，没有纳入自动化校验。

## 6. 已知限制

- **抓取会让目标进程停顿约 0.2 s**（见 3.2），带不带 `-c` 都一样。对时序敏感的进程
  （实时控制、通信超时）要考虑这个停顿。
- **没有 `-c` 时回溯可能不一致。** 线程在回溯期间继续运行，可能看到残缺的栈。
- **回溯依赖帧指针和 unwind 信息。** 被回溯的代码用 `-fomit-frame-pointer` 编译时，栈会在进入
  这段代码后的一两帧内截断。本工具链在 `-O2` 和 `-O0` 下默认保留帧指针。
- **`-f` 只能解析 target 上有符号表的模块。** strip 后的 ELF 在 target 上显示 `[?+0x0]`，需要在
  host 上解析。
- **符号化脚本不输出源文件行号**，需要行号时用 `addr2line`（见 3.4）。
- **host 上的 ELF 要和 target 上运行的是同一次编译的产物。** 重新编译后，旧输出里的地址可能
  解析到别的函数；BuildID 不一致时脚本会给出警告。
- **qbt 需要有打开 `/proc/<pid>/ctl` 的权限**，本 target 上是以 root 运行的。
- **运行时库不持久。** target 重启后要重新 `make deploy`。
