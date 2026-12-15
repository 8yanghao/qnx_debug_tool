// qmd_test_cxx.cpp — Verify that qmd detects C++ memory leaks and reports correct call stacks
//
// Each leak_* function creates a typical C++ leak; its name is the expected allocation site in the
// report. normal_* functions allocate/free correctly and should not appear in reports.
//
// Usage:
//   LD_PRELOAD=/tmp/libqmd.so QMD_OPTIONS="leak_track,backtrace=16" ./qmd_test_cxx
//       Run the tests above once, then exit
//   LD_PRELOAD=/tmp/libqmd.so QMD_OPTIONS="leak_track,backtrace=16" ./qmd_test_cxx loop [seconds]
//       Run the tests above once, then enter a while(1) loop, leaking once per interval (default 5
//       seconds), to verify SIGUSR2-triggered leak reports: kill -USR2 <pid>
//   ./qmd_test_cxx hold
//       Run the tests above once, then stay in a fixed call chain (main -> hold_outer ->
//       hold_middle
//       -> hold_inner), with no further allocations, until killed. Used as a target for qbt
//       backtrace tests.
//
// Do not compile with -fomit-frame-pointer: it truncates call stacks (see docs/qmd.md section 2.4).
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <vector>

// Default interval between loop leaks (seconds)
constexpr int kDefaultLoopInterval = 5;

// Retain pointers to prevent the compiler from optimizing away unused allocations
static void *g_sink[16];
static int g_sink_n;

static void keep(void *p)
{
    g_sink[g_sink_n++ % 16] = p;
}

// ---------------------------------------------------------------- Typical leaks

// 1. Raw new, never deleted
__attribute__((noinline)) void leak_new()
{
    int *p = new int(42);
    keep(p);
}

// 2. new[] array
__attribute__((noinline)) void leak_new_array()
{
    int *a = new int[64];
    a[0] = 1;
    keep(a);
}

// 3. Lost heap-allocated std::string (one leak for the object and one for its internal buffer)
__attribute__((noinline)) void leak_string()
{
    std::string *s = new std::string("a leaked heap string object");
    keep(s);
}

// 4. Lost heap-allocated std::vector (one leak for the object and one for element storage)
__attribute__((noinline)) void leak_vector()
{
    auto *v = new std::vector<int>(100, 7);
    keep(v);
}

// 5. No owner to free the allocation after unique_ptr::release()
__attribute__((noinline)) void leak_unique_ptr_release()
{
    std::unique_ptr<int> p = std::make_unique<int>(7);
    keep(p.release());
}

// 6. shared_ptr reference cycle: two objects own each other, so reference counts never reach 0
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

// 7. Throwing constructor: construction is incomplete, so no destructor runs and the raw pointer
// member leaks
//    (The compiler frees the object storage when construction fails; that storage does not leak)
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
        // Catch and continue; buf_ is already lost
    }
}

// 8. Exception skips delete: after allocation, an exception from a callee unwinds out of the
// function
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
        keep(buf); // Leak: no delete on the exception path
    }
}

// ------------------------------------------------------- Persistent loop (signal tests)

// Only allocation site in the loop: each call leaks once, so its leak count in the report grows
// over time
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
        loop_leak(seq); // Signal-triggered reports are deferred until the allocation here
    }
}

// Stay in a fixed call chain until killed (hold_* definitions are in the "Fixed call chain" section
// below)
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

// Arguments: "loop [seconds]" -> enter the loop (use the default if seconds are omitted);
// No arguments or "hold" -> return 0 without entering the loop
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

// ------------------------------------------------- Fixed call chain (qbt test target)

// Three-level call chain main -> hold_outer -> hold_middle -> hold_inner; the stack captured by qbt
// should contain exactly these four functions.
//
// Each level has finite loops, and callers accumulate results after calls return, preventing
// tail-call optimization (if a callee never returns, GCC replaces the caller with a direct jump,
// removing its stack frame). Empty asm in the inner loop prevents GCC from reducing the loop to a
// formula (GCC 12 can compute pure arithmetic sums directly); loop counts come from a volatile
// variable.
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

// ------------------------------------------------------------- Normal allocations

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
        run_hold_mode(); // Does not return
    if (loop_interval > 0)
        run_leak_loop(loop_interval);
    return 0;
}
