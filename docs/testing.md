# 测试

[简体中文](testing.md) | [English](testing.en.md)

qnx_debug_tool 的测试代码都放在 `tests/` 下，各工具的目录里只放工具本身的源码。
本文的命令都在项目根目录执行。

## 目录内容

```
tests/
├── Makefile
├── qmd/
│   ├── qmd_test.c        # C tests: 4 deliberate leaks + 200 normal allocation/free cycles
│   ├── qmd_test_cxx.cpp  # C++ tests: 8 leak patterns; loop leaks repeatedly; hold waits in a fixed call chain
│   ├── bt_self_test.c    # Verify current-thread unwinding with unw_backtrace
│   ├── qmd_sig_test.sh   # qmd SIGUSR2 leak-report integration test (target required)
│   └── qmd_report_dir_test.sh   # qmd report directory and fallback integration test (4 cases, target required)
├── qnx_backtrace/
│   ├── qbt_test.sh       # qbt backtrace/symbolization integration tests: 4 cases (target required)
│   ├── test_qbt_symbolize.py   # qbt_symbolize.py unit tests (25 cases)
│   └── testdata/io-sock_backtrace.txt   # Multithreaded capture sample (io-sock, 39 threads)
└── qnx_ftrace/
    └── test_qnx_ftrace.py      # qnx_ftrace.py unit tests (15 cases)
```

测试程序和其他二进制一起编译到项目根目录的 `build/`（不提交到仓库），部署到 target 的 `/tmp`。

## 运行

```bash
source <QNX SDP 根目录>/qnxsdp-env.sh
export TARGET_HOST=root@<target-ip> TARGET_PASS=<密码>
```

| 测试 | 命令 | 需要 target | 内容 |
|------|------|-------------|------|
| 单元测试 | `make test-unit` | 否 | `test_qbt_symbolize.py`、`test_qnx_ftrace.py` |
| qbt 集成测试 | `make -C tests test-qbt` | 是 | `qnx_backtrace/qbt_test.sh` |
| qmd 信号触发测试 | `make -C tests test-signal` | 是 | `qmd/qmd_sig_test.sh` |
| qmd 报告目录测试 | `make -C tests test-report-dir` | 是 | `qmd/qmd_report_dir_test.sh` |
| 全部 | `make test` | 是 | 以上四项 |

单元测试只需要 Python 3.10+，不需要 QNX SDK。三个上板测试要求 target 上已经部署过对应的
工具：`test-qbt` 需要 qbt，`test-signal` 和 `test-report-dir` 需要 `libqmd.so`。在项目根目录执行一次
`make deploy` 即可满足，target 重启后要重新部署。

## 单元测试

| 文件 | 个数 | 覆盖内容 |
|------|------|----------|
| `tests/qnx_backtrace/test_qbt_symbolize.py` | 25 | ELF 内符号查找、按模块名在目录中查找 ELF、泄漏聚合、C++ 名字还原、符号化流程 |
| `tests/qnx_ftrace/test_qnx_ftrace.py` | 15 | 头解析、时间戳回绕、组合事件解码、名字解析、切换重建、抢占、去重、多 CPU、报告格式、过滤 |

单元测试用 Python 标准库的 `unittest`，也可以用 pytest 运行：

```bash
python3 -m unittest discover -s tests/qnx_backtrace
python3 -m unittest discover -s tests/qnx_ftrace
```

## qbt 集成测试

测试脚本 `tests/qnx_backtrace/qbt_test.sh` 在 target 上运行 `qmd_test_cxx hold`，它停在固定的
调用链 `_start ← main ← hold_outer ← hold_middle ← hold_inner` 里，然后用 qbt 抓取：

| 用例 | target 上的 ELF | qbt 参数 | 检查内容 |
|------|-----------------|----------|----------|
| 1a | 未 strip | `-c -f` | target 上打印出函数名 `[_ZL10hold_innerm.isra.0+0x30]`，没有 `[?+0x0]`；符号化脚本保留这些帧并还原 C++ 名字 |
| 1b | 未 strip | `-c` | target 上不打印函数名；host 用 `--lib` 解析 |
| 2a | strip | `-c -f` | target 上这些帧是 `[?+0x0]`；host 用 strip 前的 ELF 解析，BuildID 一致 |
| 2b | strip | `-c` | target 上只有地址；host 用 strip 前的 ELF 解析 |

4 个用例都要求解析出的调用链是
`hold_inner(unsigned long) hold_middle(unsigned long) hold_outer() main _start`。

host 上的 `build/qmd_test_cxx` 必须和 target 上运行的是同一次编译的产物，
`make test-qbt` 每次都会重新编译并部署，这一点由测试本身保证。脚本结束时（包括失败时）
会结束测试进程并删除 target 上的 `/tmp/qbt_test`。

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

自动化测试只覆盖单线程的 C++ 程序，多线程的抓取没有纳入自动化校验，样例输出在
`tests/qnx_backtrace/testdata/io-sock_backtrace.txt`。

## qmd 信号触发测试

测试脚本 `tests/qmd/qmd_sig_test.sh` 在 target 上后台启动 `qmd_test_cxx loop`（默认每 5 秒
泄漏一笔），连发 3 次 `SIGUSR2`，每次取回报告检查，最后打印测试程序的 stderr 和符号化后的
泄漏聚合。泄漏间隔可以用参数指定：`tests/qmd/qmd_sig_test.sh 2`。

| 检查项 | 判定条件 |
|--------|----------|
| 报告被重新写出 | 发信号后（间隔 + 5）秒内报告的 `# stats` 行发生变化 |
| 触发方式 | 报告头部的 trigger 为 `signal` |
| 测试程序打印 | stderr 上 `qmd: ... (signal)` 汇总行的条数等于已发信号的次数 |
| 泄漏在累积 | 每份报告的泄漏条数比上一份多 |
| 进程未被中断 | 发信号后测试进程仍然存在 |
| 分配点正确 | 符号化后的聚合结果里有 `loop_leak(int)` |

实测输出（间隔 5 秒，只列出每个用例对应的一行）：

```
测试程序已启动: pid 7884820, 每 5s 泄漏一笔
第 1 次信号: 1s 后报告写出, 泄漏 28 条
第 2 次信号: 1s 后报告写出, 泄漏 29 条
第 3 次信号: 1s 后报告写出, 泄漏 30 条

==== 测试程序 stderr ====
qmd: 28 leaks, 78872 bytes -> /tmp/qmd.7884820.txt (signal)
qmd: 29 leaks, 79896 bytes -> /tmp/qmd.7884820.txt (signal)
qmd: 30 leaks, 80920 bytes -> /tmp/qmd.7884820.txt (signal)

==== 最后一份报告的泄漏聚合 (host 侧符号化) ====
  2      3       3072  qmd_test_cxx!loop_leak(int)+0x10
```


报告中多出来的分配、信号会打断 `sleep` 等现象，见 [qmd.md](qmd.md) 3.3 节。

## qmd 报告目录测试

测试脚本 `tests/qmd/qmd_report_dir_test.sh` 在 target 上运行 4 次 `qmd_test`（它一退出就写出
报告），每次从 stderr 的汇总行里取出报告路径并核对所在的目录。target 上删除
`/tmp/qmd.*.txt`、`/var/qmd.*.txt` 中已有的报告。

| 用例 | 通过条件 |
|------|----------|
| 不设置环境变量 | 报告是 `/tmp/qmd.<pid>.txt` |
| `QMD_REPORT_DIR` 指向一个目录 | 报告是该目录下的 `qmd.<pid>.txt` |
| `QMD_REPORT_DIR` 指向不存在的目录 | 报告是 `/var/qmd.<pid>.txt`，stderr 说明从哪个目录切换到了 `/var` |
| 同时设置 `QMD_DUMP_FILE` 和 `QMD_REPORT_DIR` | 报告是 `QMD_DUMP_FILE` 指定的文件 |

第三个用例用不存在的目录模拟“目录无法使用”。`/tmp` 本身无法使用的情况（例如只读或已满）
走的是同一段代码，但测试没有制造这种条件。用法见 [qmd.md](qmd.md) 3.2 节。

## 手工验证用的测试程序

`qmd_test`、`qmd_test_cxx`（不带参数）和 `bt_self_test` 不属于自动化测试，用来手工验证
qmd 的检测效果。先执行 `make -C tests deploy`，再到 target 上：

```bash
LD_PRELOAD=/tmp/libqmd.so QMD_OPTIONS="leak_track,backtrace=16,verbose" /tmp/qmd_test
LD_PRELOAD=/tmp/libqmd.so QMD_OPTIONS="leak_track,backtrace=16" /tmp/qmd_test_cxx
/tmp/bt_self_test
```

各程序的预期输出见 [qmd.md](qmd.md) 3.3 节。
