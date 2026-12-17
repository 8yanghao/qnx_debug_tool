/* SPDX-License-Identifier: Apache-2.0 */
#include "adb.h"
#include <stdio.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netdb.h>
#include <poll.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define CAP         65536u
#define VERSION     0x01000001u
#define OLD_VERSION 0x01000000u
#define CNXN        0x4e584e43u
#define AUTH        0x48545541u
#define STLS        0x534c5453u
#define OPEN        0x4e45504fu
#define OKAY        0x59414b4fu
#define WRTE        0x45545257u
#define CLSE        0x45534c43u

static int fail(char *e, size_t n, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    if (n)
        vsnprintf(e, n, fmt, ap);
    va_end(ap);
    return -1;
}
static uint32_t le32(const unsigned char *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static void put32(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16);
    p[3] = (unsigned char)(v >> 24);
}
static uint32_t checksum(const unsigned char *p, size_t n)
{
    uint32_t sum = 0;
    while (n--)
        sum += *p++;
    return sum;
}
static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
static int timeout_ms(void)
{
    const char *s = getenv("QADB_TIMEOUT_MS");
    char *end;
    long v;
    if (!s || !*s)
        return 5000;
    errno = 0;
    v = strtol(s, &end, 10);
    return !errno && !*end && v > 0 && v <= INT_MAX ? (int)v : 5000;
}
static int wait_fd(int fd, short events, int64_t deadline)
{
    struct pollfd p = {fd, events, 0};
    for (;;) {
        int64_t left = deadline - now_ms();
        int rc;
        if (left <= 0) {
            errno = ETIMEDOUT;
            return -1;
        }
        rc = poll(&p, 1, left > INT_MAX ? INT_MAX : (int)left);
        if (rc > 0)
            return 0;
        if (rc == 0) {
            errno = ETIMEDOUT;
            return -1;
        }
        if (errno != EINTR)
            return -1;
    }
}
static int transfer(int fd, unsigned char *p, size_t n, int writing, int64_t deadline)
{
    while (n) {
        ssize_t rc = writing ? write(fd, p, n) : read(fd, p, n);
        if (rc > 0) {
            p += rc;
            n -= (size_t)rc;
        } else if (rc == 0) {
            errno = ECONNRESET;
            return -1;
        } else if (errno == EINTR)
            continue;
        else if (errno != EAGAIN && errno != EWOULDBLOCK)
            return -1;
        else if (wait_fd(fd, writing ? POLLOUT : POLLIN, deadline) < 0)
            return -1;
    }
    return 0;
}
static void header(unsigned char *h, uint32_t cmd, uint32_t a, uint32_t b,
                   const unsigned char *data, size_t n, uint32_t version)
{
    put32(h, cmd);
    put32(h + 4, a);
    put32(h + 8, b);
    put32(h + 12, (uint32_t)n);
    put32(h + 16, version < VERSION ? checksum(data, n) : 0);
    put32(h + 20, cmd ^ 0xffffffffu);
}
void qadb_close(struct qadb_remote *r)
{
    if (r->fd >= 0)
        close(r->fd);
    r->fd = -1;
}
/* Endpoint syntax is deliberately unambiguous: IPv6 must be bracketed. */
static int endpoint_parts(const char *s, char *host, size_t cap, char *port)
{
    const char *start = s, *end, *p = "5555";
    size_t len;
    unsigned long value = 0;
    if (!s || !*s)
        return -1;
    if (*s == '[') {
        start = s + 1;
        end = strchr(start, ']');
        if (!end || (end[1] && end[1] != ':'))
            return -1;
        if (end[1])
            p = end + 2;
    } else {
        end = strchr(s, ':');
        if (end) {
            p = end + 1;
            if (strchr(p, ':'))
                return -1;
        } else
            end = s + strlen(s);
    }
    len = (size_t)(end - start);
    if (!len || len >= cap || !*p)
        return -1;
    memcpy(host, start, len);
    host[len] = 0;
    for (s = p; *s; ++s) {
        if (*s < '0' || *s > '9')
            return -1;
        value = value * 10 + (unsigned)(*s - '0');
        if (value > 65535)
            return -1;
    }
    if (!value)
        return -1;
    snprintf(port, 6, "%lu", value);
    return 0;
}
static int has_feature(char *banner, const char *feature)
{
    char *p = strstr(banner, "::"), *prop;
    size_t n = strlen(feature);
    if (!p)
        return 0;
    p += 2;
    while (*p) {
        char *end = strchr(p, ';');
        if (end)
            *end = 0;
        if (strncmp(p, "features=", 9) == 0) {
            prop = p + 9;
            while (*prop) {
                char *comma = strchr(prop, ',');
                size_t len = comma ? (size_t)(comma - prop) : strlen(prop);
                if (len == n && memcmp(prop, feature, n) == 0)
                    return 1;
                if (!comma)
                    break;
                prop = comma + 1;
            }
        }
        if (!end)
            break;
        p = end + 1;
    }
    return 0;
}
static int connect_until(struct qadb_remote *r, const char *endpoint, char *e, size_t n,
                         int64_t deadline)
{
    char host[1024], port[6];
    struct addrinfo hints, *list = NULL, *ai;
    unsigned char h[24], *body = NULL;
    static const unsigned char banner[] = "host::features=shell_v2;";
    uint32_t cmd, version, size;
    int rc, flags = 0, saved = ECONNREFUSED;
    memset(r, 0, sizeof(*r));
    r->fd = -1;
    if (endpoint_parts(endpoint, host, sizeof(host), port) < 0)
        return fail(e, n, "invalid endpoint (use host[:port] or [IPv6]:port)");
    memset(&hints, 0, sizeof(hints));
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_family = AF_UNSPEC;
    hints.ai_flags = AI_NUMERICSERV;
    rc = getaddrinfo(host, port, &hints, &list);
    if (rc)
        return fail(e, n, "resolve: %s", gai_strerror(rc));
    for (ai = list; ai; ai = ai->ai_next) {
        int err = 0;
        socklen_t len = sizeof(err);
        r->fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (r->fd < 0) {
            saved = errno;
            continue;
        }
        flags = fcntl(r->fd, F_GETFL, 0);
        if (flags < 0 || fcntl(r->fd, F_SETFL, flags | O_NONBLOCK) < 0)
            goto next;
        rc = connect(r->fd, ai->ai_addr, ai->ai_addrlen);
        if (rc < 0 && errno != EINPROGRESS)
            goto next;
        if (rc < 0 && (wait_fd(r->fd, POLLOUT, deadline) < 0 ||
                       getsockopt(r->fd, SOL_SOCKET, SO_ERROR, &err, &len) < 0))
            goto next;
        if (err) {
            errno = err;
            goto next;
        }
        break;
    next:
        saved = errno;
        qadb_close(r);
        if (now_ms() >= deadline)
            break;
    }
    freeaddrinfo(list);
    if (r->fd < 0)
        return fail(e, n, "connect: %s", strerror(saved));
    header(h, CNXN, VERSION, CAP, banner, sizeof(banner), OLD_VERSION);
    if (transfer(r->fd, h, sizeof(h), 1, deadline) < 0 ||
        transfer(r->fd, (unsigned char *)banner, sizeof(banner), 1, deadline) < 0 ||
        transfer(r->fd, h, sizeof(h), 0, deadline) < 0)
        goto io_error;
    cmd = le32(h);
    version = le32(h + 4);
    size = le32(h + 12);
    if (le32(h + 20) != (cmd ^ 0xffffffffu) || size > CAP) {
        fail(e, n, "invalid ADB handshake header/magic/size");
        goto bad;
    }
    if (cmd == AUTH || cmd == STLS) {
        fail(e, n, cmd == AUTH ? "AUTH authentication is unsupported" : "STLS TLS is unsupported");
        goto bad;
    }
    if (cmd != CNXN || (version != VERSION && version != OLD_VERSION) || !le32(h + 8)) {
        fail(e, n, "invalid CNXN version or max_payload");
        goto bad;
    }
    body = malloc((size_t)size + 1);
    if (!body) {
        fail(e, n, "out of memory");
        goto bad;
    }
    if (transfer(r->fd, body, size, 0, deadline) < 0)
        goto io_error;
    if (version < VERSION && le32(h + 16) != checksum(body, size)) {
        fail(e, n, "invalid ADB checksum");
        goto bad;
    }
    /* Android banners may omit their terminating NUL. Embedded NULs are invalid. */
    if (size && memchr(body, 0, size - 1)) {
        fail(e, n, "invalid CNXN banner");
        goto bad;
    }
    body[size] = 0;
    r->version = version;
    r->max_payload = le32(h + 8) < CAP ? le32(h + 8) : CAP;
    r->shell_v2 = has_feature((char *)body, "shell_v2");
    free(body);
    body = NULL;
    if (fcntl(r->fd, F_SETFL, flags) < 0)
        goto io_error;
    return 0;
io_error:
    fail(e, n, "ADB handshake I/O: %s", strerror(errno));
bad:
    free(body);
    qadb_close(r);
    return -1;
}
int qadb_connect(struct qadb_remote *r, const char *endpoint, char *e, size_t n)
{
    return connect_until(r, endpoint, e, n, now_ms() + timeout_ms());
}

enum { ROOT_ALREADY, ROOT_RESTART, ROOT_REJECTED };

static int root_reply_kind(const char *response, size_t size)
{
    static const char already[] = "adbd is already running as root";
    static const char restart[] = "restarting adbd as root";
    while (size && (response[size - 1] == '\n' || response[size - 1] == '\r'))
        --size;
    if (size == sizeof(already) - 1 && !memcmp(response, already, size))
        return ROOT_ALREADY;
    if (size == sizeof(restart) - 1 && !memcmp(response, restart, size))
        return ROOT_RESTART;
    return ROOT_REJECTED;
}

/* root: is a plain ADB byte stream, not a shell-v2 stream with an exit frame. */
static int root_request(struct qadb_remote *r, char *response, size_t capacity, char *e, size_t n)
{
    static const unsigned char service[] = "root:";
    unsigned char h[24], *body = NULL;
    uint32_t local = 1, remote = 0;
    size_t used = 0;
    int flags = -1, result = -1, opened = 0;
    int64_t deadline = now_ms() + timeout_ms();
    if (r->fd < 0 || r->max_payload < sizeof(service) || r->max_payload > CAP)
        return fail(e, n, "invalid transport for root service");
    body = malloc(CAP);
    if (!body)
        return fail(e, n, "out of memory");
    flags = fcntl(r->fd, F_GETFL, 0);
    if (flags < 0 || fcntl(r->fd, F_SETFL, flags | O_NONBLOCK) < 0)
        goto io_error;
    header(h, OPEN, local, 0, service, sizeof(service), r->version);
    if (transfer(r->fd, h, sizeof(h), 1, deadline) < 0 ||
        transfer(r->fd, (unsigned char *)service, sizeof(service), 1, deadline) < 0)
        goto io_error;
    for (;;) {
        uint32_t cmd, a, b, length;
        if (now_ms() >= deadline) {
            errno = ETIMEDOUT;
            goto io_error;
        }
        if (transfer(r->fd, h, sizeof(h), 0, deadline) < 0) {
            /* Some adbd versions exit before their final CLSE reaches the host. */
            if (errno == ECONNRESET && root_reply_kind(response, used) == ROOT_RESTART) {
                result = ROOT_RESTART;
                goto done;
            }
            goto io_error;
        }
        cmd = le32(h);
        a = le32(h + 4);
        b = le32(h + 8);
        length = le32(h + 12);
        if (le32(h + 20) != (cmd ^ 0xffffffffu) || length > CAP) {
            fail(e, n, "invalid root service packet magic/size");
            goto done;
        }
        if (b != local || (remote && a != remote && !(cmd == CLSE && !a))) {
            fail(e, n, "invalid root service stream IDs");
            goto done;
        }
        if (transfer(r->fd, body, length, 0, deadline) < 0)
            goto io_error;
        if (r->version < VERSION && le32(h + 16) != checksum(body, length)) {
            fail(e, n, "invalid root service checksum");
            goto done;
        }
        if (cmd == OKAY) {
            if (opened || !a || length) {
                fail(e, n, "unexpected root service OKAY");
                goto done;
            }
            remote = a;
            opened = 1;
        } else if (cmd == WRTE) {
            if (!opened || !a || length >= capacity - used || memchr(body, 0, length)) {
                fail(e, n, "invalid or oversized root service response");
                goto done;
            }
            memcpy(response + used, body, length);
            used += length;
            response[used] = 0;
            header(h, OKAY, local, remote, NULL, 0, r->version);
            if (transfer(r->fd, h, sizeof(h), 1, deadline) < 0)
                goto closed;
        } else if (cmd == CLSE) {
            if (!opened || length || !used) {
                fail(e, n, "root service unavailable or closed without a response");
                goto done;
            }
            header(h, CLSE, local, remote, NULL, 0, r->version);
            if (transfer(r->fd, h, sizeof(h), 1, deadline) < 0)
                goto closed;
            result = root_reply_kind(response, used);
            /* Do not reconnect to the old daemon while it is still exiting. */
            while (result == ROOT_RESTART) {
                ssize_t got;
                if (now_ms() >= deadline) {
                    errno = ETIMEDOUT;
                    goto io_error;
                }
                got = read(r->fd, body, CAP);
                if (!got || (got < 0 && errno == ECONNRESET))
                    break;
                if (got < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
                    goto io_error;
                if (got < 0 && errno != EINTR && wait_fd(r->fd, POLLIN, deadline) < 0)
                    goto io_error;
            }
            goto done;
        } else {
            fail(e, n, "unexpected root service command");
            goto done;
        }
    }
closed:
    if ((errno == ECONNRESET || errno == EPIPE) &&
        root_reply_kind(response, used) == ROOT_RESTART) {
        result = ROOT_RESTART;
        goto done;
    }
io_error:
    fail(e, n, "root service I/O: %s", strerror(errno));
    result = -1;
done:
    if (flags >= 0 && fcntl(r->fd, F_SETFL, flags) < 0) {
        fail(e, n, "restore transport flags: %s", strerror(errno));
        result = -1;
    }
    free(body);
    return result;
}

int qadb_root(struct qadb_remote *r, const char *endpoint, char *response, size_t capacity, char *e,
              size_t n)
{
    char last_error[256] = "timeout";
    int result;
    int64_t deadline;
    if (!response || capacity < 2 || !endpoint || !*endpoint)
        return fail(e, n, "invalid root request arguments");
    response[0] = 0;
    result = root_request(r, response, capacity, e, n);
    if (result == ROOT_ALREADY)
        return 0;
    if (result == ROOT_REJECTED)
        return fail(e, n, "Android rejected root or returned an unexpected response");
    qadb_close(r);
    if (result < 0)
        return -1;

    /* Retry the original endpoint with one shared budget across all attempts. */
    deadline = now_ms() + timeout_ms();
    while (now_ms() < deadline) {
        int64_t left;
        if (connect_until(r, endpoint, last_error, sizeof(last_error), deadline) == 0)
            return 0;
        left = deadline - now_ms();
        if (left <= 0)
            break;
        (void)poll(NULL, 0, left < 100 ? (int)left : 100);
    }
    qadb_close(r);
    return fail(e, n, "adbd accepted root but reconnect to %s failed: %s; run adb connect again",
                endpoint, last_error);
}

/* Fixed-capacity byte queues keep memory independent of command output size. */
#define QUEUE_CAP   (2u * CAP + 128u)
#define FRAME_LIMIT (16u * 1024u * 1024u)
struct bytes {
    unsigned char data[QUEUE_CAP];
    size_t off, len;
};
static void append(struct bytes *q, const void *data, size_t len)
{
    if (q->off + q->len + len > sizeof(q->data)) {
        memmove(q->data, q->data + q->off, q->len);
        q->off = 0;
    }
    memcpy(q->data + q->off + q->len, data, len);
    q->len += len;
}
static void consume(struct bytes *q, size_t len)
{
    q->off += len;
    q->len -= len;
    if (!q->len)
        q->off = 0;
}
static void enqueue(struct bytes *q, uint32_t cmd, uint32_t a, uint32_t b,
                    const unsigned char *data, size_t len, uint32_t version)
{
    unsigned char h[24];
    header(h, cmd, a, b, data, len, version);
    append(q, h, sizeof(h));
    if (len)
        append(q, data, len);
}
struct frames {
    unsigned char h[5];
    size_t used;
    uint32_t left;
    int ended;
};
/* Validate headers before forwarding them; payloads are streamed, not allocated. */
static int frames_feed(struct frames *f, struct bytes *q, const unsigned char *p, size_t len,
                       int input)
{
    while (len) {
        if (!f->left) {
            unsigned id;
            uint32_t size;
            if (!input && f->ended)
                return -1;
            while (len && f->used < 5) {
                f->h[f->used++] = *p++;
                --len;
            }
            if (f->used < 5)
                break;
            id = f->h[0];
            size = le32(f->h + 1);
            if (size > FRAME_LIMIT)
                return -1;
            if (input) {
                if ((id != 0 && id != 4 && id != 5) || (id == 4 && size) || (id == 0 && f->ended) ||
                    (id == 4 && f->ended) || (id == 5 && (!size || size > 128)))
                    return -1;
                if (id == 4)
                    f->ended = 1;
            } else {
                if ((id != 1 && id != 2 && id != 3) || (id == 3 && size != 1))
                    return -1;
                if (id == 3)
                    f->ended = 1;
            }
            append(q, f->h, 5);
            f->used = 0;
            f->left = size;
        }
        if (f->left) {
            size_t take = len < f->left ? len : f->left;
            append(q, p, take);
            p += take;
            len -= take;
            f->left -= (uint32_t)take;
        }
    }
    return 0;
}
struct shell_state {
    struct bytes tx, input, output;
    struct frames in_frames, out_frames;
    unsigned char rx[24 + CAP];
    size_t have, need;
};
/* Return -1 on error, 0 on would-block, otherwise report progress. */
static int flush_queue(int fd, struct bytes *q)
{
    ssize_t rc;
    if (!q->len)
        return 0;
    rc = write(fd, q->data + q->off, q->len);
    if (rc > 0) {
        consume(q, (size_t)rc);
        return 1;
    }
    if (rc < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
        return 0;
    return -1;
}
int qadb_shell(struct qadb_remote *r, int fd, const char *command, int pty, char *e, size_t n)
{
    struct shell_state *s = NULL;
    const char *prefix = pty ? "shell,v2,TERM=xterm,pty:" : "shell,v2,raw:";
    char *service = NULL;
    size_t service_len, command_len;
    uint32_t local = 1, remote = 0;
    int net_flags = -1, local_flags = -1, rc = -1, opened = 0, closed = 0, waiting = 0;
    int timeout = timeout_ms();
    int64_t progress = now_ms(), ack_deadline = progress + timeout;
    if (!r->shell_v2)
        return fail(e, n, "peer does not support shell_v2");
    if (r->fd < 0 || !r->max_payload || r->max_payload > CAP)
        return fail(e, n, "invalid transport");
    if (!command)
        command = "";
    command_len = strlen(command);
    if (command_len >= r->max_payload || strlen(prefix) + 1 > r->max_payload - command_len)
        return fail(e, n, "shell service exceeds max_payload");
    service_len = strlen(prefix) + command_len + 1;
    service = malloc(service_len);
    s = calloc(1, sizeof(*s));
    if (!service || !s) {
        fail(e, n, "out of memory");
        goto done;
    }
    snprintf(service, service_len, "%s%s", prefix, command);
    net_flags = fcntl(r->fd, F_GETFL, 0);
    local_flags = fcntl(fd, F_GETFL, 0);
    if (net_flags < 0 || local_flags < 0 || fcntl(r->fd, F_SETFL, net_flags | O_NONBLOCK) < 0 ||
        fcntl(fd, F_SETFL, local_flags | O_NONBLOCK) < 0)
        goto io_error;
    enqueue(&s->tx, OPEN, local, 0, (unsigned char *)service, service_len, r->version);
    s->need = 24;
    for (;;) {
        struct pollfd polls[2];
        int did = 0, poll_timeout = -1, active;
        int64_t now;
        /* Build at most one unacknowledged outbound WRTE. Leave room for ACK/CLSE. */
        if (opened && !closed && !waiting && s->input.len &&
            QUEUE_CAP - s->tx.len >= (size_t)r->max_payload + 72) {
            size_t len = s->input.len < r->max_payload ? s->input.len : r->max_payload;
            enqueue(&s->tx, WRTE, local, remote, s->input.data + s->input.off, len, r->version);
            consume(&s->input, len);
            waiting = 1;
            ack_deadline = now_ms() + timeout;
        }
        /* A complete received WRTE can wait here for local-output backpressure. */
        if (!closed && s->have == s->need) {
            unsigned char *h = s->rx, *body = h + 24;
            uint32_t cmd = le32(h), a = le32(h + 4), b = le32(h + 8), len = le32(h + 12);
            if (r->version < VERSION && le32(h + 16) != checksum(body, len)) {
                fail(e, n, "invalid ADB checksum");
                goto done;
            }
            if (b != local || (remote && a != remote && !(cmd == CLSE && !a))) {
                fail(e, n, "invalid ADB stream IDs");
                goto done;
            }
            if (cmd == OKAY) {
                if (!a || len || (opened && !waiting)) {
                    fail(e, n, "unexpected OKAY");
                    goto done;
                }
                remote = a;
                opened = 1;
                waiting = 0;
            } else if (cmd == WRTE) {
                if (!opened || !a) {
                    fail(e, n, "WRTE before OPEN/OKAY");
                    goto done;
                }
                if (QUEUE_CAP - s->output.len < (size_t)len + 5 || QUEUE_CAP - s->tx.len < 24)
                    goto pending;
                if (frames_feed(&s->out_frames, &s->output, body, len, 0) < 0) {
                    fail(e, n, "invalid remote shell-v2 frame");
                    goto done;
                }
                enqueue(&s->tx, OKAY, local, remote, NULL, 0, r->version);
            } else if (cmd == CLSE) {
                if (len || !opened || !s->out_frames.ended || s->out_frames.used ||
                    s->out_frames.left) {
                    fail(e, n, "shell closed without complete exit status (or OPEN rejected)");
                    goto done;
                }
                if (QUEUE_CAP - s->tx.len < 24)
                    goto pending;
                /* Real adbd closes its socket pair; reply CLSE despite the old protocol doc. */
                enqueue(&s->tx, CLSE, local, remote, NULL, 0, r->version);
                closed = 1;
                waiting = 0;
            } else {
                fail(e, n, "unexpected ADB command");
                goto done;
            }
            s->have = 0;
            s->need = 24;
            did = 1;
        }
    pending:
        if (closed && !s->tx.len && !s->output.len) {
            rc = 0;
            goto done;
        }
        now = now_ms();
        if ((!opened || waiting) && now >= ack_deadline) {
            fail(e, n, "ADB OPEN/WRTE acknowledgement timeout");
            goto done;
        }
        active = s->tx.len || s->output.len || s->have || s->in_frames.used || s->in_frames.left ||
                 s->out_frames.used || s->out_frames.left || s->out_frames.ended || closed;
        if (active) {
            int64_t left = progress + timeout - now;
            if (left <= 0) {
                fail(e, n, "shell partial I/O timeout");
                goto done;
            }
            poll_timeout = left > INT_MAX ? INT_MAX : (int)left;
        }
        if (!opened || waiting) {
            int64_t left = ack_deadline - now;
            if (poll_timeout < 0 || left < poll_timeout)
                poll_timeout = (int)left;
        }
        polls[0].fd = r->fd;
        polls[0].events = 0;
        polls[0].revents = 0;
        if (!closed && s->have < s->need)
            polls[0].events |= POLLIN;
        if (s->tx.len)
            polls[0].events |= POLLOUT;
        polls[1].fd = fd;
        polls[1].events = 0;
        polls[1].revents = 0;
        /* EXIT acknowledges the CLI's half-close; no further stdin is useful. */
        if (!closed && !s->out_frames.ended && QUEUE_CAP - s->input.len >= 4101)
            polls[1].events |= POLLIN;
        if (s->output.len)
            polls[1].events |= POLLOUT;
        /* Re-enter immediately after processing a packet, before an idle poll. */
        if (did) {
            progress = now;
            continue;
        }
        rc = poll(polls, 2, poll_timeout);
        if (rc < 0) {
            if (errno == EINTR)
                continue;
            goto io_error;
        }
        rc = -1;
        if (polls[1].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            fail(e, n, "local client disconnected");
            goto done;
        }
        if (polls[0].revents & POLLNVAL)
            goto io_error;
        if (polls[0].revents & POLLOUT) {
            int wrote = flush_queue(r->fd, &s->tx);
            if (wrote < 0)
                goto io_error;
            did |= wrote;
        }
        if (polls[1].revents & POLLOUT) {
            int wrote = flush_queue(fd, &s->output);
            if (wrote < 0)
                goto io_error;
            did |= wrote;
        }
        if (polls[1].revents & POLLIN) {
            unsigned char buf[4096];
            ssize_t got = read(fd, buf, sizeof(buf));
            if (got == 0) {
                fail(e, n, "local client disconnected");
                goto done;
            }
            if (got < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
                goto io_error;
            if (got > 0) {
                if (frames_feed(&s->in_frames, &s->input, buf, (size_t)got, 1) < 0) {
                    fail(e, n, "invalid local shell-v2 frame");
                    goto done;
                }
                did = 1;
            }
        }
        if (!closed && s->have < s->need && (polls[0].revents & (POLLIN | POLLHUP | POLLERR))) {
            ssize_t got = read(r->fd, s->rx + s->have, s->need - s->have);
            if (got == 0) {
                fail(e, n, "ADB transport disconnected");
                goto done;
            }
            if (got < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
                goto io_error;
            if (got > 0) {
                s->have += (size_t)got;
                did = 1;
                if (s->have == 24 && s->need == 24) {
                    uint32_t cmd = le32(s->rx), len = le32(s->rx + 12);
                    if (le32(s->rx + 20) != (cmd ^ 0xffffffffu) || len > CAP) {
                        fail(e, n, "invalid ADB packet magic/size");
                        goto done;
                    }
                    s->need += len;
                }
            }
        }
        if (did)
            progress = now_ms();
    }
io_error:
    fail(e, n, "shell I/O: %s", strerror(errno));
done:
    if (net_flags >= 0 && fcntl(r->fd, F_SETFL, net_flags) < 0) {
        fail(e, n, "restore transport flags: %s", strerror(errno));
        rc = -1;
    }
    if (local_flags >= 0 && fcntl(fd, F_SETFL, local_flags) < 0) {
        fail(e, n, "restore local flags: %s", strerror(errno));
        rc = -1;
    }
    free(service);
    free(s);
    return rc;
}
