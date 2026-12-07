/*
 * qbt.c — QNX process thread backtrace tool
 * version: 1.0
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <dirent.h>
#include <sys/elf.h>
#include <limits.h>
#include <sys/neutrino.h>
#include <sys/procfs.h>
#include <sys/states.h>
#include <backtrace.h>
#include <libunwind-nto.h> /* unw_nto_create/get_proc_name: on-target symbol names */

#define QBT_VERSION "1.0.0"
#define MAX_TARGETS 64
#define MAX_THREADS 4096
#define BUILDID_MAX 64

static struct {
    int tid; /* 0: all threads */
    int depth;
    int count;
    int interval_ms;
    int coherent;   /* -c: SIGSTOP whole process then backtrace */
    int map_only;   /* -m: only print memory mapping */
    int raw;        /* -r: raw pidin style output */
    int no_buildid; /* -B: do not read BuildID */
    int funcs;      /* -f: resolve function names on target (libunwind-nto) */
} opt = {.depth = 64, .count = 1, .interval_ms = 1000};

/* -c mode: frozen process, need resume on abnormal exit */
static volatile pid_t stopped_pid = -1;

static const char *state_names[] = {
    "DEAD",       "RUNNING",    "READY",       "SEND",        "RECEIVE",     "REPLY",
    "MQ_SEND",    "MQ_RECEIVE", "WAITPAGE",    "SIGSUSPEND",  "SIGWAITINFO", "NANOSLEEP",
    "MUTEX",      "CONDVAR",    "JOIN",        "INTR",        "SEM",         "WAITCTX",
    "RWLOCK_RD",  "RWLOCK_WR",  "BARRIER",     "PIPE",        "223",         "WAIT",
    "MUON_MUTEX", "TRACEBUF",   "INTR_ATT_EV", "TIMER_DELEG", "DESTROY"};

static const char *state_str(unsigned s)
{
    return s < sizeof(state_names) / sizeof(state_names[0]) ? state_names[s] : "?";
}

static const char *base_name(const char *path)
{
    const char *p = strrchr(path, '/');
    return p ? p + 1 : path;
}

static void usage(const char *prog)
{
    fprintf(stderr,
            "qbt %s - view backtrace for any QNX process threads\n"
            "Usage: %s -p <pid|name> [options]\n"
            "  -p <pid|name>   target process, repeatable; name matches executable basename\n"
            "  -t <tid>        only trace specified thread (default all threads)\n"
            "  -d <depth>      max stack depth (default 64)\n"
            "  -n <count>      sample times (default 1)\n"
            "  -i <ms>         sample interval in ms (default 1000)\n"
            "  -c              coherent snapshot: SIGSTOP whole process, backtrace then SIGCONT\n"
            "  -m              only print memory mapping\n"
            "  -r              raw address output (pidin backtrace format)\n"
            "  -B              do not load BuildID\n"
            "  -f              resolve function names on target via libunwind-nto\n"
            "                  (only modules whose ELF on target has symtab/dynsym)\n"
            "\n"
            "Output can be parsed on host by qbt_symbolize.py for function/line info.\n",
            QBT_VERSION, prog);
}

/* -------- BuildID: read NT_GNU_BUILD_ID from ELF -------- */
static void read_buildid(const char *path, char *out, size_t outlen)
{
    snprintf(out, outlen, "-");
    int fd = open(path, O_RDONLY);
    if (fd == -1)
        return;

    Elf64_Ehdr eh;
    if (pread(fd, &eh, sizeof(eh), 0) != sizeof(eh) || memcmp(eh.e_ident, ELFMAG, SELFMAG) != 0 ||
        eh.e_ident[EI_CLASS] != ELFCLASS64)
        goto out;

    for (int i = 0; i < eh.e_phnum; i++) {
        Elf64_Phdr ph;
        if (pread(fd, &ph, sizeof(ph), eh.e_phoff + (off_t)i * eh.e_phentsize) != sizeof(ph))
            break;
        if (ph.p_type != PT_NOTE || ph.p_filesz == 0 || ph.p_filesz > 4096)
            continue;

        unsigned char buf[4096];
        if (pread(fd, buf, ph.p_filesz, ph.p_offset) != (size_t)ph.p_filesz)
            continue;

        size_t off = 0;
        while (off + sizeof(Elf64_Nhdr) <= ph.p_filesz) {
            Elf64_Nhdr *nh = (Elf64_Nhdr *)(buf + off);
            size_t name_off = off + sizeof(*nh);
            size_t desc_off = name_off + ((nh->n_namesz + 3) & ~3U);
            size_t next = desc_off + ((nh->n_descsz + 3) & ~3U);
            if (next > ph.p_filesz)
                break;

            if (nh->n_type == NT_GNU_BUILD_ID && nh->n_namesz == 4 &&
                memcmp(buf + name_off, "GNU", 4) == 0) {
                size_t k = 0;
                for (unsigned j = 0; j < nh->n_descsz && k + 3 <= outlen; j++) {
                    k += snprintf(out + k, outlen - k, "%02x", buf[desc_off + j]);
                }
                goto out;
            }
            off = next;
        }
    }
out:
    close(fd);
}

/* -------- procfs helpers -------- */
static int list_threads(int fd, procfs_status *st, int max);

/* -------- freeze / resume (-c) -------- */
static void thaw(void)
{
    if (stopped_pid > 0) {
        kill(stopped_pid, SIGCONT);
        stopped_pid = -1;
    }
}

static void on_fatal_signal(int sig)
{
    thaw();
    signal(sig, SIG_DFL);
    raise(sig);
}

static int freeze(pid_t pid, int fd)
{
    procfs_info info;
    if (pid == getpid()) {
        fprintf(stderr, "qbt: -c cannot apply to self\n");
        return -1;
    }

    /* if already stopped, skip */
    if (devctl(fd, DCMD_PROC_INFO, &info, sizeof(info), NULL) == EOK &&
        (info.flags & _NTO_PF_STOPPED))
        return 0;

    if (kill(pid, SIGSTOP) == -1) {
        fprintf(stderr, "qbt: SIGSTOP %d failed: %s\n", pid, strerror(errno));
        return -1;
    }
    stopped_pid = pid;

    /* SIGSTOP is async; wait threads enter STOPPED state, up to 200ms */
    static procfs_status st[MAX_THREADS];
    for (int retry = 0; retry < 200; retry++) {
        int n = list_threads(fd, st, MAX_THREADS), done = 1;
        for (int i = 0; i < n; i++) {
            if (!(st[i].flags & _DEBUG_FLAG_STOPPED) && st[i].state != STATE_DEAD)
                done = 0;
        }
        if (done)
            return 0;
        usleep(1000);
    }
    fprintf(stderr,
            "qbt: warning: some threads not stopped within 200ms, backtrace may be inconsistent\n");
    return 0;
}

/* -------- procfs helpers -------- */
static int open_ctl(pid_t pid)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/ctl", pid);
    return open(path, O_RDONLY);
}

/* get executable path of process */
static int proc_exe_path(int fd, char *out, size_t outlen)
{
    struct {
        procfs_debuginfo info;
        char buf[PATH_MAX];
    } dbg;
    memset(&dbg, 0, sizeof(dbg));
    if (devctl(fd, DCMD_PROC_MAPDEBUG_BASE, &dbg, sizeof(dbg), NULL) != EOK)
        return -1;

    /* procnto path does not have leading '/' */
    snprintf(out, outlen, "%s%s", dbg.info.path[0] == '/' ? "" : "/", dbg.info.path);
    return 0;
}

static void thread_name(int fd, int tid, char *out, size_t outlen)
{
    struct _thread_name tn;
    procfs_threadctl tc;
    memset(&tc, 0, sizeof(tc));
    tc.tid = tid;
    tc.cmd = _NTO_TCTL_NAME;
    tn.new_name_len = -1;
    tn.name_buf_len = sizeof(tc.data) - sizeof(tn);
    out[0] = '\0';
    if (devctl(fd, DCMD_PROC_THREADCTL, &tc, sizeof(tc), NULL) == EOK)
        snprintf(out, outlen, "%s", tn.name_buf);
}

/* enumerate threads via DCMD_PROC_TIDSTATUS: return next tid */
static int list_threads(int fd, procfs_status *st, int max)
{
    int n = 0;
    for (int tid = 1; n < max; tid = st[n - 1].tid + 1) {
        memset(&st[n], 0, sizeof(st[n]));
        st[n].tid = tid;
        if (devctl(fd, DCMD_PROC_TIDSTATUS, &st[n], sizeof(st[n]), NULL) != EOK)
            break;
        if (st[n].tid < tid)
            break;
        n++;
    }
    return n;
}

/* -------- resolve target: pid number or process name -------- */
static int resolve_targets(const char *arg, pid_t *pids, int max)
{
    char *end;
    long v = strtol(arg, &end, 0);
    if (*arg && *end == '\0') {
        pids[0] = (pid_t)v;
        return 1;
    }

    DIR *d = opendir("/proc");
    if (!d) {
        perror("opendir /proc");
        return 0;
    }

    int n = 0;
    struct dirent *de;
    while ((de = readdir(d)) && n < max) {
        pid_t pid = (pid_t)strtol(de->d_name, &end, 10);
        if (*end != '\0' || pid <= 1)
            continue;

        int fd = open_ctl(pid);
        if (fd == -1)
            continue;

        char path[PATH_MAX];
        if (proc_exe_path(fd, path, sizeof(path)) == 0 && strcmp(base_name(path), arg) == 0) {
            pids[n++] = pid;
        }
        close(fd);
    }
    closedir(d);
    return n;
}

/* -------- print memory map -------- */
static void print_mmap(bt_memmap_t *mm)
{
    /* Official API first (docs: backtrace_Print_memmap tech note).
     * NOTE: verified in SDP8.0 aarch64le libbacktrace.so.1 this is a stub
     * ("mov w0,#0; ret") — prints nothing. Custom lines below carry the
     * build IDs the host-side symbolizer needs. */
    char off[1024] = ""; /* the stub leaves the buffer untouched */
    if (bt_sprn_memmap(mm, off, sizeof(off)) != -1 && off[0]) {
        off[sizeof(off) - 1] = '\0';
        puts(off);
    }
    for (int i = 0; i < mm->count; i++) {
        bt_mem_region_t *r = &mm->region[i];
        char bid[BUILDID_MAX * 2 + 1] = "-";
        if (!opt.no_buildid && r->name)
            read_buildid(r->name, bid, sizeof(bid));
        printf("# map %d %s vaddr=0x%lx reloc=0x%lx buildid=%s\n", i, r->name ? r->name : "?",
               (unsigned long)r->vaddr, (unsigned long)r->reloc, bid);
    }
}

static void dump_thread(pid_t pid, int fd, procfs_status *st, bt_memmap_t *mm)
{
    bt_accessor_t acc;
    bt_addr_t pc[opt.depth];
    char name[128];
    int count;

    if (bt_init_accessor(&acc, BT_PROCESS, pid, st->tid) == -1) {
        printf("--- tid %d bt_init_accessor failed: %s\n", st->tid, strerror(errno));
        return;
    }

    if (opt.coherent)
        bt_set_flags(&acc, BTF_LIVE_BACKTRACE, 1);
    count = bt_get_backtrace(&acc, pc, opt.depth);
    int err = errno;
    bt_release_accessor(&acc);

    thread_name(fd, st->tid, name, sizeof(name));
    printf("--- tid %d \"%s\" %s prio %d\n", st->tid, name, state_str(st->state), st->priority);

    if (count <= 0) {
        printf("  (no backtrace: %s)\n", count < 0 ? strerror(err) : "empty");
        return;
    }

    bt_addr_t rel[count], off[count];
    int idx[count];
    char *files[count];
    bt_translate_addrs(mm, pc, count, rel, off, idx, files);

    /* -f: resolve function names on the target itself. libbacktrace has no
     * symbol lookup (bt_sprnf_addrs only formats addr/file/offset), the name
     * resolution lives one layer down in libunwind-nto: unw_nto_get_proc_name
     * reads the mapped ELF (symtab, then dynsym, then .gnu_debugdata) of the
     * target process and returns the enclosing symbol + offset. */
    unw_addr_space_t as = NULL;
    void *uh = NULL;
    if (opt.funcs) {
        as = unw_create_addr_space(&unw_nto_accessors, 0);
        if (as)
            uh = unw_nto_create(pid, st->tid);
        if (!uh) {
            if (as)
                unw_destroy_addr_space(as);
            as = NULL;
            fprintf(stderr, "qbt: tid %d unw_nto_create failed: %s\n", st->tid, strerror(errno));
        }
    }

    for (int i = 0; i < count; i++) {
        int known = (idx[i] >= 0 && idx[i] < mm->count);
        char modname[PATH_MAX] = "??";
        bt_addr_t fo = 0;

        if (known) {
            /* official API: which module does this address belong to.
             * bt_sprnf_addrs "%f" yields the module path ("--" if unknown),
             * which is the same string the "# map" lines carry. */
            char p[PATH_MAX];
            *p = '\0';
            if (bt_sprnf_addrs(mm, &pc[i], 1, "%f", p, sizeof(p), NULL) != -1 && p[0] != '\0' &&
                strcmp(p, "--") != 0)
                snprintf(modname, sizeof(modname), "%s", base_name(p));
            else if (files[i])
                snprintf(modname, sizeof(modname), "%s", base_name(files[i]));
            /* rel[i] == pc - region.reloc == the official "%l" value, i.e. the
             * link-time ELF vaddr of this pc (see bt_mem_region_t). */
            fo = rel[i];
        }

        if (opt.funcs) {
            /* Function name resolved on the target: libbacktrace has no symbol
             * lookup (bt_sprnf_addrs only formats addr/file/offset); the name
             * resolution lives one layer down in libunwind-nto:
             * unw_nto_get_proc_name reads the mapped ELF (symtab, then dynsym,
             * then .gnu_debugdata) of the target process and returns the
             * enclosing symbol plus the offset inside it. */
            char fn[160] = "";
            unw_word_t fn_off = 0;
            int have_fn = 0;

            if (as &&
                unw_nto_get_proc_name(as, (unw_word_t)pc[i], fn, sizeof(fn), &fn_off, uh) == 0 &&
                fn[0] != '\0')
                have_fn = 1;

            if (known)
                printf("  #%-2d 0x%016lx %s+0x%lx (map %d) [%s+0x%lx]\n", i, (unsigned long)pc[i],
                       modname, (unsigned long)fo, idx[i], have_fn ? fn : "?",
                       (unsigned long)fn_off);
            else
                printf("  #%-2d 0x%016lx ?? [%s+0x%lx]\n", i, (unsigned long)pc[i],
                       have_fn ? fn : "?", (unsigned long)fn_off);
            continue;
        }

        if (known)
            printf("  #%-2d 0x%016lx %s+0x%lx (map %d)\n", i, (unsigned long)pc[i], modname,
                   (unsigned long)fo, idx[i]);
        else
            printf("  #%-2d 0x%016lx ??\n", i, (unsigned long)pc[i]);
    }

    if (uh)
        unw_nto_destroy(uh);
    if (as)
        unw_destroy_addr_space(as);
}

static int dump_process(pid_t pid)
{
    /* pid 1: procnto kernel threads, no user stack, reject */
    if (pid == 1) {
        fprintf(stderr, "qbt: pid 1 (procnto) not supported\n");
        return -1;
    }

    int fd = open_ctl(pid);
    if (fd == -1) {
        fprintf(stderr, "qbt: open /proc/%d/ctl failed: %s\n", pid, strerror(errno));
        return -1;
    }

    char exe[PATH_MAX] = "?";
    proc_exe_path(fd, exe, sizeof(exe));

    bt_accessor_t acc;
    bt_memmap_t mm;
    if (bt_init_accessor(&acc, BT_PROCESS, pid, 1) == -1) {
        fprintf(stderr, "qbt: bt_init_accessor(%d) failed: %s\n", pid, strerror(errno));
        goto out_fd;
    }
    if (bt_load_memmap(&acc, &mm) == -1) {
        fprintf(stderr, "qbt: bt_load_memmap(%d) failed: %s\n", pid, strerror(errno));
        goto out_acc;
    }

    /* static: 4096 entries (~750KB) would overflow the default stack if
     * declared as a local — SIGDOOM on function entry */
    static procfs_status st[MAX_THREADS];
    int n = list_threads(fd, st, MAX_THREADS);

    if (opt.coherent && !opt.map_only && freeze(pid, fd) == -1)
        goto out_mm;

    if (!opt.raw) {
        struct timespec ts;
        char tbuf[32];
        clock_gettime(CLOCK_REALTIME, &ts);
        strftime(tbuf, sizeof(tbuf), "%F %T", localtime(&ts.tv_sec));
        printf("=== pid %d (%s) threads: %d time: %s.%03ld %s\n", pid, exe, n, tbuf,
               ts.tv_nsec / 1000000, opt.coherent ? "[coherent]" : "");
    }

    print_mmap(&mm);

    if (!opt.map_only) {
        if (opt.raw)
            printf("pid-tid backtrace\n");
        for (int i = 0; i < n; i++) {
            if (opt.tid == 0 || st[i].tid == opt.tid)
                dump_thread(pid, fd, &st[i], &mm);
        }
    }

    thaw();
    printf("\n");
    fflush(stdout);

out_mm:
    bt_unload_memmap(&mm);
out_acc:
    bt_release_accessor(&acc);
out_fd:
    close(fd);
    return 0;
}

int main(int argc, char *argv[])
{
    pid_t pids[MAX_TARGETS];
    int npids = 0, c;

    while ((c = getopt(argc, argv, "p:t:d:n:i:cmrfB")) != -1) {
        switch (c) {
            case 'p': {
                int n = resolve_targets(optarg, pids + npids, MAX_TARGETS - npids);
                if (n == 0) {
                    fprintf(stderr, "qbt: cannot find process '%s'\n", optarg);
                    return EXIT_FAILURE;
                }
                npids += n;
                break;
            }
            case 't':
                opt.tid = atoi(optarg);
                break;
            case 'd':
                opt.depth = atoi(optarg);
                break;
            case 'n':
                opt.count = atoi(optarg);
                break;
            case 'i':
                opt.interval_ms = atoi(optarg);
                break;
            case 'c':
                opt.coherent = 1;
                break;
            case 'm':
                opt.map_only = 1;
                break;
            case 'r':
                opt.raw = 1;
                break;
            case 'B':
                opt.no_buildid = 1;
                break;
            case 'f':
                opt.funcs = 1;
                break;
            default:
                usage(argv[0]);
                return c == 'h' ? EXIT_SUCCESS : EXIT_FAILURE;
        }
    }

    if (npids == 0 || opt.depth <= 0 || opt.count <= 0) {
        usage(argv[0]);
        return EXIT_FAILURE;
    }

    /* ensure frozen process is resumed on any exit path */
    atexit(thaw);
    signal(SIGTERM, on_fatal_signal);
    signal(SIGINT, on_fatal_signal);
    signal(SIGHUP, on_fatal_signal);
    signal(SIGQUIT, on_fatal_signal);
    signal(SIGSEGV, on_fatal_signal);
    signal(SIGBUS, on_fatal_signal);

    int failed = 0;
    for (int s = 0; s < opt.count; s++) {
        if (s > 0)
            usleep(opt.interval_ms * 1000);
        for (int i = 0; i < npids; i++) {
            if (dump_process(pids[i]) == -1)
                failed = 1;
        }
    }
    return failed ? EXIT_FAILURE : EXIT_SUCCESS;
}
