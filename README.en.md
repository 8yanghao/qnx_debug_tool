[English](README.en.md) | [Chinese](README.md)

# QNX Debug Tool

[![CI](https://github.com/8yanghao/qnx_debug_tool/actions/workflows/ci.yml/badge.svg)](https://github.com/8yanghao/qnx_debug_tool/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)

Process debugging tools for QNX SDP 8.0 (aarch64le) targets. Current version:
**1.0.0**; see the [changelog](CHANGELOG.en.md).

## Tools

| Tool | Runs on | Purpose | Documentation |
|------|---------|---------|---------------|
| **qbt** | Target | Capture stacks for all threads in any process (`-c` freezes a snapshot); output module + offset and BuildID | [docs/qbt.en.md](docs/qbt.en.md) |
| **qbt_symbolize.py** | Host | Symbolize qbt output and qmd leak reports as function + offset; aggregate leaks | [docs/qbt.en.md](docs/qbt.en.md) |
| **adb** | Target (QNX) | Connect to Android over unauthenticated TCP; interactive shells, remote commands, exit codes, and adb root | [docs/adb.en.md](docs/adb.en.md) |
| **qmd** | Target (LD_PRELOAD) | Detect memory leaks by recording each allocation's stack; report on exit or SIGUSR2 | [docs/qmd.en.md](docs/qmd.en.md) |
| **qnx_ftrace** | Host | Convert kernel traces (.kev) captured by `tracelogger` into ftrace-style scheduling reports | [docs/qnx_ftrace.en.md](docs/qnx_ftrace.en.md) |

qbt and qmd output addresses on the target, so target ELF files may be stripped.
Function names are resolved on the host using the matching ELF files with symbols.

## Repository Layout

```text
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

## Requirements

| Component | Requirement |
|-----------|-------------|
| Host | Linux, Python 3.10+ (scripts use only the standard library), `make`, `sshpass` |
| QNX SDK | QNX SDP 8.0, including the `qcc -Vgcc_ntoaarch64le` cross-toolchain |
| Target | QNX SDP 8.0, aarch64le, accessible over SSH |

Pass target credentials through environment variables only; do not store them in
this repository:

```bash
export TARGET_HOST=root@<target-ip>
export TARGET_PASS=<password>
```

Here and below, `<password>` is a password placeholder. Deployment and on-target tests
fail with an explanatory error if these two variables are not set.

## Quick Start

```bash
source <qnx-sdp-root>/qnxsdp-env.sh    # Export QNX_HOST / QNX_TARGET / qcc
export TARGET_HOST=root@<target-ip> TARGET_PASS=<password>

make deploy        # Deploy runtime libraries + qbt + libqmd.so + adb + test programs
make test-unit     # Host unit tests (no target required)
make test          # Unit tests + on-target tests
```

Replace `<qnx-sdp-root>` with the QNX SDP root directory.

### Make Targets

| Target | Purpose |
|--------|---------|
| `make` / `make all` | Build qbt, libqmd.so, and adb |
| `make qnx_adb` | Build only adb |
| `make clean` | Remove the `build/` directory |
| `make deploy` | Deploy to `/tmp` on the target and install runtime libraries in `/system/lib` |
| `make test-unit` | Symbolization and ftrace unit tests (no target required) |
| `make test` | Unit tests + on-target qbt tests + qmd signal-triggered and report-directory tests |
| `make lint` | Style checks (ruff / black / clang-format / shellcheck) |
| `make format` | Automatically format code |

The `libbacktrace.so.1` and `libunwind-*` libraries required by qbt are not in the
target boot image. `make deploy` copies them from the SDK into `/system/lib`.
**The target restores `/system/lib` on reboot**, so rerun `make deploy` afterward.

## Usage Overview

See each tool's documentation for full usage. The most common commands are below.

### adb — Connect to Android from QNX

The Android device must already have legacy TCP adbd enabled and authentication
disabled. Shell requires `shell_v2`; root requires an Android build that permits it.

```sh
# Build on the host; configure TARGET_HOST / TARGET_PASS for standalone deployment
make qnx_adb
make -C qnx_adb deploy-bin

# On the QNX target
/tmp/adb -h
/tmp/adb connect <Android-IP>:5555
/tmp/adb shell
/tmp/adb shell uname -a
/tmp/adb root             # Restart adbd as root if permitted, then reconnect automatically
/tmp/adb shell id
/tmp/adb disconnect
/tmp/adb kill-server
```

Dependencies are limited to QNX libc, libsocket, and the compiler runtime. USB,
authentication, TLS, pairing, push/pull, and install are not supported. Only one
device is selected at a time; multiple concurrent shells are supported. Use unauthenticated connections only
on isolated development networks. See [docs/adb.en.md](docs/adb.en.md) for emulator
integration through a TCP proxy on a PC.

### qmd — Memory Leak Detection

Preload `libqmd.so` with LD_PRELOAD to intercept the malloc family and record each
allocation's size and allocation-site stack. A leak report is written when the
process exits or receives SIGUSR2.

```bash
# On the target: basic usage (automatically report at exit)
LD_PRELOAD=/tmp/libqmd.so QMD_OPTIONS="leak_track,backtrace=16,verbose" ./your-app

# Long-running process: request a snapshot (handled at the next allocation without stopping the process)
kill -USR2 <pid>          # stderr: qmd: N leaks, M bytes -> /tmp/qmd.<pid>.txt (signal)
```

Retrieve the report on the host and aggregate allocation counts and bytes by
allocation site:

```bash
scp root@<target-ip>:/tmp/qmd.<pid>.txt .
python3 qnx_backtrace/qbt_symbolize.py --leaks --top 20 --stacks qmd.<pid>.txt
```

### qbt — Process/Thread Backtraces

Capture thread stacks for any process on the target using libbacktrace
`BT_PROCESS` mode.

```bash
# On the target
/tmp/qbt -p <pid|name> -c               # Frozen snapshot (SIGSTOP → backtrace → SIGCONT)
/tmp/qbt -p <pid> -m                    # Show memory mappings only
/tmp/qbt -p <pid> -n 5 -i 1000          # Take 5 samples at 1s intervals
/tmp/qbt -p <pid> -c -f                 # Print function names on the target (if the ELF has symbols)

# Symbolize on the host
ssh root@<target-ip> "/tmp/qbt -p <process-name> -c" | python3 qnx_backtrace/qbt_symbolize.py
```

`<process-name>` is a process-name placeholder. `qbt_symbolize.py` locates ELF files with
symbols in the SDK by module name and BuildID. For your own executables and shared
libraries outside the SDK, use `--lib DIR:DIR` to name the directories that hold them (searched
with their subdirectories by module file name). The target ELF
may be stripped; provide the same ELF from before stripping. Capturing pauses the
process for about 0.2 s, with or without `-c`.

### qnx_ftrace — Scheduling Trace Analysis

```bash
ssh root@<target-ip> "tracelogger -w -s 3 -f /tmp/sched.kev"    # Capture on the target (-w is required)
scp root@<target-ip>:/tmp/sched.kev .
python3 qnx_ftrace/qnx_ftrace.py sched.kev --wakeup
```

Produces a Linux ftrace-style `sched_switch` report showing which thread ran on
which CPU, and when and why it yielded the CPU.

## Tests

Test code lives in `tests/`. Unit tests run on the host; integration tests require
a target connection. See [docs/testing.en.md](docs/testing.en.md) for coverage.

```bash
make test-unit     # qbt_symbolize.py and qnx_ftrace unit tests
make test          # Also run on-target qbt tests (4 cases) and qmd SIGUSR2-triggered tests
```

adb currently has no host tests. Acceptance for the minimal QNX adb addition is a
successful QNX build; no new adb tests or CI jobs are required.

## Documentation

Detailed tool documentation is indexed under [`docs/`](docs/README.en.md):

| Document | Contents |
|----------|----------|
| [docs/adb.en.md](docs/adb.en.md) | adb: unauthenticated TCP, shells, background server, protocol structure, building, deployment, and emulator integration |
| [docs/qbt.en.md](docs/qbt.en.md) | qbt: architecture, implementation details, capture and symbolization, output format, troubleshooting, and known limitations |
| [docs/qmd.en.md](docs/qmd.en.md) | qmd: architecture, implementation details, usage, report symbolization and aggregation, known limitations, and verification records |
| [docs/qnx_ftrace.en.md](docs/qnx_ftrace.en.md) | qnx_ftrace: QNX-to-ftrace event mapping, usage, and the `.kev` binary format |
| [docs/testing.en.md](docs/testing.en.md) | Test layout, execution, and coverage |
| [docs/qnx-notes.en.md](docs/qnx-notes.en.md) | QNX platform notes: pitfalls encountered while developing these tools |

## Contributing

See [CONTRIBUTING.en.md](CONTRIBUTING.en.md) for style, commit conventions, and
testing. CI runs only host-side style checks and unit tests. Cross-compilation and
on-target tests must run locally in an environment with the QNX SDK and a target.

## License

The main project uses the [MIT License](LICENSE). The added `qnx_adb/` retains
Apache-2.0; see [qnx_adb/LICENSE](qnx_adb/LICENSE).
