[English](testing.en.md) | [Chinese](testing.md)

# Testing

Output excerpts and diagnostic messages below are rendered in English for readability;
current tools may still print the original-language messages. Numerical data, addresses,
and identifiers are unchanged.

All qnx_debug_tool test code lives under `tests/`; each tool's directory contains only the tool's own source.
Run all commands in this document from the project root.

## Directory contents

```
tests/
├── Makefile
├── qmd/
│   ├── qmd_test.c        # C test program: 4 intentional leaks + 200 normal allocation/free iterations
│   ├── qmd_test_cxx.cpp  # C++ test program: 8 leak patterns; loop mode leaks repeatedly; hold mode stays in a fixed call chain
│   ├── bt_self_test.c    # Verify current-thread self-backtracing (unw_backtrace)
│   ├── qmd_sig_test.sh   # qmd: SIGUSR2-triggered leak-report integration test (requires target)
│   └── qmd_report_dir_test.sh   # qmd: report directory and fallback integration test, 4 cases (requires target)
├── qnx_backtrace/
│   ├── qbt_test.sh       # qbt: backtrace + symbolization integration test, 4 cases (requires target)
│   ├── test_qbt_symbolize.py   # qbt_symbolize.py unit tests (25)
│   └── testdata/io-sock_backtrace.txt   # Multithreaded capture sample (io-sock, 39 threads)
└── qnx_ftrace/
    └── test_qnx_ftrace.py      # qnx_ftrace.py unit tests (15)
```

Test programs are built into `build/` in the repository root, together with the other binaries (not committed to the repository), and deployed to `/tmp` on the target.

## Running tests

```bash
source <qnx-sdp-root>/qnxsdp-env.sh
export TARGET_HOST=root@<target-ip> TARGET_PASS=<password>
```

| Test | Command | Requires target | Contents |
|------|------|-------------|------|
| Unit tests | `make test-unit` | No | `test_*.py` in each directory under `tests/` |
| qbt integration tests | `make -C tests test-qbt` | Yes | `qnx_backtrace/qbt_test.sh` |
| qmd signal-trigger tests | `make -C tests test-signal` | Yes | `qmd/qmd_sig_test.sh` |
| qmd report directory tests | `make -C tests test-report-dir` | Yes | `qmd/qmd_report_dir_test.sh` |
| All | `make test` | Yes | All four above |

Unit tests require only Python 3.10+, not the QNX SDK.
The three on-target tests require their respective tools to have been deployed: `test-qbt` needs qbt,
and `test-signal` and `test-report-dir` need `libqmd.so`. Running `make deploy` once from the project root meets these
requirements; redeploy after the target reboots.

## Unit tests

| File | Count | Coverage |
|------|------|----------|
| `tests/qnx_backtrace/test_qbt_symbolize.py` | 25 | Symbol lookup in ELF files, finding ELF files by module name in directories, leak aggregation, C++ demangling, symbolization flow |
| `tests/qnx_ftrace/test_qnx_ftrace.py` | 15 | Header parsing, timestamp wraparound, combined-event decoding, name resolution, switch reconstruction, preemption, deduplication, multiple CPUs, report formatting, filtering |

Unit tests use Python's standard-library `unittest`; they can also be run with pytest:

```bash
python3 -m unittest discover -s tests/qnx_backtrace
python3 -m unittest discover -s tests/qnx_ftrace
```

## qbt integration tests

The script `tests/qnx_backtrace/qbt_test.sh` runs `qmd_test_cxx hold` on the target, keeping it in the
fixed call chain `_start ← main ← hold_outer ← hold_middle ← hold_inner`, then captures it with qbt:

| Case | ELF on target | qbt options | Checks |
|------|-----------------|----------|----------|
| 1a | Unstripped | `-c -f` | The target prints function names such as `[_ZL10hold_innerm.isra.0+0x30]`, not `[?+0x0]`; the symbolization script preserves these frames and demangles C++ names |
| 1b | Unstripped | `-c` | The target prints no function names; the host resolves them with `--lib` |
| 2a | Stripped | `-c -f` | These frames appear as `[?+0x0]` on the target; the host resolves them using the pre-strip ELF with a matching BuildID |
| 2b | Stripped | `-c` | The target prints only addresses; the host resolves them using the pre-strip ELF |

All 4 cases require the resolved call chain to be
`hold_inner(unsigned long) hold_middle(unsigned long) hold_outer() main _start`.

The host's `build/qmd_test_cxx` must come from the same build as the executable running on the
target. `make test-qbt` rebuilds and deploys every time, so the test itself ensures this. When the script
exits (including on failure), it stops the test process and removes `/tmp/qbt_test` on the target.

English rendering of output captured in case 2a (frames are `[?+0x0]` on the target after stripping, then gain function names after host-side resolution):

```
==== [stripped-f] on target: qbt -p 13545492 -c -f ====
  #0  0x0000001c43f02a10 qmd_test_cxx+0x1a10 (map 0) [?+0x0]
  #1  0x0000001c43f02a48 qmd_test_cxx+0x1a48 (map 0) [?+0x0]
  #2  0x0000001c43f02a80 qmd_test_cxx+0x1a80 (map 0) [?+0x0]
  #3  0x0000001c43f0279c qmd_test_cxx+0x179c (map 0) [?+0x0]
  #4  0x0000001c43f02938 qmd_test_cxx+0x1938 (map 0) [?+0x0]

==== [stripped-f] host-side symbolization ====
  #0  0x0000001c43f02a10 qmd_test_cxx+0x1a10 (map 0) [?+0x0] -> hold_inner(unsigned long) [clone .isra.0]+0x30
  #1  0x0000001c43f02a48 qmd_test_cxx+0x1a48 (map 0) [?+0x0] -> hold_middle(unsigned long) [clone .isra.0]+0x18
  #2  0x0000001c43f02a80 qmd_test_cxx+0x1a80 (map 0) [?+0x0] -> hold_outer() [clone .isra.0]+0x20
  #3  0x0000001c43f0279c qmd_test_cxx+0x179c (map 0) [?+0x0] -> main+0xac
  #4  0x0000001c43f02938 qmd_test_cxx+0x1938 (map 0) [?+0x0] -> _start+0x8c
```

Automated tests cover only a single-threaded C++ program. Multithreaded captures are not part of the
automated checks; sample output is in `tests/qnx_backtrace/testdata/io-sock_backtrace.txt`.

## qmd signal-trigger tests

The script `tests/qmd/qmd_sig_test.sh` starts `qmd_test_cxx loop` in the background on the target
(leaking once every 5 seconds by default), sends `SIGUSR2` 3 times, retrieves and checks the report
each time, then prints the test program's stderr and the symbolized leak aggregation. The leak interval
can be passed as an argument: `tests/qmd/qmd_sig_test.sh 2`.

| Check | Pass condition |
|--------|----------|
| Report is rewritten | The report's `# stats` line changes within (interval + 5) seconds after the signal |
| Trigger type | The trigger in the report header is `signal` |
| Test program output | The number of `qmd: ... (signal)` summary lines on stderr equals the number of signals sent |
| Leaks accumulate | Each report has more leaks than the preceding report |
| Process is not terminated | The test process still exists after the signal |
| Correct allocation site | The symbolized aggregation includes `loop_leak(int)` |

English rendering of measured output (5-second interval, showing only the relevant line for each test case):

```
Test program started: pid 7884820, one leak every 5s
Signal 1: report written after 1s, 28 leaks
Signal 2: report written after 1s, 29 leaks
Signal 3: report written after 1s, 30 leaks

==== Test program stderr ====
qmd: 28 leaks, 78872 bytes -> /tmp/qmd.7884820.txt (signal)
qmd: 29 leaks, 79896 bytes -> /tmp/qmd.7884820.txt (signal)
qmd: 30 leaks, 80920 bytes -> /tmp/qmd.7884820.txt (signal)

==== Leak aggregation from the last report (host-side symbolization) ====
  2      3       3072  qmd_test_cxx!loop_leak(int)+0x10
```

See [qmd.en.md](qmd.en.md) section 3.3 for additional allocations in the report and effects such as
signals interrupting `sleep`.

## qmd report directory tests

The script `tests/qmd/qmd_report_dir_test.sh` runs `qmd_test` 4 times on the target (it writes its
report on exit) and takes the report path from the summary line on stderr to check its directory.
Existing reports `/tmp/qmd.*.txt` and `/var/qmd.*.txt` on the target are removed.

| Case | Pass condition |
|------|----------------|
| No environment variable set | The report is `/tmp/qmd.<pid>.txt` |
| `QMD_REPORT_DIR` names a directory | The report is `qmd.<pid>.txt` in that directory |
| `QMD_REPORT_DIR` names a directory that does not exist | The report is `/var/qmd.<pid>.txt`, and stderr states which directory was replaced by `/var` |
| Both `QMD_DUMP_FILE` and `QMD_REPORT_DIR` set | The report is the file named by `QMD_DUMP_FILE` |

The third case simulates an unusable directory with one that does not exist. An unusable `/tmp`
itself (read-only or full, for example) takes the same code path, but the test does not create that
condition. See section 3.2 of [qmd.md](qmd.md) for usage.

## Test programs for manual validation

`qmd_test`, `qmd_test_cxx` (without arguments), and `bt_self_test` are not automated tests; use them
to validate qmd's detection manually. First run `make -C tests deploy`, then run on the target:

```bash
LD_PRELOAD=/tmp/libqmd.so QMD_OPTIONS="leak_track,backtrace=16,verbose" /tmp/qmd_test
LD_PRELOAD=/tmp/libqmd.so QMD_OPTIONS="leak_track,backtrace=16" /tmp/qmd_test_cxx
/tmp/bt_self_test
```

See [qmd.en.md](qmd.en.md) section 3.3 for each program's expected output.
