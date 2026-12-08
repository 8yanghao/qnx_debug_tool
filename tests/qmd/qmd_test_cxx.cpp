// qmd_test_cxx.cpp — 验证 C++ 程序的内存泄漏能否被 qmd 检测到, 以及调用栈是否正确
//
// 每个 leak_* 函数制造一种典型的 C++ 泄漏, 函数名即期望在报告里看到的分配点。
// normal_* 函数做正确的分配/释放, 不应出现在报告中。
//
// 用法:
//   LD_PRELOAD=/tmp/libqmd.so QMD_OPTIONS="leak_track,backtrace=16" ./qmd_test_cxx
//       跑一遍上面的测试后退出
//   LD_PRELOAD=/tmp/libqmd.so QMD_OPTIONS="leak_track,backtrace=16" ./qmd_test_cxx loop [秒数]
//       跑一遍上面的测试后进入 while(1) 循环, 每隔指定秒数泄漏一笔 (默认 5 秒),
//       用于验证 SIGUSR2 信号触发的泄漏报告: kill -USR2 <pid>
//   ./qmd_test_cxx hold
//       跑一遍上面的测试后停在固定的调用链里 (main -> hold_outer -> hold_middle
//       -> hold_inner), 不再分配, 一直运行到被 kill。用作 qbt 回溯工具的测试目标。
//
// 编译时不要加 -fomit-frame-pointer, 否则调用栈会提前截断 (见 docs/qmd.md 2.4 节)。
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <vector>

// 循环泄漏的默认间隔 (秒)
constexpr int kDefaultLoopInterval = 5;

// 保存指针防止编译器把"分配后未使用"的代码优化掉
static void *g_sink[16];
static int g_sink_n;

static void keep(void *p)
{
    g_sink[g_sink_n++ % 16] = p;
}

// ---------------------------------------------------------------- 典型泄漏

// 1. 裸 new, 从不 delete
__attribute__((noinline)) void leak_new()
{
    int *p = new int(42);
    keep(p);
}

// 2. new[] 数组
__attribute__((noinline)) void leak_new_array()
{
    int *a = new int[64];
    a[0] = 1;
    keep(a);
}

// 3. 堆上的 std::string 对象丢失 (对象和内部缓冲各一笔泄漏)
__attribute__((noinline)) void leak_string()
{
    std::string *s = new std::string("a leaked heap string object");
    keep(s);
}

// 4. 堆上的 std::vector 丢失 (对象和元素存储各一笔泄漏)
__attribute__((noinline)) void leak_vector()
{
    auto *v = new std::vector<int>(100, 7);
    keep(v);
}

// 5. unique_ptr::release() 后不再有人负责释放
__attribute__((noinline)) void leak_unique_ptr_release()
{
    std::unique_ptr<int> p = std::make_unique<int>(7);
    keep(p.release());
}

// 6. shared_ptr 循环引用: 两个对象互相持有, 引用计数永远到不了 0
struct Node {
    std::shared_ptr<Node> peer;
    int payload[8];
};

__attribute__((noinline)) void leak_shared_cycle()
{
    auto a = std::make_shared<Node>();
    auto b = std::make_shared<Node>();
    a->peer = b;
    b->peer = a;
    a->payload[0] = b->payload[0] = 1;
}

// 7. 构造函数抛异常: 构造未完成, 析构函数不会执行, 成员裸指针泄漏
//    (对象本身的内存由编译器在构造失败时释放, 不算泄漏)
class ThrowsInCtor
{
  public:
    ThrowsInCtor() : buf_(new int[32])
    {
        buf_[0] = 1;
        throw std::runtime_error("ctor failed");
    }
    ~ThrowsInCtor()
    {
        delete[] buf_;
    }

  private:
    int *buf_;
};

__attribute__((noinline)) void leak_ctor_throw()
{
    try {
        ThrowsInCtor obj;
    } catch (const std::exception &) {
        // 捕获后继续, buf_ 已经丢了
    }
}

// 8. 异常跳过 delete: 分配后被调用者抛出的异常带出函数
__attribute__((noinline)) static void thrower()
{
    throw std::logic_error("abort the operation");
}

__attribute__((noinline)) void leak_exception_path()
{
    int *buf = new int[16];
    buf[0] = 1;
    try {
        thrower();
        delete[] buf;
    } catch (const std::exception &) {
        keep(buf); // 泄漏: 异常路径上没有 delete
    }
}

// ------------------------------------------------------- 常驻循环 (信号测试)

// 循环中唯一的分配点: 每次调用泄漏一笔, 报告里这条泄漏的数量随时间递增
__attribute__((noinline)) static void loop_leak(int seq)
{
    auto *buf = new int[256];
    buf[0] = seq;
    keep(buf);
}

static void run_leak_loop(int interval_s)
{
    std::printf("qmd_test_cxx: leak loop started, pid %d, one leak every %ds\n",
                static_cast<int>(getpid()), interval_s);
    std::fflush(stdout);
    for (int seq = 1;; seq++) {
        sleep(interval_s);
        loop_leak(seq); // 信号触发的报告延迟到这里的分配时才写出
    }
}

// 停在固定调用链里, 直到进程被 kill (hold_* 定义在文件后面的"固定调用链"一节)
static unsigned long hold_outer();

static void run_hold_mode()
{
    std::printf("qmd_test_cxx: holding in main -> hold_outer -> hold_middle -> "
                "hold_inner, pid %d\n",
                static_cast<int>(getpid()));
    std::fflush(stdout);
    (void)hold_outer();
}

static bool is_mode(int argc, char **argv, const char *mode)
{
    return argc > 1 && std::string(argv[1]) == mode;
}

// 参数: "loop [秒数]" -> 进入循环 (未给秒数用默认值);
// 无参数或 "hold" -> 返回 0, 不进入循环
static int parse_loop_interval(int argc, char **argv)
{
    if (argc < 2 || is_mode(argc, argv, "hold"))
        return 0;
    if (!is_mode(argc, argv, "loop")) {
        std::fprintf(stderr, "usage: %s [loop [seconds] | hold]\n", argv[0]);
        std::exit(2);
    }
    const int seconds = argc > 2 ? std::atoi(argv[2]) : kDefaultLoopInterval;
    if (seconds <= 0) {
        std::fprintf(stderr, "usage: %s [loop [seconds] | hold], seconds must be > 0\n", argv[0]);
        std::exit(2);
    }
    return seconds;
}

// ------------------------------------------------- 固定调用链 (qbt 测试目标)

// 三层调用链 main -> hold_outer -> hold_middle -> hold_inner, qbt 抓到的调用栈
// 应当恰好是这四个函数。
//
// 每层都是有限次循环且返回后调用者还要累加结果, 这样编译器不能把调用优化成
// tail call (如果被调函数永不返回, GCC 会把调用者变成直接跳转, 栈里就没有调用者
// 这一帧了)。内层循环里的空 asm 让 GCC 无法把整个循环推导成公式 (GCC 12 能把
// 纯算术的累加循环直接算出结果), 循环次数取自 volatile 变量。
static volatile unsigned long g_hold_iters = 20000;

__attribute__((noinline)) static unsigned long hold_inner(unsigned long n)
{
    unsigned long x = n;
    for (unsigned long i = 0; i < n; i++) {
        x = x * 6364136223846793005ULL + 1442695040888963407ULL;
        x ^= x >> 33;
        asm volatile("" : "+r"(x));
    }
    return x;
}

__attribute__((noinline)) static unsigned long hold_middle(unsigned long n)
{
    unsigned long total = 0;
    for (unsigned long i = 0; i < n; i++)
        total += hold_inner(n);
    return total;
}

__attribute__((noinline)) static unsigned long hold_outer()
{
    const unsigned long n = g_hold_iters;
    unsigned long total = 0;
    for (unsigned long i = 0; i < n; i++)
        total += hold_middle(n);
    return total;
}

// ------------------------------------------------------------- 正常的分配

__attribute__((noinline)) static void normal_smart_pointers()
{
    auto p = std::make_unique<int>(1);
    auto q = std::make_shared<std::string>("temporary");
    keep(&*q);
    if (*p == 1)
        std::puts("");
}

__attribute__((noinline)) static void normal_containers()
{
    std::vector<int> v;
    for (int i = 0; i < 200; i++)
        v.push_back(i);
    std::string s;
    for (int i = 0; i < 50; i++)
        s += "chunk";
    if (v.back() == 199 && !s.empty())
        std::puts("");
}

__attribute__((noinline)) static void normal_new_delete()
{
    for (int i = 0; i < 100; i++) {
        int *p = new int(i);
        int *a = new int[32];
        a[0] = *p;
        delete[] a;
        delete p;
    }
}

int main(int argc, char **argv)
{
    const int loop_interval = parse_loop_interval(argc, argv);
    const bool hold = is_mode(argc, argv, "hold");
    normal_new_delete();
    leak_new();
    normal_containers();
    leak_new_array();
    leak_string();
    normal_smart_pointers();
    leak_vector();
    leak_unique_ptr_release();
    leak_shared_cycle();
    leak_ctor_throw();
    leak_exception_path();
    normal_containers();
    std::puts("qmd_test_cxx: one-shot tests done");
    if (hold)
        run_hold_mode(); // 不返回
    if (loop_interval > 0)
        run_leak_loop(loop_interval);
    return 0;
}
