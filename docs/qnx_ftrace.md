# qnx_ftrace — QNX 调度 trace 工具（仿 Linux ftrace）

[简体中文](qnx_ftrace.md) | [English](qnx_ftrace.en.md)

将 QNX `tracelogger` 抓取的内核 trace（.kev）解析并重建为 Linux ftrace /
trace-cmd 风格的 **sched_switch 调度报告**：按 CPU 记录"哪个进程/线程何时
在哪个核心上运行、因何让出 CPU"。

源码在 `qnx_ftrace/`（`qnx_ftrace.py`，在 host 上运行），单元测试见
[testing.md](testing.md)。本文的 host 侧命令都在项目根目录执行。

## 原理（QNX → ftrace 事件映射）

| ftrace 概念 | QNX 对应 |
|---|---|
| `sched_switch` next | `THREAD:THRUNNING`（线程上 CPU，wide 模式含 prio/policy） |
| `sched_switch` prev_state | 出向线程的阻塞事件（`THRECEIVE`→S、`THINTR`→D、`THREADY`→R 抢占、`THDEAD`→X…） |
| `sched_wakeup`（`--wakeup`） | `THREAD:THREADY`（非运行线程变就绪） |
| `comm` | `PROCESS:PROCTHREAD_NAME`（线程名，如 `idle_cpu_0`、`clock_cpu_1`）；回退进程名（`PROCCREATE_NAME`） |
| `<idle>-0` | pid=1 的 `idle_cpu_N` 线程（QNX idle 即内核线程） |

## 用法

```bash
# 1. Capture on target with -w: fast mode omits prio/policy and name-event strings
ssh root@<target-ip> "tracelogger -w -s 3 -f /tmp/sched.kev"

# 2. Retrieve on the host from the repository root
scp root@<target-ip>:/tmp/sched.kev .

# 3. Generate an ftrace-style report
python3 qnx_ftrace/qnx_ftrace.py sched.kev                 # Write to stdout
python3 qnx_ftrace/qnx_ftrace.py sched.kev -o sched.txt    # Write to a file
python3 qnx_ftrace/qnx_ftrace.py sched.kev --cpu 1         # Select CPU1 only
python3 qnx_ftrace/qnx_ftrace.py sched.kev --pid 143372    # Select switches involving this process
python3 qnx_ftrace/qnx_ftrace.py sched.kev --tid 16        # Select this thread only
python3 qnx_ftrace/qnx_ftrace.py sched.kev --last 1        # Select the last 1 second only
python3 qnx_ftrace/qnx_ftrace.py sched.kev --wakeup        # Include sched_wakeup records

# Show all options
python3 qnx_ftrace/qnx_ftrace.py -h
```

## 输出示例

```
# tracer: sched (QNX SDP 8.0.0 kernel trace)
# node: vm3  cpus: 2  clock: 62500000 Hz
# capture: tracelogger -w -s 3 -f /tmp/sched.kev
# sched_switch entries: 1109
#
           tracelogger-1 [0]       0.000000: sched_switch: prev_comm=swapper prev_pid=0 prev_state=R ==> next_comm=tracelogger next_pid=19546132 next_tid=1 next_prio=10 next_policy=SCHED_RR
             ipi_cpu_1-4 [1]       0.000032: sched_switch: prev_comm=swapper prev_pid=0 prev_state=R ==> next_comm=ipi_cpu_1 next_pid=1 next_tid=4 next_prio=255 next_policy=SCHED_HIGH_PRIORITY_IST
             ipi_cpu_1-4 [1]       0.000044: sched_switch: prev_comm=ipi_cpu_1 prev_pid=1 prev_tid=4 prev_prio=255 prev_state=D (intr) ==> next_comm=tracelogger next_pid=19546132 next_tid=4 next_prio=10 next_policy=SCHED_RR
            idle_cpu_0-1 [0]       0.002445: sched_switch: prev_comm=idle_cpu_0 prev_pid=1 prev_tid=1 prev_prio=0 prev_state=R (preempted) ==> next_comm=clock_cpu_0 next_pid=1 next_tid=5 next_prio=254 next_policy=SCHED_HIGH_PRIORITY_IST
```

说明：行首 `comm-tid` 为 ftrace 风格（comm=线程名，数字=QNX tid）；
`prev_state` 字母沿用 ftrace 惯例（R 运行/抢占、S 可中断睡眠、D 不可中断、
T 停止、X 退出），括号内为 QNX 具体状态；`policy` 为 QNX 编号
（注意与 Linux 不同：`SCHED_OTHER=3`，内核 IST 线程用
`SCHED_HIGH_PRIORITY_IST=8`）。

## .kev 二进制格式（逆向结论，已实测验证）

```
<文本头 TRACE_KEY::VALUE...（无换行，KEY 不能含 "TRACE_"/"::"）>
<syspage blob，长度 = SYSPAGE_LEN>
<16 字节 slot 连续流>  每 slot: u32 header + u32 d0,d1,d2
  header[31:30]: 0=简单 1=CB组合起始 2=CC组合延续 3=CE组合结束
  header[29:24]: CPU 编号; [14:10]: 类（4=进程/线程）; [9:0]: 事件
  简单事件: d0=时间戳低32位, (d1,d2)=payload
  wide 事件: CB..CE 链, payload=(d1,d2)×N; THREAD 状态事件 = [pid,tid,prio,policy]
  进程事件号: 0x40=PROCCREATE 0x80=DESTROY 0xC0=CREATE_NAME(word1=pid+路径串)
              0x140=PROCTHREAD_NAME([pid,tid]+名字串, NUL 结尾)
  线程状态事件号 = sys/states.h 的 STATE 值（RUNNING=1 READY=2 RECEIVE=5 INTR=16…）
  CONTROL:TIME(cls=1,ev=1): d1=时间戳高32位; BUFFEREND(ev=4): payload=0xe6e6e6e6
buffer 按 flush 顺序交错（跨 CPU），组内每 buffer 以 TIME+BUFFER 开头；
时间戳 32 位低位回绕（~68.7s@62.5MHz）由 TIME 事件+回绕检测恢复。
```

## 实现要点

- 纯 Python 3 标准库，host 侧运行，不依赖 libtraceparser/traceprinter
- 每个 CPU 独立按文件序重建时间线（同一 CPU 的 buffer 在文件中保序），
  输出时全局按时间戳归并（仿 ftrace trace 文件视图）
- 去重：内核对"无切换的继续运行"会重复发 THRUNNING，已正确过滤
  （实测 951 THRUNNING → 920 切换，31 次为重复，无幻影切换——已与
  traceprinter 原始解码交叉验证）
- 每 CPU 首个 THRUNNING 之前无上下文，prev 显示为 `swapper`（ftrace 惯例）
- fast 模式（无 -w）也能解析，但缺 prio/policy 且名字事件无字符串
  （comm 回退为 `pidN`），建议始终用 `-w`

## 测试

单元测试在 `tests/qnx_ftrace/test_qnx_ftrace.py`，共 15 个用例，覆盖头解析、时间戳回绕、
组合事件解码、名字解析、切换重建、抢占、去重、多 CPU、报告格式和过滤：

```bash
python3 -m unittest discover -s tests/qnx_ftrace    # Or run make test-unit from the repository root
```
