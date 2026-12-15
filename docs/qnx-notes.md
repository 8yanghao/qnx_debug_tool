# QNX 平台备忘

[简体中文](qnx-notes.md) | [English](qnx-notes.en.md)

开发和验证这些工具时在 QNX SDP 8.0（aarch64le）上遇到的问题和结论。按主题分组，
每条后面注明了相关工具或文档。

## 构建环境

- SDK 的头文件、`qcc` 和交叉工具都在 `qnxsdp-env.sh` 导出的环境里，执行 `make` 前要先
  `source` 它。各 Makefile 在 `QNX_HOST` 没有设置时会报错提示。
- QNX 没有 `-ldl`：`dlsym` 在 libc 里，不需要链接它。
- ELF 头文件是 `<sys/elf.h>`，不是 Linux 上的 `<elf.h>`。libbacktrace 的头文件在
  `target/qnx/usr/include/`，链接 `-lbacktrace`。
- QNX 的 gcc（SDK 8.0 自带 gcc 12.2）在 `-O2` 下会把“分配后没有使用就丢失”的代码当成
  死代码整体消除，泄漏根本不会发生。验证泄漏用的测试小程序要用 `-O0` 编译，或者
  真正使用分配出来的指针。（`tests/qmd/qmd_test.c`）
- 大数组放在函数的栈帧上会在进入函数时触发 SIGDOOM（信号 32）。几百 KB 的数组要声明成
  `static` 或者用 `mmap`。（`qbt.c` 的线程状态表声明成 `static`，`qmd.c` 的哈希桶用 `mmap`）

## 回溯

- libbacktrace 的 `BT_SELF`、`BT_THREAD` accessor 在 QNX 8 上初始化失败
  （`bt_init_accessor` 返回 `EINVAL`），`btl_get_backtrace`、`bt_acc_self` 在头文件里
  有声明但没有从 `.so` 导出。进程内对当前线程回溯要用 `libunwind.so.8` 的
  `unw_backtrace()`，链接 `-lunwind`。（[qmd.md](qmd.md) 2.4）
- `BT_PROCESS` 模式可以正常使用，用来回溯别的进程。（[qbt.md](qbt.md) 1）
- `bt_load_memmap`、`bt_translate_addrs` 在 QNX 8 上工作正常，不依赖自回溯能力。
- `bt_sprn_memmap` 在 SDP 8.0 的 libbacktrace 里是空实现，只 `return 0`，不写缓冲区。
  qbt 的内存映射表是自己输出的。（[qbt.md](qbt.md) 2）
- 回溯依赖帧指针。代码用 `-fomit-frame-pointer` 编译时，回溯进入这段代码后一两帧就
  截断。本工具链在 `-O2` 和 `-O0` 下默认保留帧指针，调试用的构建不要加这个选项。
  （[qmd.md](qmd.md) 2.4）
- 栈帧里的 `模块+偏移` 等于该地址在 ELF 文件里的虚拟地址，可以直接查符号表，也可以
  直接交给 SDK 的 `ntoaarch64-addr2line`。（[qbt.md](qbt.md) 2）
- `strip` 不改变 ELF 的 BuildID，所以 strip 前的 ELF 可以用来解析 strip 后的程序。

## 动态加载

- ldqnx 完整支持 `LD_PRELOAD`，符号解析顺序是可执行文件 → LD_PRELOAD 库 → ldqnx → libc，
  所以 libc 内部的分配也经过预加载库的符号。用 `DL_DEBUG=all` 可以看到解析过程。
  （[qmd.md](qmd.md) 2.1）
- 预加载库里取 libc 的真实函数用 `dlsym(RTLD_NEXT, ...)`。
- `dlsym` 内部自己会调用 `calloc`，预加载的拦截库要处理这种重入。（[qmd.md](qmd.md) 2.2）
- setuid 程序会忽略 `LD_PRELOAD`。

## target 环境

- 精简的 boot 镜像里没有 `libbacktrace.so.1` 和 `libunwind-*` 库，要从 SDK 的
  `target/qnx/aarch64le/` 拷到 `/system/lib`。
- **target 重启后 `/system/lib` 会还原**，拷进去的库会丢失，要重新执行 `make deploy`。
- 库的搜索路径是 `/proc/boot` → `/system/lib` → `/system/lib/dll`。
- 正在运行的可执行文件不能被覆盖（`scp` 到目标位置时报
  `dest open ... Failure`，即 ETXTBSY），要先结束进程再部署。

## 进程退出

- `_exit()` 不执行 `atexit` 回调。busybox、toybox 这类 multi-call 二进制用 `_exit()` 退出，
  依赖 `atexit` 的工具对它们不起作用。（[qmd.md](qmd.md) 3.6）

## 输出格式

- QNX 库的 backtrace 输出里帧号的格式是 `#%-2d`，`#0` 到 `#9` 后面是两个空格，
  写解析正则时要用 `\s+`，不能用单个空格。
