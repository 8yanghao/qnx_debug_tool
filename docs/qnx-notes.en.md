[English](qnx-notes.en.md) | [Chinese](qnx-notes.md)

# QNX platform notes

Issues and findings from developing and validating these tools on QNX SDP 8.0 (aarch64le), grouped by topic.
Each note identifies the related tool or document.

## Build environment

- The SDK headers, `qcc`, and cross-compilation tools are available through the environment exported by
  `qnxsdp-env.sh`. `source` it before running `make`. Each Makefile reports an error if `QNX_HOST` is not set.
- QNX has no `-ldl`: `dlsym` is in libc, so no separate library is needed.
- The ELF header is `<sys/elf.h>`, not Linux's `<elf.h>`. The libbacktrace headers are in
  `target/qnx/usr/include/`; link with `-lbacktrace`.
- QNX gcc (gcc 12.2 bundled with SDK 8.0) at `-O2` eliminates code that allocates memory and loses the pointer
  without using it as dead code, so no leak actually occurs. Compile small leak-validation programs with
  `-O0`, or actually use the allocated pointer. (`tests/qmd/qmd_test.c`)
- Large arrays in a function's stack frame trigger SIGDOOM (signal 32) on entry to the function. Declare
  arrays of several hundred KB as `static`, or use `mmap`. (`qbt.c` declares its thread state table as
  `static`; `qmd.c` uses `mmap` for its hash buckets.)

## Backtraces

- The libbacktrace `BT_SELF` and `BT_THREAD` accessors fail to initialize on QNX 8
  (`bt_init_accessor` returns `EINVAL`). `btl_get_backtrace` and `bt_acc_self` are declared in the headers
  but are not exported by the `.so`. To capture the current thread's backtrace within a process, use
  `unw_backtrace()` from `libunwind.so.8` and link with `-lunwind`. ([qmd.en.md](qmd.en.md) 2.4)
- `BT_PROCESS` mode works and can capture backtraces from other processes. ([qbt.en.md](qbt.en.md) 1)
- `bt_load_memmap` and `bt_translate_addrs` work on QNX 8 and do not depend on self-backtrace support.
- `bt_sprn_memmap` is a stub in SDP 8.0's libbacktrace: it only executes `return 0` without writing to the
  buffer. qbt prints its own memory map. ([qbt.en.md](qbt.en.md) 2)
- Backtraces depend on frame pointers. If code is compiled with `-fomit-frame-pointer`, backtraces stop
  one or two frames after entering that code. This toolchain preserves frame pointers by default at both
  `-O2` and `-O0`; do not add this option to debugging builds. ([qmd.en.md](qmd.en.md) 2.4)
- A stack frame's `module+offset` equals that address's virtual address in the ELF file. You can look it
  up directly in the symbol table or pass it directly to the SDK's `ntoaarch64-addr2line`.
  ([qbt.en.md](qbt.en.md) 2)
- `strip` does not change the ELF BuildID, so the ELF from before stripping can resolve addresses from
  the stripped program.

## Dynamic loading

- ldqnx fully supports `LD_PRELOAD`. Symbol resolution follows executable → LD_PRELOAD libraries →
  ldqnx → libc, so allocations inside libc also go through the preloaded library's symbols. Use
  `DL_DEBUG=all` to inspect resolution. ([qmd.en.md](qmd.en.md) 2.1)
- Use `dlsym(RTLD_NEXT, ...)` in a preloaded library to obtain the real libc functions.
- `dlsym` itself calls `calloc` internally; a preloaded interception library must handle this reentrancy.
  ([qmd.en.md](qmd.en.md) 2.2)
- setuid programs ignore `LD_PRELOAD`.

## Target environment

- Minimal boot images lack `libbacktrace.so.1` and the `libunwind-*` libraries. Copy them from the SDK's
  `target/qnx/aarch64le/` to `/system/lib`.
- **`/system/lib` is reset when the target reboots.** Copied libraries are lost; run `make deploy` again.
- The library search path is `/proc/boot` → `/system/lib` → `/system/lib/dll`.
- A running executable cannot be overwritten (`scp` to its location reports `dest open ... Failure`,
  meaning ETXTBSY). Stop the process before deploying.

## Process exit

- `_exit()` does not run `atexit` callbacks. Multi-call binaries such as busybox and toybox exit with
  `_exit()`, so tools that rely on `atexit` do not work with them. ([qmd.en.md](qmd.en.md) 3.6)

## Output format

- QNX library backtrace output formats frame numbers as `#%-2d`, leaving two spaces after `#0` through
  `#9`. Use `\s+` rather than a single space in parsing regular expressions.
