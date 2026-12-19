[English](CHANGELOG.en.md) | [Chinese](CHANGELOG.md)

# Changelog

This file records changes to qnx_debug_tool. Its format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and version numbers follow
[Semantic Versioning](https://semver.org/).

## [Unreleased]

### Added

- Support multiple concurrent adb shells with independent workers and TCP
  connections. Reap each session separately; disconnect/kill-server clean up all
  sessions, while a single-session failure leaves other sessions unaffected.

- Fall back through `/tmp`, `/var`, and the current directory for adb runtime
  files, print failed paths and reasons, and keep server/client path selection
  consistent. Show `QADB_RUNTIME_DIR` guidance and an override example in
  `adb -h` and when no runtime directory can be used.

- Add `root` to minimal adb: request Android's root service and reconnect with a
  bounded timeout after adbd restarts, without new library dependencies. Return
  a nonzero status on Android rejection or reconnection failure.

- Bilingual Chinese/English documentation and language-switch navigation;
  standardized code comments and docstrings in English.
- Minimal adb `qnx_adb`: unauthenticated TCP connect and interactive/non-interactive
  shells on QNX8, integrated with the shared QNX build and deployment workflow.
  See [docs/adb.en.md](docs/adb.en.md).

- qmd can now take the report directory from the environment variable `QMD_REPORT_DIR`
  (default `/tmp`). When the report cannot be created there, it is written to `/var` instead and a
  notice is printed on stderr. `QMD_DUMP_FILE` still names the full report path. Added the
  on-target test `make -C tests test-report-dir`.
- `qbt_symbolize.py --lib` now takes directories: separate several with ':' and '~' is expanded,
  for example `--lib ~/qnx800:~/workspace/qnx/qnx_debug_tool/build`. Each directory and its
  subdirectories are searched by module file name, so `--lib NAME=PATH` is no longer needed for
  each module. Modules whose ELF is not found are still listed at the end of the output.

### Changed

- All binaries (`qbt`, `libqmd.so`, `adb`, and the test programs) are now built into `build/`
  at the repository root instead of each tool's source directory. The location is defined as
  `BUILD_DIR` in `mk/qnx.mk`; change it with `make BUILD_DIR=<dir>`, and `make clean` removes
  the whole directory.
- Moved tool documentation from per-directory `README.md` files into `docs/`:
  `qbt.md`, `qmd.md`, `qnx_ftrace.md`, and `testing.md`. Added a documentation index
  and QNX platform notes. Content changes are minor: mainly consistent command
  working directories and consolidated testing instructions in `testing.md`.
  English companions are linked from the [documentation index](docs/README.en.md).

## [1.0.0] - 2026-12-08

Initial release.

### qbt (`qnx_backtrace/`)

- Capture stacks for all threads in any QNX process using libbacktrace
  `BT_PROCESS` mode; output module + offset and memory mappings with BuildID.
- `-c` freezes a snapshot (SIGSTOP → backtrace → SIGCONT); `-f` prints function
  names directly on the target. Also supports filtering by process name / tid,
  memory-mappings-only output, and periodic sampling.
- `qbt_symbolize.py`: symbolize qbt output as function + offset on the host,
  allowing stripped target ELF files. Automatically locate ELF files in the SDK
  by module name and BuildID; demangle C++ names using `c++filt`.

### qmd (`qmd/`)

- Preload `libqmd.so` with LD_PRELOAD to intercept the malloc family and record
  each allocation's size, thread, and allocation-site stack.
- Write leak reports to `/tmp/qmd.<pid>.txt` at process exit (atexit) or upon
  receiving `SIGUSR2`.
- `qbt_symbolize.py --leaks` aggregates leaks by allocation site, reporting counts,
  bytes, and sample stacks.

### qnx_ftrace (`qnx_ftrace/`)

- Parse kernel traces (`.kev`) captured by `tracelogger` and output ftrace-style
  `sched_switch` scheduling reports.
- Support `--cpu`, `--pid`, `--tid`, `--last`, and `--wakeup` filtering/output options.

### Tests (`tests/`)

- 17 unit tests for `qbt_symbolize.py` and 15 for `qnx_ftrace.py`.
- qbt integration tests: capture and verify call chains from both unstripped and
  stripped C++ test programs, for a total of 4 cases.
- qmd signal-triggered tests: send 3 successive `SIGUSR2` signals to a continuously
  leaking test program and verify each report.
- C / C++ test programs: `qmd_test`, `qmd_test_cxx`, and `bt_self_test`.

### Project Infrastructure

- Top-level `Makefile`: unified entry point for building, deployment, testing,
  and style checks.
- Style configuration: `.clang-format`, `.editorconfig`, and `pyproject.toml`
  (black and ruff).
- GitHub Actions CI: style checks and host-side unit tests.

[1.0.0]: https://github.com/8yanghao/qnx_debug_tool/releases/tag/v1.0.0
