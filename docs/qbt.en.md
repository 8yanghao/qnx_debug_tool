[English](qbt.en.md) | [Chinese](qbt.md)

# qbt — QNX Process and Thread Backtrace Tool

Output excerpts and diagnostic messages below are rendered in English for readability;
current tools may still print the original-language messages. Numerical data, addresses,
and identifiers are unchanged.

Capture the call stacks of all threads in any process on QNX (SDP 8.0, aarch64le). The source is in `qnx_backtrace/` and consists of two components:

| Component | Runs on | Purpose |
|-----------|---------|---------|
| `qbt` (`qbt.c`) | target | Attaches to the target process through `/proc/<pid>/ctl`, unwinds each thread using libbacktrace's `BT_PROCESS` mode, and outputs `module+offset` and a memory map with BuildIDs |
| `qbt_symbolize.py` | host | Resolves qbt output (or qmd leak reports) to `function+offset` and can aggregate qmd leaks |

qbt only outputs addresses, so the ELF files on the target can be stripped; function names are resolved on the host using ELF files with symbols. If the ELF files on the target contain symbols, `-f` can also print function names directly on the target.

Unless otherwise stated, run the commands in this document from the project root.

## 1. Architecture

```
target                                              host
┌──────────────────────────────────────┐    ┌─────────────────────────────────────────────────┐
│  Target process                      │    │  qbt_symbolize.py                               │
│                                      │    │                                                 │
│  qbt -p <pid|name> [-c] [-f]           │    │  ① Parse "# map" lines                           │
│   ├─ /proc/<pid>/ctl                  │    │     Find ELF by module name (--lib/SDK)     │
│   │   DCMD_PROC_MAPDEBUG_BASE         │    │     Check BuildID                               │
│   │   DCMD_PROC_THREADCTL             │    │  ② Parse stack frame lines                       │
│   │   DCMD_PROC_TIDSTATUS             │    │     Frames named on target → preserve unchanged  │
│   ├─ SIGSTOP (-c only)                │───▶│     Other frames → look up offset in ELF symbols │
│   ├─ bt_init_accessor(BT_PROCESS)     │ssh │  ③ Demangle C++ names with c++filt                │
│   │   bt_get_backtrace()              │    │  ④ qmd reports: --leaks groups by allocation site │
│   ├─ bt_load_memmap()                 │    │                                                 │
│   │   bt_translate_addrs()            │    │  ELF: supplied by SDK / specified with --lib     │
│   ├─ unw_nto_get_proc_name (-f)       │    │  (symtab → .sym companion file → dynsym)          │
│   └─ SIGCONT (-c only)                │    │                                                 │
└──────────────────────────────────────┘    └─────────────────────────────────────────────────┘
```

The capture procedure (`dump_process`):

1. Open `/proc/<pid>/ctl` and obtain the executable path using `DCMD_PROC_MAPDEBUG_BASE`.
2. Obtain the target process's memory map using `bt_init_accessor(BT_PROCESS, pid, tid=1)` + `bt_load_memmap`.
3. `list_threads` enumerates threads one by one starting at tid 1 using `DCMD_PROC_TIDSTATUS`.
4. With `-c`, first send `SIGSTOP` to the entire process and wait up to 200 ms for all threads to become STOPPED.
5. Print the `=== pid ...` header and the `# map N path vaddr= reloc= buildid=` memory map (read the ELF BuildID once per mapping).
6. For each thread: `bt_init_accessor(BT_PROCESS, pid, tid)` → `bt_get_backtrace` → `bt_translate_addrs` converts PCs to `module+link-time virtual address`; with `-f`, also call `unw_nto_get_proc_name` to obtain function names.
7. Resume the process with `SIGCONT` (when using `-c`). The process is also resumed if qbt is killed by a signal or exits abnormally: `atexit(thaw)` plus handlers for SIGINT/SIGTERM/SIGSEGV and other signals.

Module breakdown of `qbt.c`:

| Function | Purpose |
|----------|---------|
| `main` | Parses arguments, samples in a loop according to `-n`/`-i`, and calls `dump_process` for each process |
| `resolve_targets` | Treats a numeric `-p` argument as a pid; otherwise traverses `/proc` and matches executable names (basenames) |
| `dump_process` | Capture procedure for one process (steps 1–7 above) |
| `freeze` / `thaw` / `on_fatal_signal` | SIGSTOP / SIGCONT for `-c` and protection against abnormal exit |
| `list_threads` | Enumerates threads |
| `proc_exe_path`, `thread_name`, `open_ctl` | procfs helpers |
| `dump_thread` | Unwinds one thread and prints its stack frames |
| `print_mmap`, `read_buildid` | Prints the memory map; reads the ELF `NT_GNU_BUILD_ID` note |

Module breakdown of `qbt_symbolize.py` (standard library only, no third-party dependencies):

| Class / function | Purpose |
|------------------|---------|
| `ElfInfo` | Parses ELF64: BuildID and symbol tables (`symtab`, falling back to `dynsym`); `lookup(address)` returns `function name, offset within function` |
| `ModuleResolver` | Finds ELF files by module basename: the directories given with `--lib` (with their subdirectories) → the SDK's `target/qnx/<arch>/{lib,usr/lib,bin,sbin,usr/bin,usr/sbin,lib/dll,usr/libexec}` → current directory; prefers matching BuildIDs |
| `Demangler` / `demangle_frame` | Invokes the host's `c++filt` to demangle C++ names, caching by name |
| `LeakAggregator` | `--leaks`: combines qmd leak records by allocation site, accumulating counts and bytes |
| `symbolize` | Main processing flow: recognizes `# map`, stack frame, and `--- leak` lines one line at a time |
| `main` | Command-line arguments |

## 2. Implementation Details

- **The offset is the ELF virtual address.** `module+0xoff` in a stack frame is `PC - mapping base` (reloc), equal to the link-time ELF virtual address. It can therefore be used directly for symbol-table lookup or passed directly to `addr2line`.
- **BuildIDs ensure that the ELF files match.** qbt reads `NT_GNU_BUILD_ID` for each mapping. The symbolizer prefers candidate ELF files with matching BuildIDs; on a mismatch it warns and resolves anyway, so the result is for reference only. `strip` does not change the BuildID, so the pre-strip ELF can symbolize the stripped program.
- **`-c` freezes before unwinding.** Without freezing, threads continue running, so stacks from different threads may be inconsistent, and even one thread's stack may change during unwinding. `-c` freezes the entire process with SIGSTOP, then sends SIGCONT after capture, waiting up to 200 ms for all threads to stop.
- **Function names for `-f` come from libunwind-nto.** libbacktrace itself does not look up symbol names (`bt_sprnf_addrs` can only format addresses, files, and offsets). `qbt -f` uses the lower-level `unw_nto_get_proc_name`, which reads the ELF files mapped by the target process (searching symtab, dynsym, then `.gnu_debugdata`). If an ELF on the target has no symbol table, that frame prints `[?+0x0]`.
- **`BT_PROCESS` is the accessor available on QNX 8.** `bt_init_accessor` with `BT_SELF`/`BT_THREAD` returns EINVAL (in-process self-unwinding must instead use `unw_backtrace()` from `libunwind.so.8`, as qmd does).
- **Large arrays must not go on the stack.** The thread status table has 4096 entries (about 750 KB). Placing it on a function's stack triggers SIGDOOM on function entry, so it is declared `static`.
- **`bt_sprn_memmap` is a stub in SDP 8.0's libbacktrace** (it only executes `return 0`, without writing to the buffer). qbt prints its own `# map` lines, including the BuildIDs needed for symbolization.
- **Two symbolization results.** Frames resolved on the host have `-> function+offset` appended to the line. Frames already named on the target with `-f` are preserved, with C++ names demangled in place inside the brackets and no extra suffix. Thus the same command handles output from both `qbt -f` and qbt without `-f`.
- **C++ names.** Symbol tables contain mangled names (`_Z11leak_stringv`); the script demangles them with the host's `c++filt` (one invocation per distinct name, with caching). If `c++filt` is not installed on the host, or `--no-demangle` is specified, mangled names are preserved. Demangled GCC clone functions (`.isra.0`, `.constprop.0`) include a `[clone .isra.0]` annotation.

## 3. Usage

### 3.1 Build and Deploy

```bash
source <qnx-sdp-root>/qnxsdp-env.sh
export TARGET_HOST=root@<target-ip> TARGET_PASS=<password>   # Target login information
make -C qnx_backtrace deploy    # Build + deploy runtime libraries + install qbt at /tmp/qbt on target
```

Make targets under `qnx_backtrace/`:

| Target | Purpose |
|--------|---------|
| `make` | Build only; output is `build/qbt` in the repository root (aarch64le by default; use `make ARCH=x86_64` to change architecture) |
| `make deploy` | Build, deploy runtime libraries to `/system/lib`, and deploy qbt to `/tmp` |
| `make deploy-libs` | Deploy runtime libraries only |
| `make deploy-bin` | Deploy qbt only |
| `make test` | Validate qbt on the target (see [testing.en.md](testing.en.md)) |

After the target reboots, `/system/lib` is reset and qbt's dependencies `libbacktrace.so.1`, `libunwind-nto.so.0`, and `libunwind-aarch64.so.8` are lost. Run `make deploy` again after every reboot. Running `make deploy` from the project root restores qbt, libqmd.so, runtime libraries, and test programs in one step; this is normally the simplest option.

### 3.2 Capture on the Target

```
qbt -p <pid|name> [options]
  -p <pid|name>   Target process; repeatable; name matches the executable name
  -t <tid>        Unwind only the specified thread (default: all)
  -d <depth>      Maximum stack depth (default: 64)
  -n <count>      Number of samples (default: 1)
  -i <ms>         Sampling interval (default: 1000)
  -c              Freeze the process with SIGSTOP first, then SIGCONT after unwinding
  -m              Print only the memory map
  -r              Compact output (pidin backtrace format, without the "=== pid" header)
  -B              Do not read BuildIDs
  -f              Resolve function names on the target
```

Common commands:

```bash
/tmp/qbt -p <pid> -c                  # Capture once after freezing; the most common usage
/tmp/qbt -p io-sock -c                # Select by process name
/tmp/qbt -p <pid> -c -f               # Also print function names on the target
/tmp/qbt -p <pid> -c -t 5             # Only tid 5
/tmp/qbt -p <pid> -n 5 -i 1000        # Capture once per second, 5 times (look for recurring stacks)
/tmp/qbt -p <pid> -m                  # Only inspect loaded modules
/tmp/qbt -p <pid> -c > /tmp/bt.txt    # Save to a file for later copying to the host and symbolization
```

Capture is also possible without `-c`, but the target process continues running during unwinding, so stacks may be inconsistent.

The target process pauses briefly during capture. Measurements using a test program that prints a timestamp every millisecond showed no output for 180~210 ms during a single capture. The same pause occurred without `-c`, while another identical program that was not being captured was unaffected. The reason for the pause without `-c` has not been determined. Account for this roughly 0.2 s pause when inspecting timing-sensitive processes.

### 3.3 Output Format

Actual output for the unstripped C++ test program `qmd_test_cxx` (`qbt -p <pid> -c -f`):

```
=== pid 11653140 (/tmp/qbt_test/qmd_test_cxx) threads: 1 time: 2026-12-07 16:19:36.583 [coherent]
--- tid 1 "" RUNNING prio 10
  #0  0x000000413966fa10 qmd_test_cxx+0x1a10 (map 5) [_ZL10hold_innerm.isra.0+0x30]
  #1  0x000000413966fa48 qmd_test_cxx+0x1a48 (map 5) [_ZL11hold_middlem.isra.0+0x18]
  #2  0x000000413966fa80 qmd_test_cxx+0x1a80 (map 5) [_ZL10hold_outerv.isra.0+0x20]
  #3  0x000000413966f79c qmd_test_cxx+0x179c (map 5) [main+0xac]
  #4  0x000000413966f938 qmd_test_cxx+0x1938 (map 5) [_start+0x8c]
```

| Field | Meaning |
|-------|---------|
| `=== pid ... threads: N time: ... [coherent]` | Process, thread count, capture time; `[coherent]` indicates `-c` |
| `# map N path vaddr=0x.. reloc=0x.. buildid=..` | Memory map; `N` is the mapping index; `buildid=-` means unavailable or `-B` was specified |
| `--- tid 1 "" RUNNING prio 10` | Thread ID, thread name, thread state, priority. States include RUNNING, RECEIVE, NANOSLEEP, MUTEX, SEM, and others |
| `#0 0x... qmd_test_cxx+0x1a10 (map 5)` | Frame number, PC, `module+offset`, mapping index |

- `#0` is the innermost frame. The offset `0x1a10` is a link-time virtual address.
- Mapping indices can differ between captures of the same process (the same program may be `(map 0)` in one capture and `(map 5)` in another). Use the `# map` lines from the same output.
- Without `-f`, there are no brackets; addresses outside all mappings print as `#0 0x... ??`.
- With `-f`, brackets contain the function name resolved on the target plus the offset within that function; `[?+0x0]` means the ELF on the target has no symbol table.

### 3.4 Symbolize on the Host

```bash
# Pipe directly
ssh root@<target-ip> "/tmp/qbt -p io-sock -c" | python3 qnx_backtrace/qbt_symbolize.py

# Process a saved output file
scp root@<target-ip>:/tmp/bt.txt .
python3 qnx_backtrace/qbt_symbolize.py bt.txt
```

Excerpt of symbolized output from `tests/qnx_backtrace/testdata/io-sock_backtrace.txt` (io-sock, 39 threads):

```
--- tid 1 "" NANOSLEEP prio 21
  #0  0x000000504b2302d8 libc.so.6+0x502d8 (map 5) -> SignalWaitinfoMask+0x8
  #1  0x0000001b55afa25c io-sock+0xa425c (map 0) -> main+0x55c
  #2  0x0000001b55afa7ec io-sock+0xa47ec (map 0) -> _start+0x8c
```

```
python3 qnx_backtrace/qbt_symbolize.py [options] [file|-]    # Read stdin if no filename is given
  --lib DIR:DIR     Directories holding ELF files; repeatable; separate several with ':' and
                    '~' is expanded. Each directory and its subdirectories are searched by module file name
  --sdk DIR         SDP root directory (default: $QNX_HOME)
  --arch ARCH       Architecture directory name (default: aarch64le)
  --re-resolve      Re-resolve frames already named on target with -f using the host ELF
  --leaks           Aggregate qmd leak reports (see qmd.en.md for qmd usage)
  --top N           With --leaks: show the top N allocation sites by bytes (default: 20)
  --stacks          With --leaks: include one sample backtrace per allocation site
  --qmd-lib NAME    With --leaks: qmd library name to skip (default: libqmd.so)
  --no-demangle     Preserve C++ mangled names
```

Symbolized output and diagnostics:

- Successfully resolved frames have `-> function+offset` appended, for example `... libc.so.6+0x502d8 (map 5) -> SignalWaitinfoMask+0x8`.
- `# map` lines have `elf=<ELF used> symbols=<symbol count>` appended; if no ELF is found, they show `elf=NOT-FOUND (reason)`.
- Unresolved frames: `-> ?` (no corresponding symbol in the ELF), `-> [no elf]` (ELF not found), `-> [no module]` (the frame address does not belong to any mapping).
- All diagnostics go to stderr, so stdout can be redirected directly to a file:

```
---- qbt_symbolize notes ----
  ELF not found: /data/var/tmp/qbt_test/qmd_test_cxx (no-elf) — use --lib DIR[:DIR...] to name the directory holding its ELF file (qmd_test_cxx)
  5 frames resolved on the target; skipped (use --re-resolve to resolve again)
```

The symbolizer only searches symbol tables. It provides function names and offsets within functions, not source file line numbers. For line numbers, use the SDK's `addr2line` with an ELF containing debug information (`-g`); the address is the offset shown in the stack frame:

```bash
$QNX_HOST/usr/bin/ntoaarch64-addr2line -f -C -e build/qmd_test_cxx 0x1a10 0x179c
hold_inner(unsigned long) [clone .isra.0]
<repo-root>/tests/qmd/qmd_test_cxx.cpp:207
main
<repo-root>/tests/qmd/qmd_test_cxx.cpp:284
```

### 3.5 Common Scenarios

| Scenario | Approach |
|----------|----------|
| System processes and libraries supplied on the target (io-sock, libc.so, etc.) | Run `qbt_symbolize.py bt.txt` directly. The script finds ELF files with symbols automatically under the SDK's `target/qnx/aarch64le/` using module names and BuildIDs |
| Your own program, with symbols on the target | `qbt -p <pid> -c -f` shows function names directly on the target |
| Your own program, without symbols on the target | Capture with `qbt -p <pid> -c`, then resolve on the host with `--lib DIR:DIR` naming the directory that holds the program; the script finds the ELF by module file name |
| Your own program, stripped on the target | Same as above. `qbt -f` prints `[?+0x0]`; name the directory that holds the pre-strip ELF to resolve it |
| Your program loads your own shared libraries | Use `--lib DIR:DIR` to name the directories that hold those ELF files |

`--lib` takes directories: separate several with ':'; '~' is expanded. The script looks in each
directory and its subdirectories for a file with the module's file name (the name in the `# map`
line), so modules do not have to be listed one by one:

```bash
python3 qnx_backtrace/qbt_symbolize.py --lib "~/qnx800:~/workspace/qnx/qnx_debug_tool/build" bt.txt
```

A file found directly in a named directory is preferred over a same-named file in a subdirectory.
Where a directory holds the same library name for several architectures (as an SDK does), the file
under the `--arch` architecture directory comes first and the other candidates are checked by
BuildID. Modules whose ELF was not found are listed at the end:

```text
---- qbt_symbolize notes ----
  ELF not found: /data/var/tmp/libmine.so (no-elf) — use --lib DIR[:DIR...] to name the directory holding its ELF file (libmine.so)
```

Only that module's frames are affected (shown as `[no elf]`); the other modules resolve as usual.

`qbt -f` and `--lib` can be used together: modules with symbols on the target show function names directly, and the host ELF fills in those without symbols (`[?+0x0]`).

## 4. Troubleshooting

| Symptom | Cause and action |
|---------|------------------|
| `qbt: cannot find process 'xxx'` | The name passed to `-p` does not match any process's executable name. Use `pidin ar` to inspect process names |
| `qbt: open /proc/<pid>/ctl failed: No such file or directory` | The process has exited |
| `qbt: pid 1 (procnto) not supported` | Unwinding procnto is not supported |
| `qbt: -c cannot apply to self` | `-p` refers to qbt itself; it cannot freeze itself |
| `qbt: warning: some threads not stopped within 200ms, backtrace may be inconsistent` | Some threads have not stopped after 200 ms of freezing; this backtrace may be inconsistent. Try capturing again |
| `(no backtrace: <error>)` | Unwinding failed for this thread; the reason appears in parentheses |
| `ELF not found: ...` | The module's ELF file was not found on the host; use `--lib` to name the directory that holds it |
| `BUILDID mismatch` | The captured program and the host ELF are not from the same build; symbolize again with the matching ELF |
| The stack ends after only one or two innermost frames | The code being unwound was built with `-fomit-frame-pointer`; do not use this option in debugging builds |

The exit code is 1 if `-p` cannot find the process. During capture, the exit code is 1 only if the target is pid 1 or `/proc/<pid>/ctl` cannot be opened. Failures in `bt_init_accessor` or `bt_load_memmap` only print errors; the exit code remains 0. Specifying a nonexistent tid with `-t` produces no thread lines and exits with code 0.

## 5. Tests

```bash
make test-unit           # Unit tests for qbt_symbolize.py: 17 tests, no target required
make -C tests test-qbt   # qbt integration tests: 4 cases, run on target
```

The integration tests run `qmd_test_cxx hold` on the target, where it stays in the fixed call chain `_start ← main ← hold_outer ← hold_middle ← hold_inner`. They capture both unstripped and stripped versions of the program and validate symbolization results. See [testing.en.md](testing.en.md) for the cases, prerequisites, and actual output.

Automated tests only cover a single-threaded C++ program. Actual multithreaded capture output is available in `tests/qnx_backtrace/testdata/io-sock_backtrace.txt` (io-sock, 39 threads), but is not included in automated validation.

## 6. Known Limitations

- **Capture pauses the target process for about 0.2 s** (see 3.2), with or without `-c`. Account for this pause in timing-sensitive processes (real-time control, communication timeouts).
- **Backtraces may be inconsistent without `-c`.** Threads continue running during unwinding, so stacks may be incomplete.
- **Unwinding depends on frame pointers and unwind information.** If code is compiled with `-fomit-frame-pointer`, the stack ends within one or two frames after entering that code. This toolchain preserves frame pointers by default at both `-O2` and `-O0`.
- **`-f` only resolves modules whose ELF files on the target contain symbol tables.** Stripped ELF files show `[?+0x0]` on the target and require host-side symbolization.
- **The symbolizer does not output source file line numbers.** Use `addr2line` when line numbers are needed (see 3.4).
- **The host ELF must come from the same build as the program running on the target.** After recompilation, addresses in old output may resolve to different functions; the script warns on BuildID mismatches.
- **qbt needs permission to open `/proc/<pid>/ctl`.** It runs as root on this target.
- **Runtime libraries are not persistent.** Run `make deploy` again after the target reboots.
