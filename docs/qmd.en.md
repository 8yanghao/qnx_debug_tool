[English](qmd.en.md) | [Chinese](qmd.md)

# qmd — QNX Memory Leak Detection Tool

Output excerpts and diagnostic messages below are rendered in English for readability;
current tools may still print the original-language messages. Numerical data, addresses,
and identifiers are unchanged.

> Source: `qmd/` (`qmd.c`, built as `libqmd.so`). For test programs and test cases, see
> [testing.en.md](testing.en.md); for an overview of the toolset, see the [project README](../README.en.md).
> This document describes version 1.0.0, covering the `leak_track` + `backtrace` options
> and the two dump triggers: `atexit` / `SIGUSR2`.

qmd uses `LD_PRELOAD` to insert `libqmd.so` before libc, intercepts the malloc family, and records every live allocation (size, thread, and allocation-site call stack) in its own hash table. It outputs a report when the process exits or receives `SIGUSR2`. Its design follows Android bionic's [malloc_debug](https://android.googlesource.com/platform/bionic/+/master/libc/malloc_debug/README.md), implementing only a minimal subset for leak detection.

Unless otherwise stated, run the commands in this document from the project root.

## 1. Overall Architecture

```
 Process under inspection on target                   Host side
┌──────────────────────────────────────────────┐
│ Application / libc internals (strdup, stdio ...)│
│            │ malloc/free/calloc/...           │
│            ▼                                  │
│ ┌──────────────────────────────────────────┐ │
│ │ Interception  malloc/free/calloc/         │ │   qmd.<pid>.txt
│ │               realloc/memalign/          │ │ ──────────────▶ qbt_symbolize.py
│ │               aligned_alloc/             │ │     (scp)        --leaks aggregation
│ │               posix_memalign/valloc      │ │
│ └──────────────┬───────────────────────────┘ │
│                ▼                              │
│ ┌──────────────────────────────────────────┐ │
│ │ Tracking  track_alloc/track_free          │ │
│ │   unw_backtrace() captures call stacks    │ │
│ │   mmap hash table + record pool + global lock│
│ └──────────────┬───────────────────────────┘ │
│                ▼                              │
│ ┌──────────────────────────────────────────┐ │
│ │ Dump  qmd_dump()                         │ │
│ │   Triggered by atexit / SIGUSR2(deferred) │ │
│ │   qbt-compatible: map lines + frame lines │ │
│ └──────────────────────────────────────────┘ │
└──────────────────────────────────────────────┘
```

The target only outputs addresses; all symbolization happens on the host. The report's `# map` lines contain module paths and BuildIDs, allowing `qbt_symbolize.py` to find the same ELF files in the SDK and translate addresses into `function+offset`.

### Module Breakdown (Top to Bottom in `qmd.c`)

| Module | Main symbols | Responsibility |
|--------|--------------|----------------|
| Configuration | `qmd_track` `qmd_bt_depth` `qmd_dump_path` `qmd_report_dir` | Populated from `QMD_OPTIONS` / `QMD_DUMP_FILE` / `QMD_REPORT_DIR` |
| Real functions | `real_malloc` … `real_valloc` | Lazily loaded pointers to libc implementations |
| Bootstrap arena | `boot_arena` `boot_alloc` `is_boot_ptr` | Fallback memory for allocations made by `dlsym` itself during initialization |
| Record storage | `alloc_rec_t` `qmd_buckets` `rec_new` `rec_insert` `rec_remove` | Allocation-record hash table and record pool |
| Output | `outf` `read_buildid` | File writes without stdio; ELF BuildID reading |
| Dump | `qmd_dump` `qmd_atexit_dump` `qmd_sigusr2` `check_dump_request` | Report generation |
| Initialization | `parse_options` `qmd_init` `qmd_ctor` | Option parsing, table creation, and trigger registration |
| Tracking | `track_alloc` `track_free` | Call stack capture and record updates |
| Interception | `malloc` `free` `calloc` `realloc` `memalign` `aligned_alloc` `posix_memalign` `valloc` | External entry points |

## 2. Implementation Details

### 2.1 Symbol Interposition and Initialization

- There are 8 entry points: `malloc` `free` `calloc` `realloc` `memalign` `aligned_alloc` `posix_memalign` `valloc` (`aligned_alloc` forwards directly to `memalign`).
- Measurements show that QNX ldqnx resolves symbols in this order: **executable → LD_PRELOAD libraries → ldqnx → libc**. Therefore, libc's internal allocations (`strdup`, stdio buffers) also pass through the interception entry points, leaving no blind spot. Use `DL_DEBUG=all` to inspect the order.
- Real functions are obtained with `dlsym(RTLD_NEXT, ...)`. On QNX, `dlsym` is in libc; **there is no `-ldl`**, and it is neither necessary nor possible to link it.
- Initialization has two paths: `qmd_ctor`, marked `__attribute__((constructor))`, calls `qmd_init`; each interception entry point also checks `qmd_inited` to handle allocations arriving before the constructor runs.
- **When `QMD_OPTIONS` does not contain `leak_track`, the library is completely bypassed**: each allocation adds only one function jump and one `in_hook` check, with no table creation, unwinding, or trigger registration.

### 2.2 Recursion Protection (Bootstrap Arena + TLS Flag)

The interception library can itself cause allocations: `dlsym` internally calls `calloc`, and `unw_backtrace` and `bt_load_memmap` may also allocate. If these allocations reentered tracking, recursion would be infinite, so there are two layers of protection:

1. **Bootstrap arena** (16 KB static array `boot_arena`): while `qmd_init` is executing (`real_*` pointers are not yet available or `qmd_initializing` is true), `malloc`/`calloc` carve memory from this arena. These allocations are neither tracked nor reclaimed; `free` returns immediately for pointers into the bootstrap arena.
2. **Thread-local flag** (`static __thread int in_hook`): every interception entry point follows this fixed sequence:

   ```c
   if (in_hook) return real_malloc(sz);   // Internal reentry: forward directly to libc without tracking
   in_hook = 1;
   void *p = real_malloc(sz);
   if (qmd_track) { track_alloc(p, sz); check_dump_request(); }
   in_hook = 0;
   ```

   `qmd_dump` also sets `in_hook = 1` on entry, so allocations made while generating a report are not recorded.

Because the flag is thread-local, multiple threads can allocate concurrently without blocking one another during call stack capture.

### 2.3 Storage Structures

```c
typedef struct alloc_rec {
    struct alloc_rec *hnext;        /* Chain within the same hash bucket */
    struct alloc_rec *fnext;        /* Free-record chain */
    void   *ptr;
    size_t  size;
    unsigned tid, seq;              /* pthread_self() value, global allocation sequence number */
    int     nframes;
    bt_addr_t pc[QMD_MAX_BT];       /* Up to 32 frames */
} alloc_rec_t;

#define QMD_NBUCKETS  (1u << 16)    /* 65536 buckets, 512 KB */
#define QMD_RECBLOCK  4096          /* 4096 records per block */
```

- **No malloc**: the hash bucket array, record blocks, and temporary pointer array used during dumps all come from `mmap(NULL, ..., MAP_SHARED | MAP_ANON | MAP_LAZY, -1, 0)`, avoiding recursive entry into the interception hooks. `MAP_LAZY` means the 512 KB bucket array consumes physical memory only as pages are actually touched.
- **Record pool**: records are allocated in blocks (4096 entries). Freed records are linked back onto `qmd_freelist` for reuse, preventing further growth during reuse at runtime. Record blocks are not returned, which is acceptable for a leak detection tool.
- **Hashing**: shift the pointer right by 4 bits, multiply by the Fibonacci constant `0x9E3779B97F4A7C15`, and use the high 16 bits as the bucket number.
- **Locking**: one global `pthread_mutex_t qmd_lock` protects the hash table and statistics. The call stack is captured **before** locking (`track_alloc` calls `unw_backtrace` before taking the lock); only linked-list operations occur inside the lock, keeping the contention window small for multiple threads. The tradeoff is that `seq` is guaranteed to follow table insertion order, not strictly the order in which allocations occurred.
- **Statistics**: `total_allocs` `total_frees` `live_count` `live_bytes` `peak_bytes` `overflow`. `overflow` counts allocations left untracked because `mmap` failed for a record block; it is normally 0.

### 2.4 Call Stack Capture

- libbacktrace self-unwinding is unavailable on QNX 8: both `bt_init_accessor(BT_SELF)` and `(BT_THREAD)` return `EINVAL`; `btl_get_backtrace` / `bt_acc_self` are declared in headers but not exported by the `.so`. **The current thread is instead unwound using libunwind's `unw_backtrace(void **pc, int max)`**, executing locally without `/proc` attachment and linking with `-lunwind`.
- The number of frames is controlled by `backtrace=N`, default 16, maximum 32. Set it to 0 to disable stack capture (track only sizes and counts).
- Unwind depth depends on the tested program's compiler options. Using this SDK's gcc 12.2 at `-O2` to compile a shared library with three call levels and a program with three call levels produced these measurements:

  | Program | Shared library | Backtrace result |
  |---------|----------------|------------------|
  | Frame pointers preserved | Frame pointers preserved | Complete: 3 shared-library levels + 3 program levels |
  | Frame pointers preserved | `-fomit-frame-pointer` | Complete: 3 shared-library levels + 3 program levels |
  | `-fomit-frame-pointer` | Frame pointers preserved | All 3 shared-library levels; truncated at the 1st level after entering the program |
  | `-fomit-frame-pointer` | `-fomit-frame-pointer` | Truncated at the 1st shared-library level |

  The specific reason for truncation in the last two rows has not been determined. QNX's own gawk on the target can unwind 8 frames belonging to gawk itself.
- Regardless of where truncation occurs, the innermost allocation site (the frame calling `malloc`) is available, so aggregation by allocation site is unaffected; only information about higher-level callers is lost.
- Recorded `pc` values are absolute runtime addresses; offsets are calculated from each module's `reloc` when dumping.
- The `tid` field records the return value of `pthread_self()` to distinguish threads.

### 2.5 Report Generation (`qmd_dump`)

Procedure:

1. Check for reentry (`qmd_dumping`) and set `in_hook = 1`.
2. Open the report file with `open()`. Each dump overwrites the same file. With `QMD_DUMP_FILE` set, that path is used (with `%d` replaced by pid). Otherwise the report is `qmd.<pid>.txt` in the directory given by `QMD_REPORT_DIR` (default `/tmp`); when the file cannot be opened there, the same file name under `/var` is used instead and a notice is printed on stderr.
3. Take the lock, traverse all buckets, copy pointers to live records into a temporary `mmap` array, and `qsort` them by size in descending order.
4. Write the header statistics.
5. Obtain the memory map with `bt_load_memmap`, read each module's ELF `NT_GNU_BUILD_ID`, and output `# map` lines.
6. Call `bt_translate_addrs` for each record to associate PCs with modules, and output frame lines.
7. Release the lock, close the file, and print a one-line summary to stderr.

`qmd_lock` remains held from step 3 through step 6. During this period, allocations in other threads block until the dump finishes. This interval is short for moderate numbers of live records (about 1000 for gawk); hundreds of thousands of records can cause a noticeable pause.

All output uses `write()` and `vsnprintf`, not stdio. Dumps occur during process exit, when stdio buffers themselves are still in a "leaked" state; going through stdio again would distort the report.

Report format (qbt-compatible; the following is an excerpt of a real report obtained by running a stripped program on the target):

```
=== qmd 1.0.0 leak report: pid 1073172 time 1796657855 trigger exit
# stats allocs=5 frees=1 live=4 bytes=1097 peak=1137 overflow=0
# map 0 /data/var/tmp/app vaddr=0x10e4634000 reloc=0x10e4634000 buildid=a200b57aed62986ae512bf447fb14cd9
# map 3 /data/var/tmp/libleak.so vaddr=0x209f035000 reloc=0x209f035000 buildid=8e04babf6a453c03f195e385367b4cc3
# map 4 /proc/boot/libc.so.6 vaddr=0x209f038000 reloc=0x209f038000 buildid=f79625dd70508ec4039957b4780b9528
--- leak #1 size=1024 tid=1 seq=5
  #0  0x000000209f02c3d4 libqmd.so+0x13d4 (map 2)
  #1  0x000000209f02d1b8 libqmd.so+0x21b8 (map 2)
  #2  0x000000209f09f07c libc.so.6+0x6707c (map 4)
  #3  0x000000209f09f5fc libc.so.6+0x675fc (map 4)
  #4  0x000000209f09b9ec libc.so.6+0x639ec (map 4)
  #5  0x000000209f09d400 libc.so.6+0x65400 (map 4)
  #6  0x00000010e4634764 app+0x764 (map 0)
--- leak #3 size=17 tid=1 seq=3
  #0  0x000000209f02c3d4 libqmd.so+0x13d4 (map 2)
  #1  0x000000209f02d1b8 libqmd.so+0x21b8 (map 2)
  #2  0x000000209f035620 libleak.so+0x620 (map 3)
```

- Each leak begins with `--- leak #number size= tid= seq=`, followed by its call stack. `#0` is the innermost frame, the location calling `malloc`.
- A pc that cannot be associated with any module is output as `??`.
- Reports record only `module filename+offset`, independent of whether symbol tables exist on the target. The offset is the distance from the module's load base to the pc, which is that address's virtual address in the ELF file, and can be passed directly to `qbt_symbolize.py` or `ntoaarch64-addr2line`.
- BuildIDs are read from the ELF files on the target to confirm that the host has found the same ELF files.
- The frame-number format is `#%-2d`, so `#0` through `#9` are followed by two spaces. Use `\s+` when writing a parsing regex.

Although `bt_load_memmap` comes from libbacktrace, it does not depend on the accessor's self-unwinding capability and works correctly on QNX 8, so it still supplies module mappings for reports.

### 2.6 Dump Triggers

| Trigger | Behavior |
|---------|----------|
| Exit (`atexit`) | `qmd_init` registers `qmd_atexit_dump`; on normal exit, the report's trigger is `exit` |
| `SIGUSR2` | The signal handler only sets `qmd_dump_flag` (async-signal-safe); **the next pass through any interception entry point** invokes `check_dump_request` to perform the dump, with trigger `signal` |

Signal dumps are deferred because `qmd_dump` takes a lock and calls `mmap`/`open`/`qsort`, none of which may be called from a signal handler.

## 3. Usage

### 3.1 Build and Deploy

```bash
source <qnx-sdp-root>/qnxsdp-env.sh
export TARGET_HOST=root@<target-ip> TARGET_PASS=<password>   # Target login information
make -C qmd deploy     # Build libqmd.so and deploy it with runtime libraries to the target
```

`make deploy` does two things: copies `libbacktrace.so.1`, `libunwind-nto.so.0`, and `libunwind-aarch64.so.8` from the SDK to `/system/lib` on the target, and copies `libqmd.so` to `/tmp`. The test programs `qmd_test` and `qmd_test_cxx` are under `tests/`; use `make -C tests deploy` to build and deploy them to `/tmp`. **`/system/lib` is reset after the target reboots.** After a reboot, run `make deploy` from the project root to restore qbt, libqmd.so, runtime libraries, and test programs in one step.

Build separately (the output is `build/libqmd.so` in the repository root):

```bash
make -C qmd
```

### 3.2 Run

```bash
# On target: write a report at exit
LD_PRELOAD=/tmp/libqmd.so QMD_OPTIONS="leak_track,backtrace=16,verbose" ./your-app

# Long-running process: capture a snapshot of currently live allocations (without stopping the process)
kill -USR2 <pid>
```

`QMD_OPTIONS` (comma-separated):

| Option | Description |
|--------|-------------|
| `leak_track` | Enable allocation tracking and leak reports. Without it, the library is completely bypassed |
| `backtrace[=N]` | Record N allocation-site call stack frames: default 16, maximum 32; `0` disables stack capture. Setting this option implies `leak_track` |
| `verbose` | Print one configuration line to stderr at startup |

Other environment variables:

| Variable | Description |
|----------|-------------|
| `QMD_REPORT_DIR` | Report directory, `/tmp` by default. The report is `qmd.<pid>.txt` in this directory; when the file cannot be created there (for example, the directory does not exist or is not writable), the report is written to `/var` instead and a notice is printed on stderr |
| `QMD_DUMP_FILE` | Full path of the report; when set, `QMD_REPORT_DIR` is not used. `%d` is replaced by pid. The path is used as a `snprintf` format string, so do not include `%` except for `%d` |
| `LD_PRELOAD` | Absolute path to `libqmd.so` |

Unrecognized options are ignored with a diagnostic on stderr.

### 3.3 Validate with the Included Test Programs

`qmd_test` deliberately creates 4 leak sites (`leak_small` malloc 111, `leak_big` calloc 4096, `leak_strdup`, `leak_realloc`), interspersed with 200 rounds of normal allocation/free:

```bash
LD_PRELOAD=/tmp/libqmd.so QMD_OPTIONS="leak_track,backtrace=16,verbose" /tmp/qmd_test
cat /tmp/qmd.*.txt
```

Expected: `live=7`, with 4 records from the 4 functions above and another 3 stdio / loader allocations (see 3.5).

Test signal triggering (the process loops for 30 seconds, allocating once per second):

```bash
LD_PRELOAD=/tmp/libqmd.so QMD_OPTIONS="leak_track" /tmp/qmd_test 30 &
kill -USR2 $!      # Report written within one second, trigger is signal, process keeps running
```

#### C++ Program: `qmd_test_cxx`

`qmd_test_cxx` covers common C++ leak patterns, one per `leak_*` function:

| Function | Leak pattern | Expected leak count |
|----------|--------------|---------------------|
| `leak_new` | Raw `new`, never `delete`d | 1 |
| `leak_new_array` | `new int[64]` | 1 |
| `leak_string` | A heap-allocated `std::string` object is lost | 2 (object itself + internal buffer) |
| `leak_vector` | A heap-allocated `std::vector` is lost | 2 (object itself + element storage) |
| `leak_unique_ptr_release` | Nobody frees the pointer after `unique_ptr::release()` | 1 |
| `leak_shared_cycle` | Two `shared_ptr` objects reference each other | 2 |
| `leak_ctor_throw` | Constructor throws; destructor does not run, losing a raw pointer member | 1 |
| `leak_exception_path` | A called function throws, skipping `delete` | 1 |

The program's `normal_*` functions perform correct allocation and release (paired `new`/`delete`, containers, smart pointers) and should not appear in the report.

```bash
LD_PRELOAD=/tmp/libqmd.so QMD_OPTIONS="leak_track,backtrace=16" /tmp/qmd_test_cxx
```

Expected `live=16`: 11 records from the table above, plus 5 allocations from stdio, locale, and qmd itself.

#### Signal Trigger Test: Repeated Leaks + `qmd_sig_test.sh`

`qmd_test_cxx loop [seconds]` first runs the tests above, then enters a `while (1)` loop, leaking 1024 bytes in `loop_leak()` every specified number of seconds (default 5 seconds). This is the only allocation in the loop, so a report triggered by `SIGUSR2` is deferred until the next leak:

```bash
# On target
LD_PRELOAD=/tmp/libqmd.so QMD_OPTIONS="leak_track,backtrace=16" /tmp/qmd_test_cxx loop &
kill -USR2 <pid>       # Test program's stderr prints: qmd: N leaks, M bytes -> /tmp/qmd.<pid>.txt (signal)
```

The host-side test script `tests/qmd/qmd_sig_test.sh` turns this procedure into a test case: it starts the repeatedly leaking program in the background on the target, sends `SIGUSR2` 3 times in succession, retrieves and checks the report each time, and finally prints the test program's stderr and symbolized leak aggregation.

```bash
make -C qmd deploy       # Deploy libqmd.so
make -C tests deploy     # Ensure qmd_test_cxx on target and host comes from the same build
make -C tests test-signal    # Equivalent to tests/qmd/qmd_sig_test.sh; specify an interval with: tests/qmd/qmd_sig_test.sh 2
```

See [testing.en.md](testing.en.md) for the checks and measured output.

Full leak details are in the report file; the test program's stderr only prints a one-line summary.

Signal-triggered reports differ from exit reports in two ways:

- **The report is written in about 1 second, rather than waiting for the next leak after 5 seconds.** Measurements showed that `SIGUSR2` interrupts the test program's `sleep()`, causing the loop to allocate early. This also means qmd's signal handling interrupts interruptible calls such as `sleep` in the tested process.
- **There is an additional group of allocations retained for the process lifetime.** After a C++ program has thrown an exception, libc++ retains a 72,704-byte emergency exception buffer (allocation site `_GLOBAL__sub_I_eh_alloc.cc`) and 10 `__cxa_atexit` registrations, which are freed only at process exit. Thus the example above has 28 records rather than 16+1; they are absent from the exit report.

### 3.4 Symbolization and Aggregation (Host Side)

```bash
# Retrieve the report
scp root@<target-ip>:/tmp/qmd.<pid>.txt .

# Full symbolization: every frame of every leak
python3 qnx_backtrace/qbt_symbolize.py qmd.<pid>.txt

# Aggregated view: combine counts and bytes by allocation site, top 20 sites by default
python3 qnx_backtrace/qbt_symbolize.py --leaks --top 20 qmd.<pid>.txt

# Aggregated view + one sample call stack per allocation site
python3 qnx_backtrace/qbt_symbolize.py --leaks --stacks qmd.<pid>.txt
```

The aggregation key is **the first frame in the call stack that neither belongs to `libqmd.so` nor is `operator new`**. The first few frames in a report are inside `libqmd.so` (the interception entry point, `track_alloc`), and C++ allocations also pass through `operator new` / `operator new[]`. The first frame after skipping both categories is the actual allocation site. Skipped frames are still retained in the sample backtraces shown with `--stacks`.

C++ symbol names are demangled by default using the host's `c++filt` (`_Z11leak_stringv` is displayed as `leak_string()`). If `c++filt` is not installed on the host, or `--no-demangle` is specified, the original mangled names are shown. Example aggregation for the C++ program:

```
==== qmd leak aggregation: 16 leaks, 16 allocation sites, 4744 bytes ====
  #    Count        Bytes  Allocation site (first frame outside qmd / operator new)
  4      1       400  qmd_test_cxx!leak_vector()+0x28
  5      1       256  qmd_test_cxx!leak_new_array()+0x10
  6      1       128  qmd_test_cxx!leak_ctor_throw()+0x14
  9      1        64  qmd_test_cxx!leak_exception_path()+0x10
```

**Symbolization also works when the target ELF files are stripped.** The dump contains only `module+offset` and BuildIDs; all symbols come from host-side ELF files, so symbols are not required on the target. Keep the pre-strip ELF files and specify them on the host:

```bash
python3 qnx_backtrace/qbt_symbolize.py --leaks \
    --lib "/path/unstripped:~/workspace/qnx/qnx_debug_tool/build" qmd.<pid>.txt

# Or use the SDK's addr2line directly; the offset is the ELF virtual address
ntoaarch64-addr2line -f -C -e /path/unstripped/libfoo.so 0x620
```

Two points to note:

- The host ELF must be **the output of the same link operation** (the file before stripping, or a copy of it), not a recompiled version, or the addresses will not match. Stripping does not change the BuildID: measurements confirmed identical BuildIDs before and after stripping, and the script's validation passed.
- `addr2line` can still give exported function names for a stripped ELF (the dynamic symbol table remains), but cannot provide line numbers or resolve static functions.

ELF lookup rules: match by module basename and BuildID in the directories under the SDK's `target/qnx/aarch64le/`. Custom programs are not in the SDK: name the directory that holds them with `--lib` (each
directory and its subdirectories are searched by module file name):

```bash
python3 qnx_backtrace/qbt_symbolize.py --leaks --lib /path/to/your-build-dir qmd.<pid>.txt
```

If `libqmd.so` itself is not in the search path, it shows `[no elf]`; this does not affect the results. Add `--lib build` (when run from the repository root) to show its function names.

Measured aggregation for gawk (300,000 allocations), with headings rendered in English:

```
==== qmd leak aggregation: 1079 leaks, 22 allocation sites, 642837 bytes ====
  #    Count        Bytes  Allocation site (first frame outside qmd)
  1      1     288892  gawk!r_tree_eval+0xba0
  2    512     262144  gawk!format_tree+0x3c
  3    12      76800   gawk!more_nodes+0x14
```

### 3.5 Interpreting Reports

- **"Live" does not mean "leaked".** The report lists allocations not yet freed at dump time. The following categories are normal and can be recognized by function names in their frames:
  - stdio buffers and FILE structures (`_Fbuf`, etc.): the `atexit` callback runs before libc's stdio cleanup, so the buffers are still live.
  - locale initialization (`initcloc`) and `__cxa_atexit` registrations: allocated only once during the process lifetime.
  - In signal-triggered reports, libc++'s emergency exception buffer retained after an exception (72,704 bytes, allocation site `_GLOBAL__sub_I_eh_alloc.cc`) and the subsequent `__cxa_atexit` registrations; these are freed only when the process exits.
  - One 40-byte allocation with the call stack `__cxa_atexit ← qmd_init`: created when qmd registers its own exit callback, and present once in every report.
- **Reports containing only libc frames and no application frames** usually reflect the cases above. Check the aggregated view first, then confirm with `--stacks`.
- If `live=0` despite real leaks in the program, check the first limitation below.

### 3.6 Known Limitations

| Limitation | Reason | Workaround |
|------------|--------|------------|
| No report for programs that exit with `_exit()` | `_exit` does not execute `atexit` callbacks | Send `kill -USR2` before exit, or change termination to `return` / `exit()`. On this target, `true`, `env`, and `diff` are the same multi-call binary and all use `_exit` |
| An idle process produces no output after `SIGUSR2` | Dumping is deferred until the next allocation | Send the signal while the process is allocating, or wait for its next allocation |
| setuid programs cannot be checked | The loader ignores `LD_PRELOAD` for setuid programs | Run as the same user, or remove the setuid bit for debugging |
| Signal triggering takes over `SIGUSR2` | The library installs its own `SIGUSR2` handler | If the program uses `SIGUSR2` itself, do not use signal triggering; use only the exit trigger |
| No out-of-bounds, use-after-free, or double-free detection | 1.0.0 implements only leak detection | See 3.7 |
| Repeated dumps overwrite the same file | `QMD_DUMP_FILE` has no timestamp by default | Copy the report between signals when multiple snapshots must be retained |
| Call stacks truncate early in code without frame pointers | Unwind depth depends on compiler options; see 2.4 | Do not use `-fomit-frame-pointer` for either the program or its shared libraries. This toolchain preserves frame pointers by default at `-O2`, and also at `-O0` |
| Performance overhead has not been quantified | Each allocation adds an unwind and a lock operation | Reduce the `backtrace` frame count for programs with many allocations; compare runtimes yourself when measurements are needed |

Two further points:

- A call stack that ends at the allocation site usually reflects the frame-pointer truncation described above, not an anomaly.
- Compile **small test programs** with `-O0` when testing with qmd. At `-O2`, GCC can eliminate an entire allocation that is lost without being used, so the leak never happens. The `qmd_test` program is compiled with `-O0` for this reason.

### 3.7 Unimplemented Features

Compared with Android malloc_debug, qmd 1.0.0 does not implement:

- `fill` (fill memory on allocation/free), `free_track` (track freed memory)
- `front_guard` / `rear_guard` (out-of-bounds guards)
- Recording options such as `expand_alloc`, `record_allocs`, and `verify_pointers`
- Leak-filtering markers (bionic allows certain call stacks to be marked as "not counted as leaks"; qmd currently relies on manually distinguishing function names, see 3.5)

## 4. Verification Record

| Scenario | Result |
|----------|--------|
| `qmd_test` (4 deliberate leak sites + 200 rounds of normal allocation/free) | All 4 leak sites recorded, call stacks resolved to the corresponding functions; another 3 stdio / loader allocations |
| `qmd_test_cxx` (8 C++ leak patterns, `-O2`) | All 11 leaks recorded, each with call stack `operator new ← corresponding leak_* function ← main`; 3 groups of normal allocation/free absent from the report |
| `qmd_test_cxx` (run after stripping, resolved with the pre-strip ELF) | Same results as the unstripped version |
| `qmd_test_cxx loop` + `qmd_sig_test.sh` (default 5-second interval, 3 successive `SIGUSR2` signals) | All 3 reports have trigger `signal`; leak counts 28 → 29 → 30; 3 stderr summary lines; process keeps running; aggregated output includes `loop_leak(int)` |
| `qmd_test 30` + `kill -USR2` | Report written with trigger `signal`; process continues until completion |
| Stripped program + stripped shared library (`-O2 -fomit-frame-pointer`) | Report records `app+0x764` and `libleak.so+0x620`; pre-strip ELF files resolve them to `main+0x14` and `libcache_insert+0x1c`, matching `addr2line` results |
| Frame-pointer settings matrix (two settings each for program and shared library) | See the table in 2.4 |
| gawk processing an input | 300129 allocations, 299050 frees, 1079 live records totaling 642837 bytes, grouped into 22 allocation sites; deepest call stack 12 frames |
| `bsdtar` | Cannot start because the target lacks `libzstd.so.1`; unrelated to qmd (also fails without preloading) |
