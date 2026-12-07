# tests — 测试程序和测试用例

qnx_debug_tool 的测试代码都放在这个目录下，各工具的目录里只放工具本身的源码和文档。

## 目录内容

```
tests/
├── Makefile
├── qmd/
│   ├── qmd_test.c        # C 测试程序: 4 处故意泄漏 + 200 轮正常分配释放
│   ├── qmd_test_cxx.cpp  # C++ 测试程序: 8 种泄漏写法; loop 模式循环泄漏; hold 模式停在固定调用链
│   ├── bt_self_test.c    # 验证当前线程自回溯 (unw_backtrace)
│   └── qmd_sig_test.sh   # qmd: SIGUSR2 触发泄漏报告的集成测试 (需要 target)
├── qnx_backtrace/
│   ├── qbt_test.sh       # qbt: 回溯 + 符号化的集成测试, 4 个用例 (需要 target)
│   ├── test_qbt_symbolize.py   # qbt_symbolize.py 的单元测试 (17 个)
│   └── testdata/io-sock_backtrace.txt   # 多线程抓取样例 (io-sock, 39 个线程)
└── qnx_ftrace/
    └── test_qnx_ftrace.py      # qnx_ftrace.py 的单元测试 (15 个)
```

测试程序编译到 `tests/build/`（不提交到仓库），部署到 target 的 `/tmp`。

## 运行

```bash
source <QNX SDP 根目录>/qnxsdp-env.sh
export TARGET_HOST=root@<target-ip> TARGET_PASS=<密码>

make -C tests test-unit      # host 上的单元测试, 不需要 target 和 QNX SDK
make -C tests test-qbt       # qbt 集成测试 (先部署测试程序)
make -C tests test-signal    # qmd 信号触发测试 (先部署测试程序)
make -C tests test           # 以上全部
```

在项目根目录执行 `make test-unit`、`make test` 效果相同。`test-qbt` 要求 target 上已经
有 qbt，`test-signal` 要求 target 上已经有 `libqmd.so`（在 `qnx_backtrace/` 和 `qmd/` 下
执行 `make deploy`，或者在项目根目录执行 `make deploy`）。

## 各测试覆盖的内容

### qbt 集成测试（`qnx_backtrace/qbt_test.sh`）

在 target 上运行 `qmd_test_cxx hold`，它停在固定的调用链
`_start ← main ← hold_outer ← hold_middle ← hold_inner` 里，然后用 qbt 抓取并校验：

| 用例 | target 上的 ELF | qbt 参数 | 检查内容 |
|------|-----------------|----------|----------|
| 1a | 未 strip | `-c -f` | target 上直接打印出函数名；符号化脚本保留这些帧并还原 C++ 名字 |
| 1b | 未 strip | `-c` | target 上只有地址；host 用 `--lib` 解析 |
| 2a | strip | `-c -f` | target 上是 `[?+0x0]`；host 用 strip 前的 ELF 解析，BuildID 一致 |
| 2b | strip | `-c` | target 上只有地址；host 用 strip 前的 ELF 解析 |

4 个用例都要求解析出的调用链是
`hold_inner(unsigned long) hold_middle(unsigned long) hold_outer() main _start`。
测试结束时（包括失败时）会结束测试进程并删除 target 上的 `/tmp/qbt_test`。

### qmd 信号触发测试（`qmd/qmd_sig_test.sh`）

在 target 上后台启动 `qmd_test_cxx loop`（默认每 5 秒泄漏一笔），连发 3 次 `SIGUSR2`，
校验 3 份报告都已写出、报告的 trigger 是 `signal`、泄漏条数逐次增加，并打印聚合结果。
可以用参数指定泄漏间隔：`./qmd/qmd_sig_test.sh 2`。

### 单元测试（不需要 target）

| 文件 | 个数 | 覆盖内容 |
|------|------|----------|
| `qnx_backtrace/test_qbt_symbolize.py` | 17 | ELF 内符号查找、泄漏聚合、C++ 名字还原、符号化流程 |
| `qnx_ftrace/test_qnx_ftrace.py` | 15 | 头解析、时间戳回绕、组合事件解码、名字解析、切换重建、抢占、去重、多 CPU、报告格式、过滤 |

单元测试用 Python 标准库的 `unittest`，也可以用 pytest 运行。

## 手工验证用的测试程序

`qmd_test`、`qmd_test_cxx`（不带参数）和 `bt_self_test` 不属于自动化测试，用来手工
验证 qmd 的检测效果，用法见 [`../qmd/README.md`](../qmd/README.md) 3.3 节：

```bash
make -C tests deploy
# target 上
LD_PRELOAD=/tmp/libqmd.so QMD_OPTIONS="leak_track,backtrace=16,verbose" /tmp/qmd_test
LD_PRELOAD=/tmp/libqmd.so QMD_OPTIONS="leak_track,backtrace=16" /tmp/qmd_test_cxx
/tmp/bt_self_test
```
