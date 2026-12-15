/* qmd_test.c — Leak detection test: 3 intentional leaks + normal traffic; -O0 prevents dead
 * allocation elimination Usage: qmd_test [seconds]   (sleep if seconds are provided, for
 * SIGUSR2-triggered tests)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void leak_small(void)
{
    char *p = malloc(111); /* Leak 1: small block */
    p[0] = 1;
}

static void leak_big(void)
{
    char *p = calloc(1, 4096); /* Leak 2: large calloc block */
    p[0] = 2;
}

static void leak_strdup(void)
{
    char *s = strdup("leaky-string"); /* Leak 3: malloc inside strdup */
    s[0] = 'x';
}

static void leak_realloc(void)
{
    char *p = realloc(NULL, 64); /* Leak 4: realloc(NULL) path */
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
        p = realloc(p, 128);   /* realloc move */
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
            char *tick = malloc(16); /* One allocation per second to trigger deferred dumps */
            tick[0] = (char)i;
            free(tick);
        }
        printf("qmd_test: woke up\n");
    }
    return 0;
}
