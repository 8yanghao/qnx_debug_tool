/* bt_self_test.c — Verify local unw_backtrace backtracing (current thread) */
#include <stdio.h>
#include <libunwind.h>

static int depth3(void)
{
    void *pc[16];
    int n = unw_backtrace(pc, 16);
    printf("unw_backtrace -> n=%d\n", n);
    for (int i = 0; i < n; i++)
        printf("  #%d 0x%lx\n", i, (unsigned long)pc[i]);
    return n;
}

static int depth2(void)
{
    return depth3();
}
static int depth1(void)
{
    return depth2();
}

int main(void)
{
    depth1();
    return 0;
}
