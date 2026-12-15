[English](qnx_ftrace.en.md) | [Chinese](qnx_ftrace.md)

# qnx_ftrace — QNX scheduling trace tool (modeled on Linux ftrace)

Parses kernel traces (.kev) captured by QNX `tracelogger` and reconstructs a Linux ftrace /
trace-cmd-style **sched_switch scheduling report**: per-CPU records of which process/thread
ran on which core, when it ran, and why it gave up the CPU.

The source is in `qnx_ftrace/` (`qnx_ftrace.py`, which runs on the host); see
[testing.en.md](testing.en.md) for unit tests. Run all host-side commands in this document from the project root.

## How it works (QNX → ftrace event mapping)

| ftrace concept | QNX equivalent |
|---|---|
| `sched_switch` next | `THREAD:THRUNNING` (thread starts running on a CPU; wide mode includes prio/policy) |
| `sched_switch` prev_state | Outgoing thread's blocking event (`THRECEIVE`→S, `THINTR`→D, `THREADY`→R preemption, `THDEAD`→X…) |
| `sched_wakeup` (`--wakeup`) | `THREAD:THREADY` (a non-running thread becomes ready) |
| `comm` | `PROCESS:PROCTHREAD_NAME` (thread name, such as `idle_cpu_0` or `clock_cpu_1`); falls back to the process name (`PROCCREATE_NAME`) |
| `<idle>-0` | The `idle_cpu_N` threads of pid=1 (QNX idle threads are kernel threads) |

## Usage

```bash
# 1. Capture on the target (must use -w wide mode: fast mode lacks prio/policy and strings in name events)
ssh root@<target-ip> "tracelogger -w -s 3 -f /tmp/sched.kev"

# 2. Copy back to the host (run from the project root)
scp root@<target-ip>:/tmp/sched.kev .

# 3. Generate an ftrace-style report
python3 qnx_ftrace/qnx_ftrace.py sched.kev                 # Write to stdout
python3 qnx_ftrace/qnx_ftrace.py sched.kev -o sched.txt    # Write to a file
python3 qnx_ftrace/qnx_ftrace.py sched.kev --cpu 1         # Show only CPU1
python3 qnx_ftrace/qnx_ftrace.py sched.kev --pid 143372    # Only switches involving this process
python3 qnx_ftrace/qnx_ftrace.py sched.kev --tid 16        # Show only this thread
python3 qnx_ftrace/qnx_ftrace.py sched.kev --last 1        # Show only the last 1 second
python3 qnx_ftrace/qnx_ftrace.py sched.kev --wakeup        # Include sched_wakeup lines

# Show all options
python3 qnx_ftrace/qnx_ftrace.py -h
```

## Example output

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

The leading `comm-tid` follows ftrace style (comm = thread name, number = QNX tid).
The `prev_state` letters follow ftrace conventions (R running/preempted, S interruptible sleep,
D uninterruptible, T stopped, X exited); parentheses contain the specific QNX state.
`policy` uses QNX numbering (note the differences from Linux: `SCHED_OTHER=3`, and kernel IST
threads use `SCHED_HIGH_PRIORITY_IST=8`).

## .kev binary format (reverse-engineered and verified in practice)

```
<Text header TRACE_KEY::VALUE... (no newlines; KEY must not contain "TRACE_"/"::")>
<syspage blob, length = SYSPAGE_LEN>
<Continuous stream of 16-byte slots>  Each slot: u32 header + u32 d0,d1,d2
  header[31:30]: 0=simple 1=CB combined start 2=CC combined continuation 3=CE combined end
  header[29:24]: CPU number; [14:10]: class (4=process/thread); [9:0]: event
  Simple event: d0=low 32 timestamp bits, (d1,d2)=payload
  Wide event: CB..CE chain, payload=(d1,d2)×N; THREAD state event = [pid,tid,prio,policy]
  Process event numbers: 0x40=PROCCREATE 0x80=DESTROY 0xC0=CREATE_NAME(word1=pid+path string)
                        0x140=PROCTHREAD_NAME([pid,tid]+name string, NUL-terminated)
  Thread state event number = STATE value in sys/states.h (RUNNING=1 READY=2 RECEIVE=5 INTR=16…)
  CONTROL:TIME(cls=1,ev=1): d1=high 32 timestamp bits; BUFFEREND(ev=4): payload=0xe6e6e6e6
Buffers are interleaved in flush order (across CPUs); each buffer in a group starts with TIME+BUFFER.
Wraparound of the low 32 timestamp bits (~68.7s@62.5MHz) is recovered using TIME events and wraparound detection.
```

## Implementation notes

- Uses only the Python 3 standard library; runs on the host without libtraceparser/traceprinter.
- Reconstructs a timeline independently for each CPU in file order (buffers for the same CPU retain their
  order in the file), then merges all output by timestamp, like the ftrace trace-file view.
- Deduplication: the kernel emits repeated THRUNNING events when a thread continues running without a
  switch. These are correctly filtered (measured: 951 THRUNNING → 920 switches, with 31 duplicates and
  no phantom switches; cross-checked against raw traceprinter decoding).
- No context is available before the first THRUNNING on each CPU, so prev is shown as `swapper`
  (the ftrace convention).
- Fast mode (without -w) can also be parsed, but lacks prio/policy and strings in name events
  (comm falls back to `pidN`). Always using `-w` is recommended.

## Tests

The 15 unit tests in `tests/qnx_ftrace/test_qnx_ftrace.py` cover header parsing, timestamp wraparound,
combined-event decoding, name resolution, switch reconstruction, preemption, deduplication, multiple CPUs,
report formatting, and filtering:

```bash
python3 -m unittest discover -s tests/qnx_ftrace    # Or run make test-unit from the project root
```
