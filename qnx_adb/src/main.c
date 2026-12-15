/* SPDX-License-Identifier: Apache-2.0
 * Minimal QNX ADB front end. Private IPC, NOT the Android host-server protocol.
 */
#include "adb.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define REQUEST_MAX 8192u
#define FRAME_MAX   (16u * 1024u * 1024u)
enum { OP_CONNECT = 1, OP_DISCONNECT, OP_SHELL, OP_DEVICES, OP_KILL };
static char socket_path[sizeof(((struct sockaddr_un *)0)->sun_path)];
static char lock_path[512];
static volatile sig_atomic_t stopping;

static uint32_t get32(const unsigned char *p)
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
static int full_io(int fd, void *data, size_t size, int writing)
{
    unsigned char *p = data;
    while (size) {
        ssize_t n = writing ? write(fd, p, size) : read(fd, p, size);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        p += n;
        size -= (size_t)n;
    }
    return 0;
}
static int frame(int fd, unsigned char id, const void *data, size_t size)
{
    unsigned char h[5];
    if (size > FRAME_MAX)
        return -1;
    h[0] = id;
    put32(h + 1, (uint32_t)size);
    if (full_io(fd, h, sizeof(h), 1))
        return -1;
    return full_io(fd, (void *)data, size, 1);
}
static void reply(int fd, const char *text, int code)
{
    unsigned char status = (unsigned char)code;
    (void)frame(fd, code ? 6 : 1, text, strlen(text));
    (void)frame(fd, 3, &status, 1);
}
static void timeout_fd(int fd, int seconds)
{
    struct timeval t = {seconds, 0};
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof(t));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &t, sizeof(t));
}
static void delay_ms(int ms)
{
    struct timespec t = {ms / 1000, (ms % 1000) * 1000000L};
    while (nanosleep(&t, &t) && errno == EINTR) {
    }
}
static int paths(void)
{
    char fallback[64];
    const char *directory = getenv("QADB_RUNTIME_DIR");
    struct stat st;
    if (!directory || !*directory) {
        snprintf(fallback, sizeof(fallback), "/tmp/qadb-%lu", (unsigned long)getuid());
        directory = fallback;
    }
    if (directory[0] != '/') {
        fprintf(stderr, "adb: QADB_RUNTIME_DIR must be an absolute path\n");
        return -1;
    }
    if (mkdir(directory, 0700) && errno != EEXIST) {
        perror("adb: runtime directory");
        return -1;
    }
    if (lstat(directory, &st) || !S_ISDIR(st.st_mode) || st.st_uid != getuid() ||
        (st.st_mode & 077)) {
        fprintf(stderr,
                "adb: runtime directory must be owned by this user, mode 0700, not a symlink\n");
        return -1;
    }
    if (snprintf(socket_path, sizeof(socket_path), "%s/server.sock", directory) >=
            (int)sizeof(socket_path) ||
        snprintf(lock_path, sizeof(lock_path), "%s/server.lock", directory) >=
            (int)sizeof(lock_path)) {
        fprintf(stderr, "adb: runtime directory path is too long\n");
        return -1;
    }
    return 0;
}
static void address(struct sockaddr_un *a)
{
    memset(a, 0, sizeof(*a));
    a->sun_family = AF_UNIX;
#ifdef __QNXNTO__
    a->sun_len = sizeof(*a);
#endif
    memcpy(a->sun_path, socket_path, strlen(socket_path) + 1);
}
static int local_connect(void)
{
    struct sockaddr_un a;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    address(&a);
    timeout_fd(fd, 10);
    if (connect(fd, (struct sockaddr *)&a, sizeof(a))) {
        close(fd);
        return -1;
    }
    return fd;
}
static void on_stop(int sig)
{
    (void)sig;
    stopping = 1;
}
static pid_t shell_pid;
static int shell_peer_fd = -1;
static int reap_shell(struct qadb_remote *remote, int brief_wait)
{
    int status;
    for (int i = 0; shell_pid && i <= (brief_wait ? 5 : 0); ++i) {
        pid_t done = waitpid(shell_pid, &status, WNOHANG);
        if (done == shell_pid || (done < 0 && errno != EINTR)) {
            shell_pid = 0;
            if (done < 0 || !WIFEXITED(status) || WEXITSTATUS(status)) {
                qadb_close(remote);
                if (shell_peer_fd >= 0)
                    close(shell_peer_fd);
                shell_peer_fd = -1;
            }
            break;
        }
        if (brief_wait)
            delay_ms(10);
    }
    /*
     * Keep a successful session's socket open until the CLI consumes EXIT and
     * half-closes its input. Otherwise normal completion and cancellation are
     * indistinguishable to a CLI paused on a full stdout pipe.
     */
    if (!shell_pid && shell_peer_fd >= 0) {
        struct pollfd p = {shell_peer_fd, POLLIN, 0};
        unsigned char discarded[4096];
        for (int i = 0; i < 8 && poll(&p, 1, 0) > 0; ++i) {
            ssize_t got = read(shell_peer_fd, discarded, sizeof(discarded));
            if (got <= 0) {
                if (got < 0 && errno == EINTR)
                    continue;
                close(shell_peer_fd);
                shell_peer_fd = -1;
                break;
            }
        }
    }
    return shell_pid != 0 || shell_peer_fd >= 0;
}
static void refresh_remote(struct qadb_remote *remote)
{
    struct pollfd p = {remote->fd, POLLIN, 0};
    /* No ADB traffic is valid without an active stream after the handshake. */
    if (!shell_pid && remote->fd >= 0 && poll(&p, 1, 0) > 0 &&
        (p.revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)))
        qadb_close(remote);
}
static void stop_shell(struct qadb_remote *remote)
{
    if (shell_pid) {
        /* The worker owns an ADB stream; cancellation invalidates its transport. */
        kill(shell_pid, SIGKILL);
        while (waitpid(shell_pid, NULL, 0) < 0 && errno == EINTR) {
        }
        shell_pid = 0;
    }
    if (shell_peer_fd >= 0)
        close(shell_peer_fd);
    shell_peer_fd = -1;
    qadb_close(remote);
}

static int server(void)
{
    struct qadb_remote remote = {.fd = -1};
    char endpoint[REQUEST_MAX + 1] = "";
    struct sockaddr_un a;
    struct flock lock;
    int listen_fd, lock_fd;
    struct sigaction sa;
    umask(077);
    lock_fd = open(lock_path, O_RDWR | O_CREAT, 0600);
    if (lock_fd < 0)
        return 1;
    memset(&lock, 0, sizeof(lock));
    lock.l_type = F_WRLCK;
    lock.l_whence = SEEK_SET;
    if (fcntl(lock_fd, F_SETLK, &lock)) {
        close(lock_fd);
        return 1;
    }
    listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        close(lock_fd);
        return 1;
    }
    address(&a);
    (void)unlink(socket_path);
    if (bind(listen_fd, (struct sockaddr *)&a, sizeof(a)) || listen(listen_fd, 8)) {
        close(listen_fd);
        close(lock_fd);
        return 1;
    }
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_stop;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    while (!stopping) {
        struct pollfd p = {listen_fd, POLLIN, 0};
        unsigned char h[16];
        char request[REQUEST_MAX + 1], error[512], text[REQUEST_MAX + 64];
        uint32_t op, flags, size;
        int fd, rc;
        (void)reap_shell(&remote, 0);
        refresh_remote(&remote);
        rc = poll(&p, 1, 100);
        if (rc < 0 && errno == EINTR)
            continue;
        if (rc < 0)
            break;
        if (!rc)
            continue;
        fd = accept(listen_fd, NULL, NULL);
        if (fd < 0)
            continue;
        timeout_fd(fd, 5);
        if (full_io(fd, h, sizeof(h), 0) || memcmp(h, "QADB", 4)) {
            close(fd);
            continue;
        }
        op = get32(h + 4);
        flags = get32(h + 8);
        size = get32(h + 12);
        if (size > REQUEST_MAX || flags > 1 || full_io(fd, request, size, 0) ||
            memchr(request, 0, size)) {
            reply(fd, "invalid request\n", 1);
            close(fd);
            continue;
        }
        request[size] = 0;
        (void)reap_shell(&remote, 0);
        refresh_remote(&remote);
        if ((op == OP_CONNECT || op == OP_SHELL) && reap_shell(&remote, 1)) {
            reply(fd, "adb: another shell is active\n", 1);
            close(fd);
            continue;
        }
        switch (op) {
            case OP_CONNECT:
                if (!size) {
                    reply(fd, "missing endpoint\n", 1);
                    break;
                }
                if (remote.fd >= 0 && !strcmp(endpoint, request)) {
                    snprintf(text, sizeof(text), "already connected to %s\n", endpoint);
                    reply(fd, text, 0);
                    break;
                }
                qadb_close(&remote);
                endpoint[0] = 0;
                if (qadb_connect(&remote, request, error, sizeof(error))) {
                    reply(fd, error, 1);
                    break;
                }
                memcpy(endpoint, request, size + 1);
                snprintf(text, sizeof(text), "connected to %s\n", endpoint);
                reply(fd, text, 0);
                break;
            case OP_DISCONNECT:
                if (size && strcmp(endpoint, request)) {
                    reply(fd, "endpoint is not connected\n", 1);
                    break;
                }
                stop_shell(&remote);
                endpoint[0] = 0;
                reply(fd, "disconnected\n", 0);
                break;
            case OP_SHELL:
                if (remote.fd < 0) {
                    reply(fd, "adb: no device connected\n", 1);
                    break;
                }
                timeout_fd(fd, 0);
                shell_pid = fork();
                if (shell_pid < 0) {
                    shell_pid = 0;
                    reply(fd, "adb: cannot start shell worker\n", 1);
                    break;
                }
                if (!shell_pid) {
                    int result;
                    close(listen_fd);
                    close(lock_fd);
                    signal(SIGTERM, SIG_DFL);
                    signal(SIGINT, SIG_DFL);
                    result = qadb_shell(&remote, fd, request, flags != 0, error, sizeof(error));
                    if (result)
                        reply(fd, error, 1);
                    close(fd);
                    close(remote.fd);
                    _exit(result ? 1 : 0);
                }
                shell_peer_fd = fd;
                fd = -1;
                break;
            case OP_DEVICES:
                snprintf(text, sizeof(text), "List of devices attached\n%s%s\n",
                         remote.fd >= 0 ? endpoint : "", remote.fd >= 0 ? "\tdevice" : "");
                reply(fd, text, 0);
                break;
            case OP_KILL:
                stop_shell(&remote);
                close(listen_fd);
                unlink(socket_path);
                close(lock_fd);
                reply(fd, "server stopped\n", 0);
                close(fd);
                return 0;
            default:
                reply(fd, "unsupported command\n", 1);
                break;
        }
        if (fd >= 0)
            close(fd);
    }
    stop_shell(&remote);
    close(listen_fd);
    unlink(socket_path);
    close(lock_fd);
    return 0;
}
static int start_server(const char *program)
{
    pid_t pid = fork();
    int status;
    if (pid < 0)
        return -1;
    if (!pid) {
        pid_t second;
        if (setsid() < 0)
            _exit(1);
        second = fork();
        if (second < 0)
            _exit(1);
        if (second > 0)
            _exit(0);
        {
            int null_fd = open("/dev/null", O_RDWR);
            if (null_fd < 0)
                _exit(1);
            for (int i = 0; i < 3; ++i)
                if (dup2(null_fd, i) < 0)
                    _exit(1);
            if (null_fd > 2)
                close(null_fd);
        }
        execlp(program, program, "--server", (char *)NULL);
        _exit(127);
    }
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR)
            return -1;
    if (!WIFEXITED(status) || WEXITSTATUS(status))
        return -1;
    for (int i = 0; i < 100; ++i) {
        int fd = local_connect();
        if (fd >= 0)
            return fd;
        delay_ms(20);
    }
    return -1;
}
static int receive_output(int fd)
{
    unsigned char h[5];
    unsigned char buffer[4096];
    for (;;) {
        uint32_t remaining;
        if (full_io(fd, h, sizeof(h), 0)) {
            fprintf(stderr, "adb: server disconnected\n");
            return 1;
        }
        remaining = get32(h + 1);
        if (remaining > FRAME_MAX || (h[0] != 1 && h[0] != 2 && h[0] != 3 && h[0] != 6))
            return 1;
        if (h[0] == 3) {
            if (remaining != 1 || full_io(fd, buffer, 1, 0))
                return 1;
            return buffer[0];
        }
        while (remaining) {
            size_t n = remaining < sizeof(buffer) ? remaining : sizeof(buffer);
            if (full_io(fd, buffer, n, 0))
                return 1;
            if (full_io(h[0] == 1 ? STDOUT_FILENO : STDERR_FILENO, buffer, n, 1))
                return 1;
            remaining -= (uint32_t)n;
        }
    }
}
static struct termios original_terminal;
static int terminal_changed;
static volatile sig_atomic_t window_changed;
static void restore_terminal(void)
{
    if (terminal_changed) {
        (void)tcsetattr(STDIN_FILENO, TCSANOW, &original_terminal);
        terminal_changed = 0;
    }
}
static void on_window(int sig)
{
    (void)sig;
    window_changed = 1;
}
static int shell_output(int output_fd, int server_fd, unsigned char *data, size_t size)
{
    int flags = fcntl(output_fd, F_GETFL), result = -1;
    if (flags < 0 || fcntl(output_fd, F_SETFL, flags | O_NONBLOCK))
        return -1;
    while (size && !stopping) {
        struct pollfd p[2] = {{output_fd, POLLOUT, 0}, {server_fd, 0, 0}};
        ssize_t wrote = write(output_fd, data, size);
        if (wrote > 0) {
            data += wrote;
            size -= (size_t)wrote;
            continue;
        }
        if (wrote < 0 && errno == EINTR)
            continue;
        if (wrote >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK))
            break;
        if (poll(p, 2, 100) < 0 && errno != EINTR)
            break;
        if (p[1].revents & (POLLHUP | POLLERR | POLLNVAL))
            break;
    }
    if (!size)
        result = 0;
    /* stdout/stderr may share their open description with the invoking shell. */
    if (fcntl(output_fd, F_SETFL, flags))
        result = -1;
    return result;
}
static int shell_client(int fd, int pty)
{
    unsigned char tx[4101], rxh[5], buffer[4096];
    size_t tx_size = 0, tx_sent = 0, header_size = 0;
    uint32_t remaining = 0;
    int stdin_open = 1, exit_seen = 0, exit_code = 1, failed = 0, output_failed = 0;
    struct sigaction sa;
    int old_flags = fcntl(fd, F_GETFL);
    if (old_flags < 0 || fcntl(fd, F_SETFL, old_flags | O_NONBLOCK))
        return 1;
    timeout_fd(fd, 0);
    /* Install termination handlers before changing the terminal, not after. */
    memset(&sa, 0, sizeof(sa));
    sigemptyset(&sa.sa_mask);
    sa.sa_handler = on_stop;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    sa.sa_handler = on_window;
    sigaction(SIGWINCH, &sa, NULL);
    if (pty && isatty(STDIN_FILENO)) {
        struct termios raw;
        if (tcgetattr(STDIN_FILENO, &original_terminal))
            return 1;
        raw = original_terminal;
        raw.c_iflag &= ~(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
        raw.c_oflag &= ~OPOST;
        raw.c_lflag &= ~(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
        raw.c_cflag &= ~(CSIZE | PARENB);
        raw.c_cflag |= CS8;
        raw.c_cc[VMIN] = 1;
        raw.c_cc[VTIME] = 0;
        if (tcsetattr(STDIN_FILENO, TCSANOW, &raw))
            return 1;
        terminal_changed = 1;
        atexit(restore_terminal);
    }
    window_changed = pty;
    while (!stopping) {
        struct pollfd fds[2] = {{fd, POLLIN, 0}, {STDIN_FILENO, 0, 0}};
        int rc;
        if (!tx_size && window_changed && !exit_seen) {
            struct winsize w;
            int length;
            memset(&w, 0, sizeof(w));
            (void)ioctl(STDIN_FILENO, TIOCGWINSZ, &w);
            length =
                snprintf((char *)tx + 5, sizeof(tx) - 5, "%ux%u,%ux%u", w.ws_row ? w.ws_row : 24,
                         w.ws_col ? w.ws_col : 80, w.ws_xpixel, w.ws_ypixel);
            tx[0] = 5;
            put32(tx + 1, (uint32_t)length + 1);
            tx_size = (size_t)length + 6;
            tx_sent = 0;
            window_changed = 0;
        }
        if (tx_size)
            fds[0].events |= POLLOUT;
        if (!tx_size && stdin_open && !exit_seen)
            fds[1].events = POLLIN;
        /* fd=-1 prevents POLLHUP spinning after stdin EOF. */
        if (!fds[1].events)
            fds[1].fd = -1;
        rc = poll(fds, 2, 100);
        if (rc < 0 && errno == EINTR)
            continue;
        if (rc < 0) {
            failed = 1;
            break;
        }
        if (fds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            ssize_t n;
            if (header_size < sizeof(rxh)) {
                n = read(fd, rxh + header_size, sizeof(rxh) - header_size);
                if (!n) {
                    if (!exit_seen || header_size)
                        failed = 1;
                    break;
                }
                if (n < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
                    failed = 1;
                    break;
                }
                if (n > 0)
                    header_size += (size_t)n;
                if (header_size == sizeof(rxh)) {
                    remaining = get32(rxh + 1);
                    if (remaining > FRAME_MAX ||
                        (rxh[0] != 1 && rxh[0] != 2 && rxh[0] != 3 && rxh[0] != 6) ||
                        (rxh[0] == 3 && (remaining != 1 || exit_seen))) {
                        failed = 1;
                        break;
                    }
                    if (!remaining)
                        header_size = 0;
                }
            } else {
                size_t wanted = remaining < sizeof(buffer) ? remaining : sizeof(buffer);
                n = read(fd, buffer, wanted);
                if (!n) {
                    failed = 1;
                    break;
                }
                if (n < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
                    failed = 1;
                    break;
                }
                if (n > 0) {
                    if (rxh[0] == 3) {
                        exit_code = buffer[0];
                        exit_seen = 1;
                        tx_size = 0;
                        (void)shutdown(fd, SHUT_WR);
                    } else if (shell_output(rxh[0] == 1 ? STDOUT_FILENO : STDERR_FILENO, fd, buffer,
                                            (size_t)n)) {
                        failed = output_failed = 1;
                        break;
                    }
                    remaining -= (uint32_t)n;
                    if (!remaining)
                        header_size = 0;
                }
            }
        }
        if (tx_size && (fds[0].revents & POLLOUT)) {
            ssize_t n = write(fd, tx + tx_sent, tx_size - tx_sent);
            if (n > 0) {
                tx_sent += (size_t)n;
                if (tx_sent == tx_size)
                    tx_size = tx_sent = 0;
            } else if (n < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
                /* Keep reading a pending remote exit/error after input closes. */
                tx_size = 0;
                stdin_open = 0;
            }
        }
        if (!tx_size && !exit_seen && (fds[1].revents & (POLLIN | POLLHUP | POLLERR))) {
            ssize_t n = read(STDIN_FILENO, tx + 5, sizeof(tx) - 5);
            if (n < 0 && errno == EINTR)
                continue;
            if (n < 0) {
                failed = 1;
                break;
            }
            tx[0] = n ? 0 : 4;
            put32(tx + 1, (uint32_t)n);
            tx_size = (size_t)n + 5;
            tx_sent = 0;
            if (!n)
                stdin_open = 0;
        }
    }
    restore_terminal();
    (void)fcntl(fd, F_SETFL, old_flags);
    if (stopping)
        return 130;
    if (failed) {
        if (!output_failed)
            fprintf(stderr, "adb: shell connection closed unexpectedly\n");
        return 1;
    }
    return exit_code;
}
static void usage(void)
{
    puts("QNX8 minimal adb (unauthenticated TCP only)\n"
         "usage: adb connect HOST[:PORT]\n"
         "       adb disconnect [HOST:PORT]\n"
         "       adb devices\n"
         "       adb shell [-T|-t] [COMMAND ...]\n"
         "       adb kill-server\n"
         "One device; one active shell. No USB, AUTH, TLS, pairing or file transfer.");
}
int main(int argc, char **argv)
{
    uint32_t op;
    const char *argument = "";
    unsigned char h[16];
    char command[REQUEST_MAX + 1];
    int fd, result, pty = 0;
    signal(SIGPIPE, SIG_IGN);
    if (argc == 2 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "help"))) {
        usage();
        return 0;
    }
    if (argc < 2) {
        usage();
        return 1;
    }
    if (paths())
        return 1;
    if (argc == 2 && !strcmp(argv[1], "--server"))
        return server();
    if (!strcmp(argv[1], "connect") && argc == 3) {
        op = OP_CONNECT;
        argument = argv[2];
    } else if (!strcmp(argv[1], "disconnect") && argc <= 3) {
        op = OP_DISCONNECT;
        if (argc == 3)
            argument = argv[2];
    } else if (!strcmp(argv[1], "devices") && argc == 2)
        op = OP_DEVICES;
    else if (!strcmp(argv[1], "kill-server") && argc == 2)
        op = OP_KILL;
    else if (!strcmp(argv[1], "shell")) {
        int first = 2, forced = -1;
        size_t used = 0;
        op = OP_SHELL;
        if (first < argc && (!strcmp(argv[first], "-T") || !strcmp(argv[first], "-t"))) {
            forced = !strcmp(argv[first], "-t");
            ++first;
        }
        if (first < argc && !strcmp(argv[first], "--"))
            ++first;
        pty = forced >= 0 ? forced : (first == argc && isatty(STDIN_FILENO));
        command[0] = 0;
        for (int i = first; i < argc; ++i) {
            size_t n = strlen(argv[i]);
            if (used + n + (i > first ? 1u : 0u) > REQUEST_MAX) {
                fprintf(stderr, "adb: shell command too long\n");
                return 1;
            }
            if (i > first)
                command[used++] = ' ';
            memcpy(command + used, argv[i], n + 1);
            used += n;
        }
        argument = command;
    } else {
        usage();
        return 1;
    }
    if (strlen(argument) > REQUEST_MAX) {
        fprintf(stderr, "adb: argument too long\n");
        return 1;
    }
    fd = local_connect();
    if (fd < 0 && op == OP_CONNECT)
        fd = start_server(argv[0]);
    if (fd < 0) {
        if (op == OP_KILL || op == OP_DISCONNECT)
            return 0;
        fprintf(stderr, "adb: no server; run adb connect IP:port first\n");
        return 1;
    }
    memcpy(h, "QADB", 4);
    put32(h + 4, op);
    put32(h + 8, (uint32_t)pty);
    put32(h + 12, (uint32_t)strlen(argument));
    if (full_io(fd, h, sizeof(h), 1) || full_io(fd, (void *)argument, strlen(argument), 1)) {
        close(fd);
        return 1;
    }
    result = op == OP_SHELL ? shell_client(fd, pty) : receive_output(fd);
    close(fd);
    return result;
}
