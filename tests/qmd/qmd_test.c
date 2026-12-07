/* qmd_test.c — 泄漏检测测试: 3 处故意泄漏 + 正常流量; -O0 防止死分配消除
 * 用法: qmd_test [秒数]   (带秒数则 sleep, 用于 SIGUSR2 触发测试)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void leak_small(void)
{
    char *p = malloc(111); /* 泄漏 1: 小块 */
    p[0] = 1;
}

static void leak_big(void)
{
    char *p = calloc(1, 4096); /* 泄漏 2: calloc 大块 */
    p[0] = 2;
}

static void leak_strdup(void)
{
    char *s = strdup("leaky-string"); /* 泄漏 3: strdup 内部 malloc */
    s[0] = 'x';
}

static void leak_realloc(void)
{
    char *p = realloc(NULL, 64); /* 泄漏 4: realloc(NULL) 路径 */
    p = realloc(p, 256);
    p[0] = 3;
}

static void normal_traffic(int n)
{
    for (int i = 0; i < n; i++) {
        char *p = malloc(64);
        p[0] = (char)i;
        free(p);
        char *q = calloc(4, 16);
        q[0] = 1;
        free(q);
        p = realloc(NULL, 32); /* realloc(NULL) = malloc */
        p = realloc(p, 128);   /* realloc 移动 */
        free(p);
    }
}

int main(int argc, char **argv)
{
    printf("qmd_test: start\n");
    normal_traffic(100);
    leak_small();
    normal_traffic(50);
    leak_big();
    leak_strdup();
    leak_realloc();
    normal_traffic(50);
    printf("qmd_test: done\n");
    if (argc > 1) {
        int secs = atoi(argv[1]);
        printf("qmd_test: looping %ds for SIGUSR2 test\n", secs);
        for (int i = 0; i < secs; i++) {
            sleep(1);
            char *tick = malloc(16); /* 每秒一次分配, 给延迟 dump 提供触发点 */
            tick[0] = (char)i;
            free(tick);
        }
        printf("qmd_test: woke up\n");
    }
    return 0;
}
