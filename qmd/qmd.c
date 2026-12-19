/*
 * qmd.c — QNX malloc debug: LD_PRELOAD memory leak detection (inspired by Android malloc_debug)
 * v1.0 scope: leak_track + backtrace, atexit/SIGUSR2 dump
 *
 * Usage:
 *   LD_PRELOAD=/tmp/libqmd.so QMD_OPTIONS="leak_track,backtrace=16,verbose" ./app
 *
 * Options (comma-separated):
 *   leak_track        Enable allocation tracking and leak reports (otherwise bypass entirely, zero
 * overhead) backtrace[=N]     Allocation backtrace depth: default 16, 0 disables, maximum 32
 *   verbose           Print the initialization banner to stderr
 *
 * Report: <dir>/qmd.<pid>.txt, where <dir> comes from QMD_REPORT_DIR (default /tmp); when the
 * report cannot be created there, /var is used instead. QMD_DUMP_FILE, when set, names the whole
 * file (%d expands to pid). Triggers: process exit (atexit) or SIGUSR2 (dump runs on the next
 * allocation).
 * Format: qbt-compatible (map + frame lines); symbolize with qbt_symbolize.py
 */
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <time.h>
#include <sys/elf.h>
#include <sys/mman.h>
#include <pthread.h>
#include <dlfcn.h>
#include <libunwind.h>
#include <backtrace.h>

#define QMD_VERSION        "1.0.0"
#define QMD_MAX_BT         32
#define QMD_DEF_BT         16
#define QMD_NBUCKETS       (1u << 16) /* 64K buckets, 512KB, lazily allocated with mmap */
#define QMD_RECBLOCK       4096       /* Record blocks: 4096 records per block */
#define QMD_DEF_REPORT_DIR "/tmp"     /* Used when QMD_REPORT_DIR is not set */
#define QMD_ALT_REPORT_DIR "/var" /* Used when the report cannot be opened in the first choice */
#define QMD_PATH_MAX       256

/* ------------------------------------------------------------------ Configuration */
static int qmd_track; /* leak_track enabled */
static int qmd_bt_depth = QMD_DEF_BT;
static int qmd_verbose;
static char qmd_dump_path[QMD_PATH_MAX];  /* From QMD_DUMP_FILE; empty when not set */
static char qmd_report_dir[QMD_PATH_MAX]; /* From QMD_REPORT_DIR; empty when not set */

/* ------------------------------------------------------------ Real functions */
static void *(*real_malloc)(size_t);
static void (*real_free)(void *);
static void *(*real_calloc)(size_t, size_t);
static void *(*real_realloc)(void *, size_t);
static void *(*real_memalign)(size_t, size_t);
static void *(*real_aligned_alloc)(size_t, size_t);
static int (*real_posix_memalign)(void **, size_t, size_t);
static void *(*real_valloc)(size_t);

static int qmd_inited; /* 0 not initialized, 1 done */
static int qmd_initializing;

/* -------------------------------------------------- Boot arena (recursion guard) */
/* dlsym allocates during initialization; fall back to a static arena, with no tracking or freeing
 */
static char boot_arena[16384] __attribute__((aligned(16)));
static size_t boot_used;

static int is_boot_ptr(const void *p)
{
    return (const char *)p >= boot_arena && (const char *)p < boot_arena + sizeof(boot_arena);
}

static void *boot_alloc(size_t sz)
{
    sz = (sz + 15) & ~(size_t)15;
    if (boot_used + sz > sizeof(boot_arena))
        return NULL;
    void *p = boot_arena + boot_used;
    boot_used += sz;
    return p;
}

/* ------------------------------------------------------------------ Records */
typedef struct alloc_rec {
    struct alloc_rec *hnext; /* Hash chain */
    struct alloc_rec *fnext; /* Free list */
    void *ptr;
    size_t size;
    unsigned tid;
    unsigned seq; /* Global allocation sequence number */
    int nframes;
    bt_addr_t pc[QMD_MAX_BT];
} alloc_rec_t;

static alloc_rec_t **qmd_buckets;
static alloc_rec_t *qmd_freelist;
static struct alloc_rec_block {
    struct alloc_rec_block *next;
    alloc_rec_t recs[QMD_RECBLOCK];
} *qmd_blocks;

static pthread_mutex_t qmd_lock = PTHREAD_MUTEX_INITIALIZER;
static __thread int in_hook; /* TLS recursion guard */

static struct {
    unsigned long total_allocs, total_frees;
    unsigned long live_bytes, live_count;
    unsigned long peak_bytes;
    unsigned long overflow; /* Untracked allocations due to arena exhaustion */
    unsigned seq;
} st;

static bt_accessor_t
    qmd_acc; /* Used by bt_load_memmap during dumps (self-backtraces use unw_backtrace;
               BT_SELF accessor initialization returns EINVAL on QNX8, but
               bt_load_memmap still works with its default self semantics) */

/* ---------------------------------------------------------- Output without FILE */
static void outf(int fd, const char *fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0)
        write(fd, buf, (size_t)n);
}

/* ------------------------------------------------------------------ Record pool */
static alloc_rec_t *rec_new(void)
{
    if (qmd_freelist) {
        alloc_rec_t *r = qmd_freelist;
        qmd_freelist = r->fnext;
        return r;
    }
    struct alloc_rec_block *b =
        mmap(NULL, sizeof(*b), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON | MAP_LAZY, -1, 0);
    if (b == MAP_FAILED)
        return NULL;
    b->next = qmd_blocks;
    qmd_blocks = b;
    for (int i = QMD_RECBLOCK - 1; i >= 1; i--) {
        b->recs[i].fnext = qmd_freelist;
        qmd_freelist = &b->recs[i];
    }
    return &b->recs[0];
}

static size_t ptr_hash(const void *p)
{
    uint64_t h = (uint64_t)(uintptr_t)p >> 4;
    h *= 0x9E3779B97F4A7C15ULL;
    return (size_t)(h >> 48) & (QMD_NBUCKETS - 1);
}

/* Caller must hold the lock */
static void rec_insert(void *ptr, size_t sz, const bt_addr_t *pc, int n)
{
    alloc_rec_t *r = rec_new();
    if (!r) {
        st.overflow++;
        return;
    }
    size_t h = ptr_hash(ptr);
    r->hnext = qmd_buckets[h];
    qmd_buckets[h] = r;
    r->ptr = ptr;
    r->size = sz;
    r->tid = (unsigned)pthread_self();
    r->seq = ++st.seq;
    r->nframes = n;
    memcpy(r->pc, pc, (size_t)n * sizeof(pc[0]));
    st.total_allocs++;
    st.live_count++;
    st.live_bytes += sz;
    if (st.live_bytes > st.peak_bytes)
        st.peak_bytes = st.live_bytes;
}

/* Caller must hold the lock; return 1 if the pointer was in the table */
static int rec_remove(void *ptr)
{
    size_t h = ptr_hash(ptr);
    for (alloc_rec_t **pp = &qmd_buckets[h]; *pp; pp = &(*pp)->hnext) {
        if ((*pp)->ptr == ptr) {
            alloc_rec_t *r = *pp;
            *pp = r->hnext;
            st.total_frees++;
            st.live_count--;
            st.live_bytes -= r->size;
            r->fnext = qmd_freelist;
            qmd_freelist = r;
            return 1;
        }
    }
    return 0; /* Untracked pointer (e.g. allocated before this library was loaded) */
}

/* -------------------------------------------------- BuildID reading (for reports) */
static void read_buildid(const char *path, char *out, size_t outlen)
{
    snprintf(out, outlen, "-");
    int fd = open(path, O_RDONLY);
    if (fd == -1)
        return;
    Elf64_Ehdr eh;
    if (pread(fd, &eh, sizeof(eh), 0) != sizeof(eh) || memcmp(eh.e_ident, ELFMAG, SELFMAG) != 0)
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
                for (unsigned j = 0; j < nh->n_descsz && k + 3 <= outlen; j++)
                    k += snprintf(out + k, outlen - k, "%02x", buf[desc_off + j]);
                goto out;
            }
            off = next;
        }
    }
out:
    close(fd);
}

/* ------------------------------------------------------------------ dump */
static volatile sig_atomic_t qmd_dump_flag; /* Set by SIGUSR2 */
static int qmd_dumping;                     /* Dump reentrancy guard */

static int rec_cmp_size(const void *a, const void *b)
{
    const alloc_rec_t *ra = *(const alloc_rec_t *const *)a;
    const alloc_rec_t *rb = *(const alloc_rec_t *const *)b;
    if (rb->size != ra->size)
        return rb->size > ra->size ? 1 : -1;
    return 0;
}

/* Open <dir>/qmd.<pid>.txt; returns the descriptor or -1 */
static int open_report_in(const char *dir, char *path, size_t pathlen)
{
    snprintf(path, pathlen, "%s/qmd.%d.txt", dir, (int)getpid());
    return open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
}

/* Open the report file for this dump and fill `path` with its name.  With
 * QMD_DUMP_FILE that template is used as is.  Otherwise the report goes to the
 * directory from QMD_REPORT_DIR (default /tmp); when it cannot be opened there,
 * /var is tried and the switch is reported on stderr.  Returns -1 when neither
 * works, after reporting the reason. */
static int open_report(char *path, size_t pathlen)
{
    if (qmd_dump_path[0]) {
        char pat[QMD_PATH_MAX];
        snprintf(pat, sizeof(pat), "%s", qmd_dump_path);
        snprintf(path, pathlen, pat, (int)getpid());
        int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd == -1)
            outf(2, "qmd: cannot open %s: %s\n", path, strerror(errno));
        return fd;
    }

    const char *first = qmd_report_dir[0] ? qmd_report_dir : QMD_DEF_REPORT_DIR;
    int fd = open_report_in(first, path, pathlen);
    if (fd != -1)
        return fd;
    int err = errno;
    char failed[QMD_PATH_MAX + 32];
    snprintf(failed, sizeof(failed), "%s", path);

    fd = open_report_in(QMD_ALT_REPORT_DIR, path, pathlen);
    if (fd == -1) {
        int err2 = errno;
        outf(2, "qmd: cannot open %s: %s, nor %s: %s\n", failed, strerror(err), path,
             strerror(err2));
        return -1;
    }
    outf(2, "qmd: cannot open %s: %s, using %s\n", failed, strerror(err), path);
    return fd;
}

static void qmd_dump(const char *trigger)
{
    if (qmd_dumping || !qmd_track)
        return;
    qmd_dumping = 1;
    in_hook = 1; /* Do not track allocations made during the dump */

    char path[QMD_PATH_MAX + 32];
    int fd = open_report(path, sizeof(path));
    if (fd == -1) {
        qmd_dumping = 0;
        in_hook = 0;
        return;
    }

    pthread_mutex_lock(&qmd_lock);

    /* Collect all live records (mmap array, bypassing the tracking table), largest first */
    size_t nrec = st.live_count;
    alloc_rec_t **arr = NULL;
    if (nrec) {
        arr = mmap(NULL, nrec * sizeof(*arr), PROT_READ | PROT_WRITE,
                   MAP_SHARED | MAP_ANON | MAP_LAZY, -1, 0);
    }
    size_t m = 0;
    if (nrec == 0 || arr != MAP_FAILED) {
        for (size_t h = 0; h < QMD_NBUCKETS && m < nrec; h++)
            for (alloc_rec_t *r = qmd_buckets[h]; r && m < nrec; r = r->hnext)
                arr[m++] = r;
        if (m > 1)
            qsort(arr, m, sizeof(*arr), rec_cmp_size);
    }

    /* Header statistics */
    outf(fd, "=== qmd %s leak report: pid %d time %lu trigger %s\n", QMD_VERSION, (int)getpid(),
         (unsigned long)time(NULL), trigger);
    outf(fd, "# stats allocs=%lu frees=%lu live=%lu bytes=%lu peak=%lu overflow=%lu\n",
         st.total_allocs, st.total_frees, st.live_count, st.live_bytes, st.peak_bytes, st.overflow);

    /* Memory map (qbt-compatible format for symbolization) */
    bt_memmap_t mm;
    memset(&mm, 0, sizeof(mm));
    int have_map = bt_load_memmap(&qmd_acc, &mm) == 0;
    if (have_map) {
        for (int i = 0; i < mm.count; i++) {
            bt_mem_region_t *r = &mm.region[i];
            char bid[80];
            read_buildid(r->name ? r->name : "", bid, sizeof(bid));
            outf(fd, "# map %d %s vaddr=0x%lx reloc=0x%lx buildid=%s\n", i, r->name ? r->name : "?",
                 (unsigned long)r->vaddr, (unsigned long)r->reloc, bid);
        }
    }

    /* Each leak: qbt-compatible frame lines */
    for (size_t k = 0; k < m; k++) {
        alloc_rec_t *r = arr[k];
        outf(fd, "--- leak #%zu size=%lu tid=%u seq=%u\n", k + 1, (unsigned long)r->size, r->tid,
             r->seq);
        bt_addr_t rel[QMD_MAX_BT], off[QMD_MAX_BT];
        int idx[QMD_MAX_BT];
        char *files[QMD_MAX_BT];
        if (have_map && r->nframes > 0)
            bt_translate_addrs(&mm, r->pc, r->nframes, rel, off, idx, files);
        for (int i = 0; i < r->nframes; i++) {
            if (have_map && idx[i] >= 0 && idx[i] < mm.count && files[i]) {
                bt_addr_t fo = r->pc[i] - mm.region[idx[i]].reloc;
                const char *sl = strrchr(files[i], '/');
                outf(fd, "  #%-2d 0x%016lx %s+0x%lx (map %d)\n", i, (unsigned long)r->pc[i],
                     sl ? sl + 1 : files[i], (unsigned long)fo, idx[i]);
            } else {
                outf(fd, "  #%-2d 0x%016lx ??\n", i, (unsigned long)r->pc[i]);
            }
        }
    }

    if (have_map)
        bt_unload_memmap(&mm);
    if (arr && arr != MAP_FAILED)
        munmap(arr, nrec * sizeof(*arr));
    pthread_mutex_unlock(&qmd_lock);
    close(fd);

    outf(2, "qmd: %lu leaks, %lu bytes -> %s (%s)\n", m, m ? st.live_bytes : 0, path, trigger);

    qmd_dumping = 0;
    in_hook = 0;
}

static void qmd_atexit_dump(void)
{
    if (qmd_track)
        qmd_dump("exit");
}

static void qmd_sigusr2(int sig)
{
    (void)sig;
    qmd_dump_flag =
        1; /* Async-signal-safe: set only the flag; defer the dump until the next allocation */
}

static void check_dump_request(void)
{
    if (qmd_dump_flag && qmd_track && !qmd_dumping) {
        qmd_dump_flag = 0;
        qmd_dump("signal");
    }
}

/* ------------------------------------------------------------------ Initialization */
/* Text for the verbose banner: the report file template, or the report
 * directory followed by the fallback directory */
static const char *describe_report(void)
{
    static char text[2 * QMD_PATH_MAX + 40];
    if (qmd_dump_path[0])
        return qmd_dump_path;
    snprintf(text, sizeof(text), "%s/qmd.<pid>.txt (fallback %s)",
             qmd_report_dir[0] ? qmd_report_dir : QMD_DEF_REPORT_DIR, QMD_ALT_REPORT_DIR);
    return text;
}

static void parse_options(const char *s)
{
    char buf[512];
    snprintf(buf, sizeof(buf), "%s", s);
    for (char *tok = strtok(buf, ","); tok; tok = strtok(NULL, ",")) {
        if (!strcmp(tok, "leak_track")) {
            qmd_track = 1;
        } else if (!strncmp(tok, "backtrace", 9)) {
            char *v = strchr(tok, '=');
            qmd_bt_depth = v ? atoi(v + 1) : QMD_DEF_BT;
            if (qmd_bt_depth < 0)
                qmd_bt_depth = 0;
            if (qmd_bt_depth > QMD_MAX_BT)
                qmd_bt_depth = QMD_MAX_BT;
            qmd_track = 1;
        } else if (!strcmp(tok, "verbose")) {
            qmd_verbose = 1;
        } else if (*tok) {
            outf(2, "qmd: unknown option '%s' (ignored)\n", tok);
        }
    }
}

static void qmd_init(void)
{
    if (qmd_inited || qmd_initializing)
        return;
    qmd_initializing = 1;

    real_malloc = dlsym(RTLD_NEXT, "malloc");
    real_free = dlsym(RTLD_NEXT, "free");
    real_calloc = dlsym(RTLD_NEXT, "calloc");
    real_realloc = dlsym(RTLD_NEXT, "realloc");
    real_memalign = dlsym(RTLD_NEXT, "memalign");
    real_aligned_alloc = dlsym(RTLD_NEXT, "aligned_alloc");
    real_posix_memalign = dlsym(RTLD_NEXT, "posix_memalign");
    real_valloc = dlsym(RTLD_NEXT, "valloc");

    const char *opt = getenv("QMD_OPTIONS");
    if (opt && *opt)
        parse_options(opt);
    const char *df = getenv("QMD_DUMP_FILE");
    if (df && *df)
        snprintf(qmd_dump_path, sizeof(qmd_dump_path), "%s", df);
    const char *rd = getenv("QMD_REPORT_DIR");
    if (rd && *rd) {
        snprintf(qmd_report_dir, sizeof(qmd_report_dir), "%s", rd);
        /* "/tmp/" names the same directory as "/tmp"; keep the report path tidy */
        for (size_t n = strlen(qmd_report_dir); n > 1 && qmd_report_dir[n - 1] == '/'; n--)
            qmd_report_dir[n - 1] = 0;
    }

    if (qmd_track) {
        qmd_buckets = mmap(NULL, QMD_NBUCKETS * sizeof(*qmd_buckets), PROT_READ | PROT_WRITE,
                           MAP_SHARED | MAP_ANON | MAP_LAZY, -1, 0);
        if (qmd_buckets == MAP_FAILED) {
            outf(2, "qmd: bucket mmap failed, tracking disabled\n");
            qmd_track = 0;
        } else {
            memset(qmd_buckets, 0, QMD_NBUCKETS * sizeof(*qmd_buckets));
            memset(&qmd_acc, 0, sizeof(qmd_acc));
            struct sigaction sa;
            memset(&sa, 0, sizeof(sa));
            sa.sa_handler = qmd_sigusr2;
            sigemptyset(&sa.sa_mask);
            sigaction(SIGUSR2, &sa, NULL);
            atexit(qmd_atexit_dump);
            if (qmd_verbose)
                outf(2,
                     "qmd %s: leak_track on, backtrace=%d, "
                     "dump=%s (SIGUSR2 触发)\n",
                     QMD_VERSION, qmd_bt_depth, describe_report());
        }
    }
    qmd_initializing = 0;
    qmd_inited = 1;
}

__attribute__((constructor)) static void qmd_ctor(void)
{
    qmd_init();
}

/* -------------------------------------------------------------- Tracking helpers */
static void track_alloc(void *p, size_t sz)
{
    if (!p || !qmd_track)
        return;
    bt_addr_t pc[QMD_MAX_BT];
    int n = 0;
    if (qmd_bt_depth > 0) {
        /* Local backtrace of the current thread (libunwind), without /proc attach */
        n = unw_backtrace((void **)pc, qmd_bt_depth);
        if (n < 0)
            n = 0;
    }
    pthread_mutex_lock(&qmd_lock);
    rec_insert(p, sz, pc, n);
    pthread_mutex_unlock(&qmd_lock);
}

static void track_free(void *p)
{
    if (!p || !qmd_track)
        return;
    pthread_mutex_lock(&qmd_lock);
    rec_remove(p);
    pthread_mutex_unlock(&qmd_lock);
}

/* ------------------------------------------------------------------ Interposed functions */
void *malloc(size_t sz)
{
    if (!qmd_inited)
        qmd_init();
    if (!real_malloc)
        return boot_alloc(sz);
    if (in_hook)
        return real_malloc(sz);
    in_hook = 1;
    void *p = real_malloc(sz);
    if (qmd_track) {
        track_alloc(p, sz);
        check_dump_request();
    }
    in_hook = 0;
    return p;
}

void free(void *p)
{
    if (is_boot_ptr(p))
        return;
    if (!qmd_inited)
        qmd_init();
    if (!real_free)
        return;
    if (in_hook) {
        real_free(p);
        return;
    }
    in_hook = 1;
    real_free(p);
    if (qmd_track)
        track_free(p);
    in_hook = 0;
}

void *calloc(size_t n, size_t m)
{
    if (!qmd_inited)
        qmd_init();
    if (!real_calloc || qmd_initializing) {
        void *p = boot_alloc(n * m);
        if (p)
            memset(p, 0, n * m);
        return p;
    }
    if (in_hook)
        return real_calloc(n, m);
    in_hook = 1;
    void *p = real_calloc(n, m);
    if (qmd_track) {
        track_alloc(p, n * m);
        check_dump_request();
    }
    in_hook = 0;
    return p;
}

void *realloc(void *old, size_t sz)
{
    if (!qmd_inited)
        qmd_init();
    if (!real_realloc)
        return boot_alloc(sz);
    if (in_hook)
        return real_realloc(old, sz);
    in_hook = 1;
    void *p = real_realloc(old, sz);
    if (qmd_track) {
        if (old)
            track_free(old);
        if (p)
            track_alloc(p, sz);
        check_dump_request();
    }
    in_hook = 0;
    return p;
}

void *memalign(size_t align, size_t sz)
{
    if (!qmd_inited)
        qmd_init();
    if (!real_memalign)
        return boot_alloc(sz);
    if (in_hook)
        return real_memalign(align, sz);
    in_hook = 1;
    void *p = real_memalign(align, sz);
    if (qmd_track) {
        track_alloc(p, sz);
        check_dump_request();
    }
    in_hook = 0;
    return p;
}

void *aligned_alloc(size_t align, size_t sz)
{
    return memalign(align, sz); /* The two functions are equivalent in libc */
}

int posix_memalign(void **memptr, size_t align, size_t sz)
{
    if (!qmd_inited)
        qmd_init();
    if (!real_posix_memalign)
        return EINVAL;
    if (in_hook)
        return real_posix_memalign(memptr, align, sz);
    in_hook = 1;
    int r = real_posix_memalign(memptr, align, sz);
    if (qmd_track) {
        if (r == 0)
            track_alloc(*memptr, sz);
        check_dump_request();
    }
    in_hook = 0;
    return r;
}

void *valloc(size_t sz)
{
    if (!qmd_inited)
        qmd_init();
    if (!real_valloc)
        return boot_alloc(sz);
    if (in_hook)
        return real_valloc(sz);
    in_hook = 1;
    void *p = real_valloc(sz);
    if (qmd_track) {
        track_alloc(p, sz);
        check_dump_request();
    }
    in_hook = 0;
    return p;
}
