# qmd — QNX 内存泄漏检测工具

> 版本 1.0.0（范围：`leak_track` + `backtrace`，`atexit` / `SIGUSR2` 两种 dump 触发）
> 源码：`qmd.c`（编译产物 `libqmd.so`）
> 测试程序和测试用例在 [`../tests/`](../tests/README.md)：`qmd_test.c`（C）、
> `qmd_test_cxx.cpp`（C++）、`qmd_sig_test.sh`（信号触发测试）
> 工具集总览见 [`../README.md`](../README.md)

qmd 通过 `LD_PRELOAD` 把 `libqmd.so` 插到 libc 之前，拦截 malloc 家族，在自有的
哈希表里记录每一笔存活分配（大小、线程、分配点调用栈），在进程退出或收到 `SIGUSR2`
时输出报告。设计上参照 Android bionic 的
[malloc_debug](https://android.googlesource.com/platform/bionic/+/master/libc/malloc_debug/README.md)，
只实现了其中最小的泄漏检测集。

## 1. 总体架构

```
 target 上被调试进程                          host 侧
┌──────────────────────────────────────┐
│ 应用 / libc 内部 (strdup, stdio ...)  │
│            │ malloc/free/calloc/...   │
│            ▼                          │
│ ┌──────────────────────────────────┐ │
│ │ 拦截层  malloc/free/calloc/      │ │   qmd.<pid>.txt
│ │         realloc/memalign/        │ │ ──────────────▶ qbt_symbolize.py
│ │         aligned_alloc/           │ │     (scp)        --leaks 聚合
│ │         posix_memalign/valloc    │ │
│ └──────────────┬───────────────────┘ │
│                ▼                      │
│ ┌──────────────────────────────────┐ │
│ │ 跟踪层  track_alloc/track_free    │ │
│ │   unw_backtrace() 取调用栈        │
│ │   mmap 哈希表 + 记录池 + 全局锁   │ │
│ └──────────────┬───────────────────┘ │
│                ▼                      │
│ ┌──────────────────────────────────┐ │
│ │ dump 层  qmd_dump()              │ │
│ │   atexit / SIGUSR2(延迟) 触发     │ │
│ │   qbt 兼容格式: map 行 + frame 行 │ │
│ └──────────────────────────────────┘ │
└──────────────────────────────────────┘
```

target 端只输出地址，符号化全部放在 host 侧：报告里的 `# map` 行带模块路径和
BuildID，`qbt_symbolize.py` 据此在 SDK 中找到同一份 ELF，把地址翻译成 `函数+偏移`。

### 模块划分（`qmd.c` 中自上而下）

| 模块 | 主要符号 | 职责 |
|------|----------|------|
| 配置 | `qmd_track` `qmd_bt_depth` `qmd_dump_path` | 由 `QMD_OPTIONS` / `QMD_DUMP_FILE` 填充 |
| 真实函数 | `real_malloc` … `real_valloc` | 懒加载的 libc 实现指针 |
| 引导区 | `boot_arena` `boot_alloc` `is_boot_ptr` | 初始化期间 `dlsym` 自身分配的兜底内存 |
| 记录存储 | `alloc_rec_t` `qmd_buckets` `rec_new` `rec_insert` `rec_remove` | 分配记录的哈希表与记录池 |
| 输出 | `outf` `read_buildid` | 不经过 stdio 的写文件、读 ELF BuildID |
| dump | `qmd_dump` `qmd_atexit_dump` `qmd_sigusr2` `check_dump_request` | 生成报告 |
| 初始化 | `parse_options` `qmd_init` `qmd_ctor` | 解析选项、建表、注册触发 |
| 跟踪 | `track_alloc` `track_free` | 取调用栈并更新记录 |
| 拦截 | `malloc` `free` `calloc` `realloc` `memalign` `aligned_alloc` `posix_memalign` `valloc` | 对外入口 |

## 2. 实现关键点

### 2.1 符号拦截与初始化

- 入口共 8 个：`malloc` `free` `calloc` `realloc` `memalign` `aligned_alloc`
  `posix_memalign` `valloc`（`aligned_alloc` 直接转 `memalign`）。
- QNX ldqnx 的符号解析顺序实测为 **可执行文件 → LD_PRELOAD 库 → ldqnx → libc**，
  所以 libc 内部的分配（`strdup`、stdio 缓冲区）也全部走拦截入口，没有盲区。
  查看顺序可用 `DL_DEBUG=all`。
- 真实函数通过 `dlsym(RTLD_NEXT, ...)` 取得。QNX 上 `dlsym` 在 libc 里，**没有
  `-ldl`**，不需要也不能链接它。
- 初始化做两件事：`__attribute__((constructor))` 的 `qmd_ctor` 调 `qmd_init`；每个
  拦截入口入口处也检查 `qmd_inited`，防止构造函数之前就有分配进来。
- **`QMD_OPTIONS` 不含 `leak_track` 时库完全旁路**：每次分配只多一次函数跳转和
  一次 `in_hook` 判断，不建表、不回溯、不注册触发。

### 2.2 递归防护（引导区 + TLS 开关）

拦截库自己也会引起分配：`dlsym` 内部会 `calloc`，`unw_backtrace` 和
`bt_load_memmap` 也可能分配。这些分配如果再次进入跟踪逻辑会无限递归，所以有两层保护：

1. **引导区**（16 KB 静态数组 `boot_arena`）：`qmd_init` 执行期间（`real_*` 尚未
   取到或 `qmd_initializing` 为真）的 `malloc`/`calloc` 从这里切内存。这部分分配
   不跟踪、不回收；`free` 遇到引导区指针直接返回。
2. **线程局部开关**（`static __thread int in_hook`）：每个拦截入口的固定流程是

   ```c
   if (in_hook) return real_malloc(sz);   // 库内部的重入：直接转给 libc，不跟踪
   in_hook = 1;
   void *p = real_malloc(sz);
   if (qmd_track) { track_alloc(p, sz); check_dump_request(); }
   in_hook = 0;
   ```

   `qmd_dump` 进入时同样置 `in_hook = 1`，报告生成过程中的分配不会被记进去。

开关是线程局部的，因此多个线程可以同时分配，互不阻塞在回溯阶段。

### 2.3 存储结构

```c
typedef struct alloc_rec {
    struct alloc_rec *hnext;        /* 同一哈希桶内的链 */
    struct alloc_rec *fnext;        /* 空闲记录链 */
    void   *ptr;
    size_t  size;
    unsigned tid, seq;              /* pthread_self() 值, 全局分配序号 */
    int     nframes;
    bt_addr_t pc[QMD_MAX_BT];       /* 最多 32 帧 */
} alloc_rec_t;

#define QMD_NBUCKETS  (1u << 16)    /* 65536 个桶, 512 KB */
#define QMD_RECBLOCK  4096          /* 每个记录块 4096 条 */
```

- **不使用 malloc**：哈希桶数组、记录块、dump 时的临时指针数组全部来自
  `mmap(NULL, ..., MAP_SHARED | MAP_ANON | MAP_LAZY, -1, 0)`，否则会递归进入拦截入口。
  `MAP_LAZY` 让 512 KB 的桶数组只在真正触页时占用物理内存。
- **记录池**：记录按块（4096 条）申请，`free` 掉的记录挂回 `qmd_freelist` 复用，
  运行期间不再增长。记录块不归还，这对泄漏检测工具是可接受的。
- **哈希**：指针右移 4 位后乘以斐波那契常数 `0x9E3779B97F4A7C15`，取高 16 位作桶号。
- **锁**：一把全局 `pthread_mutex_t qmd_lock` 保护哈希表和统计量。调用栈在加锁
  **之前**取得（`track_alloc` 中先 `unw_backtrace` 再加锁），锁内只做链表操作，
  多线程下的竞争窗口很小。代价是 `seq` 的顺序只保证与入表顺序一致，不严格等于
  分配发生的先后。
- **统计量**：`total_allocs` `total_frees` `live_count` `live_bytes` `peak_bytes`
  `overflow`。其中 `overflow` 是记录块 `mmap` 失败导致未跟踪的分配数，正常为 0。

### 2.4 调用栈采集

- QNX 8 上 libbacktrace 的自回溯不可用：`bt_init_accessor(BT_SELF)` 和
  `(BT_THREAD)` 都返回 `EINVAL`，`btl_get_backtrace` / `bt_acc_self` 在头文件里
  有声明但没有从 `.so` 导出。**当前线程回溯改用 libunwind 的
  `unw_backtrace(void **pc, int max)`**，本地执行，不经过 `/proc` attach，链接
  `-lunwind`。
- 帧数由 `backtrace=N` 控制，默认 16，上限 32，设为 0 关闭（只跟踪大小和数量）。
- 回溯能走多深取决于被测程序的编译选项。用本 SDK 的 gcc 12.2 以 `-O2` 编译一个
  三层调用的 so 和一个三层调用的程序，实测结果如下：

  | 程序 | so | 回溯结果 |
  |------|----|----------|
  | 保留帧指针 | 保留帧指针 | 完整：so 3 层 + 程序 3 层 |
  | 保留帧指针 | `-fomit-frame-pointer` | 完整：so 3 层 + 程序 3 层 |
  | `-fomit-frame-pointer` | 保留帧指针 | so 3 层完整，进入程序后第 1 层截断 |
  | `-fomit-frame-pointer` | `-fomit-frame-pointer` | 在 so 的第 1 层截断 |

  最后两行截断发生的具体原因没有查明。target 上 QNX 自带的 gawk 可以回溯出 8 层
  gawk 自己的帧。
- 无论在哪一层截断，最内层的分配点（调用 `malloc` 的那一帧）都能得到，所以按
  分配点聚合的结果不受影响，损失的只是上层调用者的信息。
- 记录的 `pc` 是运行时绝对地址；偏移在 dump 时按模块 `reloc` 换算。
- `tid` 字段记录的是 `pthread_self()` 的返回值，用于区分不同线程。

### 2.5 报告生成（`qmd_dump`）

流程：

1. 重入检查（`qmd_dumping`），置 `in_hook = 1`。
2. 按 `QMD_DUMP_FILE`（默认 `/tmp/qmd.%d.txt`，`%d` 替换为 pid）用 `open()` 打开
   文件，每次 dump 覆盖同一个文件。
3. 加锁，遍历所有桶，把存活记录的指针拷到一个 `mmap` 的临时数组里，按大小
   降序 `qsort`。
4. 写头部统计。
5. `bt_load_memmap` 取内存映射，对每个模块读 ELF 的 `NT_GNU_BUILD_ID`，
   输出 `# map` 行。
6. 对每条记录调用 `bt_translate_addrs` 把 pc 归到模块，输出 frame 行。
7. 解锁，关闭文件，在 stderr 打印一行汇总。

从第 3 步到第 6 步一直持有 `qmd_lock`，这期间其他线程的分配会阻塞到 dump
结束。存活记录多时（gawk 约 1000 条）这一段时间很短；记录达到几十万条时会有
可感知的停顿。

输出全部用 `write()` 和 `vsnprintf`，不使用 stdio：dump 发生在进程退出阶段，
stdio 缓冲区此时本身就是"泄漏"状态，再经过它会让报告内容失真。

报告格式（qbt 兼容；下面是在 target 上运行一个 strip 过的程序得到的真实报告，有节选）：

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

- 每条泄漏以 `--- leak #序号 size= tid= seq=` 开头，后跟它的调用栈。`#0` 是
  最内层的一帧，即调用 `malloc` 的位置。
- 归不到任何模块的 pc 输出为 `??`。
- 报告只记录 `模块文件名+偏移`，不依赖 target 上有没有符号表。偏移是 pc 相对模块
  加载基址的距离，也就是该地址在 ELF 文件里的虚拟地址，可以直接交给
  `qbt_symbolize.py` 或 `ntoaarch64-addr2line`。
- BuildID 从 target 上的 ELF 文件读出，用于在 host 侧确认找到的是同一份 ELF。
- 帧号格式是 `#%-2d`，所以 `#0` 到 `#9` 后面是两个空格，写解析正则时要用
  `\s+`。

`bt_load_memmap` 虽然来自 libbacktrace，但它不依赖 accessor 的自回溯能力，
QNX 8 上工作正常，所以报告的模块映射仍然由它提供。

### 2.6 dump 触发

| 触发方式 | 行为 |
|----------|------|
| 退出（`atexit`） | `qmd_init` 注册 `qmd_atexit_dump`，正常退出时报告的 trigger 为 `exit` |
| `SIGUSR2` | 信号处理函数只置位 `qmd_dump_flag`（异步信号安全）；**下一次经过任意拦截入口时**由 `check_dump_request` 执行 dump，trigger 为 `signal` |

信号 dump 采用延迟执行，是因为 `qmd_dump` 会加锁、调用 `mmap`/`open`/`qsort`，
这些都不能在信号处理函数里调用。

## 3. 使用说明

### 3.1 构建与部署

```bash
source <QNX SDP 根目录>/qnxsdp-env.sh
export TARGET_HOST=root@<target-ip> TARGET_PASS=<密码>   # target 的登录信息
cd qnx_debug_tool/qmd
make deploy        # 编译 libqmd.so, 连同运行时库部署到 target
```

`make deploy` 做两件事：把 SDK 中的 `libbacktrace.so.1`、`libunwind-nto.so.0`、
`libunwind-aarch64.so.8` 拷到 target 的 `/system/lib`，把 `libqmd.so` 拷到 `/tmp`。
测试程序 `qmd_test`、`qmd_test_cxx` 在 `tests/` 目录下，用 `make -C ../tests deploy`
编译并部署到 `/tmp`。**target 重启后 `/system/lib` 会还原**，重启后在项目根目录执行
`make deploy` 可以一次恢复 qbt、libqmd.so、运行时库和测试程序。

单独编译：

```bash
qcc -Vgcc_ntoaarch64le -shared -fPIC -O2 -Wall -g -o libqmd.so qmd.c -lbacktrace -lunwind
```

### 3.2 运行

```bash
# target 上：退出时输出报告
LD_PRELOAD=/tmp/libqmd.so QMD_OPTIONS="leak_track,backtrace=16,verbose" ./your-app

# 常驻进程：抓一次当前存活分配的快照（进程不中断）
kill -USR2 <pid>
```

`QMD_OPTIONS`（逗号分隔）：

| 选项 | 说明 |
|------|------|
| `leak_track` | 启用分配跟踪与泄漏报告。不设置则库完全旁路 |
| `backtrace[=N]` | 记录 N 帧分配点调用栈，默认 16，上限 32，`0` 关闭。设置后隐含 `leak_track` |
| `verbose` | 启动时在 stderr 打印一行配置 |

其他环境变量：

| 变量 | 说明 |
|------|------|
| `QMD_DUMP_FILE` | 报告路径，默认 `/tmp/qmd.%d.txt`，`%d` 替换为 pid。路径作为 `snprintf` 的格式串使用，所以除 `%d` 外不要含有 `%` |
| `LD_PRELOAD` | 指向 `libqmd.so` 的绝对路径 |

未识别的选项会被忽略并在 stderr 提示。

### 3.3 用自带测试程序验证

`qmd_test` 故意制造 4 处泄漏（`leak_small` malloc 111、`leak_big` calloc 4096、
`leak_strdup`、`leak_realloc`），并穿插 200 轮正常的分配/释放：

```bash
LD_PRELOAD=/tmp/libqmd.so QMD_OPTIONS="leak_track,backtrace=16,verbose" /tmp/qmd_test
cat /tmp/qmd.*.txt
```

预期：`live=7`，其中 4 条来自上述 4 个函数，另外 3 条是 stdio / 加载器的分配
（见 3.5）。

测试信号触发（进程循环 30 秒，每秒分配一次）：

```bash
LD_PRELOAD=/tmp/libqmd.so QMD_OPTIONS="leak_track" /tmp/qmd_test 30 &
kill -USR2 $!      # 一秒内写出报告，trigger 为 signal，进程继续运行
```

#### C++ 程序：`qmd_test_cxx`

`qmd_test_cxx` 覆盖 C++ 中常见的泄漏写法，每个 `leak_*` 函数对应一种：

| 函数 | 泄漏写法 | 预期泄漏条数 |
|------|----------|--------------|
| `leak_new` | 裸 `new`，从不 `delete` | 1 |
| `leak_new_array` | `new int[64]` | 1 |
| `leak_string` | 堆上的 `std::string` 对象丢失 | 2（对象本身 + 内部缓冲） |
| `leak_vector` | 堆上的 `std::vector` 丢失 | 2（对象本身 + 元素存储） |
| `leak_unique_ptr_release` | `unique_ptr::release()` 之后无人释放 | 1 |
| `leak_shared_cycle` | 两个 `shared_ptr` 互相引用 | 2 |
| `leak_ctor_throw` | 构造函数抛异常，析构函数不执行，成员裸指针丢失 | 1 |
| `leak_exception_path` | 被调用函数抛异常，跳过了 `delete` | 1 |

程序里的 `normal_*` 函数做正确的分配和释放（`new`/`delete` 配对、容器、智能
指针），不应出现在报告中。

```bash
LD_PRELOAD=/tmp/libqmd.so QMD_OPTIONS="leak_track,backtrace=16" /tmp/qmd_test_cxx
```

预期 `live=16`：上表 11 条，另有 5 条 stdio、locale 和 qmd 自身的分配。

#### 信号触发测试：循环泄漏 + `qmd_sig_test.sh`

`qmd_test_cxx loop [秒数]` 先跑一遍上面的测试，然后进入 `while (1)` 循环，
每隔指定秒数在 `loop_leak()` 里泄漏一笔 1024 字节（默认 5 秒）。循环里只有
这一处分配，所以 `SIGUSR2` 触发的报告会延迟到下一次泄漏时写出：

```bash
# target 上
LD_PRELOAD=/tmp/libqmd.so QMD_OPTIONS="leak_track,backtrace=16" /tmp/qmd_test_cxx loop &
kill -USR2 <pid>       # 测试程序的 stderr 打印: qmd: N leaks, M bytes -> /tmp/qmd.<pid>.txt (signal)
```

`qmd_sig_test.sh` 在 host 上把这套流程做成测试用例：在 target 上后台启动循环
泄漏的测试程序，连续发 3 次 `SIGUSR2`，每次取回报告检查，最后打印测试程序的
stderr 和符号化后的泄漏聚合。

```bash
cd qnx_debug_tool/tests
make deploy            # 保证 target 上和 host 上的 qmd_test_cxx 是同一次编译的产物
make test-signal       # 等价于 ./qmd/qmd_sig_test.sh, 可用参数指定间隔: ./qmd/qmd_sig_test.sh 2
```

运行前先在 `qmd/` 下执行 `make deploy`。在 `qmd/` 下执行 `make test-signal` 效果相同。

检查项：

| 检查项 | 判定条件 |
|--------|----------|
| 报告被重新写出 | 发信号后（间隔 + 5）秒内报告的 `# stats` 行发生变化 |
| 触发方式 | 报告头部的 trigger 为 `signal` |
| 测试程序打印 | stderr 上 `qmd: ... (signal)` 汇总行的条数等于已发信号的次数 |
| 泄漏在累积 | 每份报告的泄漏条数比上一份多 |
| 进程未被中断 | 发信号后测试进程仍然存在 |
| 分配点正确 | 符号化后的聚合结果里有 `loop_leak(int)` |

实测输出（间隔 5 秒）：

```
测试程序已启动: pid 7884820, 每 5s 泄漏一笔
第 1 次信号: 1s 后报告写出, 泄漏 28 条
第 2 次信号: 1s 后报告写出, 泄漏 29 条
第 3 次信号: 1s 后报告写出, 泄漏 30 条

==== 测试程序 stderr ====
qmd: 28 leaks, 78872 bytes -> /tmp/qmd.7884820.txt (signal)
qmd: 29 leaks, 79896 bytes -> /tmp/qmd.7884820.txt (signal)
qmd: 30 leaks, 80920 bytes -> /tmp/qmd.7884820.txt (signal)

==== 最后一份报告的泄漏聚合 (host 侧符号化) ====
  2      3       3072  qmd_test_cxx!loop_leak(int)+0x10
```

完整的泄漏内容在报告文件里，测试程序的 stderr 只打印一行汇总。

信号触发的报告有两点和退出时的报告不同：

- **报告在 1 秒左右写出，而不是等到 5 秒后的下一次泄漏。** 实测 `SIGUSR2` 打断了
  测试程序的 `sleep()`，循环提前执行了一次分配。这也意味着 qmd 的信号处理会打断
  被测进程正在进行的 `sleep` 等可中断调用。
- **多出一批进程生命周期内不释放的分配。** C++ 程序抛出过异常后，libc++ 会保留
  一块 72,704 字节的异常备用内存（分配点 `_GLOBAL__sub_I_eh_alloc.cc`）和 10 条
  `__cxa_atexit` 登记项，它们要到进程退出时才释放。所以上例是 28 条而不是 16+1 条；
  退出时的报告里没有它们。

### 3.4 符号化与聚合（host 侧）

```bash
# 取回报告
scp root@<target-ip>:/tmp/qmd.<pid>.txt .

# 全量符号化：每条泄漏的每一帧
python3 qnx_backtrace/qbt_symbolize.py qmd.<pid>.txt

# 聚合视图：按分配点合并次数和字节数，默认取前 20 个点
python3 qnx_backtrace/qbt_symbolize.py --leaks --top 20 qmd.<pid>.txt

# 聚合视图 + 每个分配点打印一条样例调用栈
python3 qnx_backtrace/qbt_symbolize.py --leaks --stacks qmd.<pid>.txt
```

聚合的 key 是**调用栈中第一个既不属于 `libqmd.so`、也不是 `operator new` 的
帧**。报告里栈顶的若干帧位于 `libqmd.so` 内（拦截入口、`track_alloc`），C++
程序的分配还要再经过 `operator new` / `operator new[]`，跳过这两类帧之后的
第一帧才是真正的分配点。被跳过的帧仍保留在 `--stacks` 的样例回溯里。

C++ 的符号名默认用 host 上的 `c++filt` 还原（`_Z11leak_stringv` 显示为
`leak_string()`）；host 上没有 `c++filt` 或加了 `--no-demangle` 时显示原始的
mangled 名字。C++ 程序的聚合结果示例：

```
==== qmd 泄漏聚合: 16 条泄漏, 16 个分配点, 4744 字节 ====
  #     次数         字节  分配点 (首个非 qmd / operator new 帧)
  4      1       400  qmd_test_cxx!leak_vector()+0x28
  5      1       256  qmd_test_cxx!leak_new_array()+0x10
  6      1       128  qmd_test_cxx!leak_ctor_throw()+0x14
  9      1        64  qmd_test_cxx!leak_exception_path()+0x10
```

**target 上的 ELF 是 strip 过的也可以解析。** dump 里只有 `模块+偏移` 和 BuildID，
符号全部由 host 侧的 ELF 提供，所以 target 上不需要带符号。做法是保留 strip 之前
的那份 ELF，在 host 侧指定：

```bash
python3 qnx_backtrace/qbt_symbolize.py --leaks \
    --lib your-app=/path/unstripped/your-app \
    --lib libfoo.so=/path/unstripped/libfoo.so qmd.<pid>.txt

# 或者直接用 SDK 的 addr2line，偏移就是 ELF 虚拟地址
ntoaarch64-addr2line -f -C -e /path/unstripped/libfoo.so 0x620
```

两点注意：

- host 侧的 ELF 必须是 **同一次链接的产物**（strip 之前的那个文件，或它的副本），
  不能重新编译一份，否则地址对不上。strip 不会改变 BuildID，实测 strip 前后
  BuildID 一致，脚本校验能够通过。
- 用 `strip` 处理后的 ELF 做 `addr2line` 仍能给出导出函数的名字（动态符号表还在），
  但没有行号，静态函数也解析不出来。

ELF 查找规则：按模块 basename 加 BuildID 在 SDK 的 `target/qnx/aarch64le/`
各目录下匹配。自定义程序不在 SDK 里，需要手动指定：

```bash
python3 qnx_backtrace/qbt_symbolize.py --leaks --lib your-app=/path/to/your-app qmd.<pid>.txt
```

`libqmd.so` 自身不在搜索路径中时会显示 `[no elf]`，不影响结果；要显示它的函数名
可加 `--dir qnx_debug_tool/qmd`。

gawk 上的实测聚合结果（30 万次分配）：

```
==== qmd 泄漏聚合: 1079 条泄漏, 22 个分配点, 642837 字节 ====
  #     次数         字节  分配点 (首个非 qmd 帧)
  1      1     288892  gawk!r_tree_eval+0xba0
  2    512     262144  gawk!format_tree+0x3c
  3    12      76800   gawk!more_nodes+0x14
```

### 3.5 解读报告时的注意事项

- **"存活"不等于"泄漏"**。报告列出的是 dump 时刻还没有释放的分配。下面几类
  属于正常现象，看帧里的函数名就能识别：
  - stdio 缓冲区和 FILE 结构（`_Fbuf` 等）：`atexit` 回调早于 libc 的 stdio
    清理，此时缓冲区还活着。
  - locale 初始化（`initcloc`）、`__cxa_atexit` 的登记项：进程生命周期内只分配
    一次。
  - 信号触发的报告中，libc++ 抛出过异常后保留的异常备用内存（72,704 字节，
    分配点为 `_GLOBAL__sub_I_eh_alloc.cc`）和随后的若干条 `__cxa_atexit` 登记项，
    它们在进程退出时才释放。
  - 一条 40 字节、调用栈为 `__cxa_atexit ← qmd_init` 的分配：这是 qmd 注册自己的
    退出回调时产生的，每份报告里都有一条。
- **报告里全部是 libc 帧、没有应用帧**时，通常是上面的情况；先看聚合视图，
  再用 `--stacks` 确认。
- `live=0` 且程序确实有泄漏时，检查是否触发了下面第一条限制。

### 3.6 已知限制

| 限制 | 原因 | 对策 |
|------|------|------|
| `_exit()` 退出的程序没有报告 | `_exit` 不执行 `atexit` 回调 | 退出前对进程发 `kill -USR2`；或把退出改为 `return` / `exit()`。本 target 上 `true`、`env`、`diff` 是同一个 multi-call 二进制，都用 `_exit` |
| 空闲进程收到 `SIGUSR2` 后不输出 | dump 延迟到下一次分配才执行 | 在进程有分配活动时发信号，或等待其下一次分配 |
| setuid 程序无法检测 | 加载器对 setuid 程序忽略 `LD_PRELOAD` | 以相同用户身份运行，或去掉 setuid 位做调试 |
| 信号触发会占用 `SIGUSR2` | 库安装了自己的 `SIGUSR2` 处理函数 | 程序自身使用 `SIGUSR2` 时不要用信号触发，只用退出触发 |
| 没有越界、use-after-free、double-free 检测 | 1.0.0 只实现泄漏检测 | 见 3.7 |
| 多次 dump 覆盖同一文件 | `QMD_DUMP_FILE` 默认不含时间戳 | 需要保留多次快照时，在两次信号之间复制报告文件 |
| 调用栈在无帧指针的代码处提前截断 | 回溯深度受编译选项影响，见 2.4 | 程序和 so 都不要加 `-fomit-frame-pointer`。本工具链在 `-O2` 下默认保留帧指针，`-O0` 也保留 |
| 性能开销未量化 | 每次分配多一次回溯和一次加锁 | 程序中分配次数很大时降低 `backtrace` 帧数；需要数据时自行对比运行时间 |

另外两点：

- 报告中某条调用栈只到分配点就结束，通常是上面说的帧指针截断，不是异常。
- 用 qmd 检测**测试用的小程序**时要用 `-O0` 编译。GCC 在 `-O2` 下会把"分配后
  没有使用就丢失"的代码整体消除，泄漏根本不会发生。编译 `qmd_test` 时
  已经用了 `-O0`。

### 3.7 未实现的部分

对照 Android malloc_debug，以下功能 qmd 1.0.0 没有实现：

- `fill`（分配/释放时填充内存）、`free_track`（跟踪已释放内存）
- `front_guard` / `rear_guard`（越界保护）
- `expand_alloc`、`record_allocs`、`verify_pointers` 等记录类选项
- 泄漏过滤标记（bionic 允许把某些调用栈标记为"不计入泄漏"；qmd 目前靠人工
  看函数名区分，见 3.5）

## 4. 验证记录

| 场景 | 结果 |
|------|------|
| `qmd_test`（4 处故意泄漏 + 200 轮正常分配释放） | 4 处泄漏全部记录到，调用栈解析到对应函数；另有 3 条 stdio / 加载器分配 |
| `qmd_test_cxx`（8 种 C++ 泄漏写法，`-O2`） | 11 条泄漏全部记录到，每条的调用栈都是 `operator new ← 对应的 leak_* 函数 ← main`；3 组正常的分配/释放不在报告中 |
| `qmd_test_cxx`（strip 后运行，用 strip 前的 ELF 解析） | 结果与未 strip 时相同 |
| `qmd_test_cxx loop` + `qmd_sig_test.sh`（默认 5 秒间隔，连发 3 次 `SIGUSR2`） | 3 份报告的 trigger 均为 `signal`，泄漏条数 28 → 29 → 30，stderr 汇总行 3 条，进程持续运行，聚合结果中有 `loop_leak(int)` |
| `qmd_test 30` + `kill -USR2` | 报告写出，trigger 为 `signal`，进程继续运行到结束 |
| strip 过的程序 + strip 过的 so（`-O2 -fomit-frame-pointer`） | 报告记录 `app+0x764`、`libleak.so+0x620`；用 strip 前的 ELF 解析出 `main+0x14`、`libcache_insert+0x1c`，与 `addr2line` 的结果一致 |
| 帧指针设置矩阵（程序、so 各两种） | 见 2.4 的表 |
| gawk 处理一段输入 | 300129 次分配、299050 次释放，1079 条存活记录共 642837 字节，归并为 22 个分配点，调用栈最深 12 帧 |
| `bsdtar` | 因 target 缺少 `libzstd.so.1` 无法启动，与 qmd 无关（不加预加载同样失败） |
