[English](README.en.md) | [Chinese](README.md)

# Documentation Index

Detailed tool documentation lives in `docs/`. For the project overview, see the
[root README](../README.en.md).

| Document | Contents |
|----------|----------|
| [adb.en.md](adb.en.md) | adb: unauthenticated TCP connections from QNX to Android, shells, protocol structure, building, deployment, and emulator integration |
| [qbt.en.md](qbt.en.md) | qbt process/thread backtraces: architecture, implementation details, capture and symbolization, output format, troubleshooting, and known limitations |
| [qmd.en.md](qmd.en.md) | qmd memory leak detection: architecture, implementation details, usage, report symbolization and aggregation, known limitations, and verification records |
| [qnx_ftrace.en.md](qnx_ftrace.en.md) | qnx_ftrace scheduling trace analysis: QNX-to-ftrace event mapping, usage, and the `.kev` binary format |
| [testing.en.md](testing.en.md) | Tests: directory layout, execution, coverage, and expected output |
| [qnx-notes.en.md](qnx-notes.en.md) | QNX platform notes: pitfalls encountered while developing these tools |

Source locations:

| Directory | Contents |
|-----------|----------|
| `qnx_adb/` | Minimal adb: `src/main.c`, `src/adb.c`, `src/adb.h` |
| `qnx_backtrace/` | `qbt.c` (target), `qbt_symbolize.py` (host) |
| `qmd/` | `qmd.c`, built as `libqmd.so` |
| `qnx_ftrace/` | `qnx_ftrace.py` |
| `tests/` | Test programs, integration scripts, and unit tests |

## Suggested Reading Order

- Get started quickly: read “Quick Start” in the [root README](../README.en.md),
  then the usage section of the relevant tool document.
- Run a shell on Android from QNX: [adb.en.md](adb.en.md).
- Debug memory leaks: [qmd.en.md](qmd.en.md), section 3.2 (running) → 3.4
  (symbolization and aggregation) → 3.5 (notes on interpreting reports).
- Find where a process is stuck: [qbt.en.md](qbt.en.md), section 3.2 (capture on
  the target) → 3.4 (symbolize on the host).
- Analyze CPU usage and scheduling: the usage section of
  [qnx_ftrace.en.md](qnx_ftrace.en.md).
- Modify code or add features: [qnx-notes.en.md](qnx-notes.en.md) and
  [CONTRIBUTING.en.md](../CONTRIBUTING.en.md).
