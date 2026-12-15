#include "net.h"
#include "logger.h"
#include "model.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

void proto_format_csv(char *dst, size_t cap, const int *arr, int n) {
    if (cap == 0) return;
    size_t pos = 0;
    dst[0] = '\0';
    for (int i = 0; i < n && pos + 1 < cap; ++i) {
        int w = snprintf(dst + pos, cap - pos, "%s%d", (i > 0) ? "," : "", arr[i]);
        if (w < 0) break;
        pos += ((size_t)w < cap - pos) ? (size_t)w : (cap - pos - 1);
    }
}

int proto_parse_csv(const char *csv, int *arr, int max_n) {
    if (!csv || !*csv || strcmp(csv, "-") == 0) return 0;
    int count = 0;
    const char *p = csv;
    while (*p && count < max_n) {
        char *end = NULL;
        errno = 0;
        long v = strtol(p, &end, 10);
        if (end == p || errno != 0) break;
        arr[count++] = (int)v;
        if (*end == ',') p = end + 1;
        else break;
    }
    return count;
}

/* Отключаем алгоритм Нейгла, чтобы короткие управляющие строки уходили без задержки. */
static void tune_tcp_socket(int fd) {
    int one = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
}

void net_ignore_sigpipe(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = SIG_IGN;
    sigemptyset(&sa.sa_mask);
    (void)sigaction(SIGPIPE, &sa, NULL);
}

bool net_set_nonblock(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

int net_listen(const char *host, int port, int backlog) {
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    hints.ai_flags = (host && host[0]) ? 0 : AI_PASSIVE;

    char port_s[16];
    snprintf(port_s, sizeof(port_s), "%d", port);
    int gai = getaddrinfo((host && host[0]) ? host : NULL, port_s, &hints, &res);
    if (gai != 0) {
        fd_printf(STDERR_FILENO, "Ошибка адреса '%s:%d': %s\n",
                  host ? host : "0.0.0.0", port, gai_strerror(gai));
        return -1;
    }

    int listen_fd = -1;
    for (struct addrinfo *it = res; it != NULL; it = it->ai_next) {
        int fd = socket(it->ai_family, it->ai_socktype, it->ai_protocol);
        if (fd < 0) continue;
        int reuse = 1;
        (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        if (bind(fd, it->ai_addr, it->ai_addrlen) == 0 && listen(fd, backlog) == 0 &&
            net_set_nonblock(fd)) {
            listen_fd = fd;
            break;
        }
        close(fd);
    }
    freeaddrinfo(res);
    if (listen_fd < 0) {
        fd_printf(STDERR_FILENO, "Не удалось открыть TCP-порт %s:%d (%s)\n",
                  host ? host : "0.0.0.0", port, strerror(errno));
    }
    return listen_fd;
}

int net_accept_client(int listen_fd, char *peer_buf, size_t peer_cap) {
    struct sockaddr_in addr;
    socklen_t len = sizeof(addr);
    int fd = accept(listen_fd, (struct sockaddr *)&addr, &len);
    if (fd < 0) return -1;
    tune_tcp_socket(fd);
    if (!net_set_nonblock(fd)) {
        close(fd);
        return -1;
    }
    if (peer_buf && peer_cap > 0) {
        char ip[INET_ADDRSTRLEN] = "?";
        inet_ntop(AF_INET, &addr.sin_addr, ip, sizeof(ip));
        snprintf(peer_buf, peer_cap, "%s:%u", ip, (unsigned)ntohs(addr.sin_port));
    }
    return fd;
}

static int connect_once(const char *host, int port) {
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    char port_s[16];
    snprintf(port_s, sizeof(port_s), "%d", port);
    if (getaddrinfo(host, port_s, &hints, &res) != 0) return -1;

    int sock = -1;
    for (struct addrinfo *it = res; it != NULL; it = it->ai_next) {
        int fd = socket(it->ai_family, it->ai_socktype, it->ai_protocol);
        if (fd < 0) continue;
        if (connect(fd, it->ai_addr, it->ai_addrlen) == 0) {
            tune_tcp_socket(fd);
            sock = fd;
            break;
        }
        close(fd);
    }
    freeaddrinfo(res);
    return sock;
}

int net_connect_retry(const char *host, int port, int wait_sec,
                      const volatile sig_atomic_t *stop_flag) {
    int64_t deadline = monotonic_ms() + (int64_t)wait_sec * 1000;
    for (;;) {
        if (stop_flag && *stop_flag) return -1;
        int fd = connect_once(host, port);
        if (fd >= 0) return fd;
        if (monotonic_ms() >= deadline) return -1;
        if (!sleep_ms_interruptible(100)) return -1;
    }
}

NetReadStatus net_inbuf_read_once(NetInBuf *in, int fd) {
    if (in->len >= sizeof(in->data)) return NET_READ_ERR;
    ssize_t n = read(fd, in->data + in->len, sizeof(in->data) - in->len);
    if (n > 0) {
        in->len += (size_t)n;
        return NET_READ_OK;
    }
    if (n == 0) return NET_READ_EOF;
    if (errno == EAGAIN || errno == EWOULDBLOCK) return NET_READ_AGAIN;
    if (errno == EINTR) return NET_READ_INTR;
    return NET_READ_ERR;
}

int net_inbuf_pop_line(NetInBuf *in, char *out, size_t out_cap) {
    char *nl = (char *)memchr(in->data, '\n', in->len);
    if (!nl) {
        return (in->len >= PROTO_MAX_LINE) ? -1 : 0;
    }
    size_t line_len = (size_t)(nl - in->data);
    size_t consume = line_len + 1;
    if (line_len > 0 && in->data[line_len - 1] == '\r') --line_len;
    if (line_len >= out_cap || consume > PROTO_MAX_LINE) return -1;

    memcpy(out, in->data, line_len);
    out[line_len] = '\0';
    size_t rem = in->len - consume;
    if (rem > 0) memmove(in->data, in->data + consume, rem);
    in->len = rem;
    return 1;
}

bool net_outbuf_init(NetOutBuf *ob, size_t cap) {
    *ob = (NetOutBuf){.data = (char *)malloc(cap), .cap = cap};
    return ob->data != NULL;
}

void net_outbuf_free(NetOutBuf *ob) {
    free(ob->data);
    *ob = (NetOutBuf){0};
}

bool net_outbuf_push(NetOutBuf *ob, const char *data, size_t n, int64_t now_ms) {
    if (!ob->data || n > ob->cap - ob->len) return false;
    if (n == 0) return true;
    if (ob->len == 0) ob->stall_since_ms = now_ms;
    size_t tail = (ob->head + ob->len) % ob->cap;
    size_t first = ob->cap - tail;
    if (first > n) first = n;
    memcpy(ob->data + tail, data, first);
    if (n > first) memcpy(ob->data, data + first, n - first);
    ob->len += n;
    return true;
}

int net_outbuf_flush(NetOutBuf *ob, int fd, int64_t now_ms) {
    while (ob->len > 0) {
        size_t chunk = ob->cap - ob->head;
        if (chunk > ob->len) chunk = ob->len;
        ssize_t n = write(fd, ob->data + ob->head, chunk);
        if (n > 0) {
            ob->head = (ob->head + (size_t)n) % ob->cap;
            ob->len -= (size_t)n;
            ob->stall_since_ms = (ob->len > 0) ? now_ms : 0;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 1;
        return -1;
    }
    return 0;
}

bool net_send_line(int fd, const char *fmt, ...) {
    char buf[PROTO_MAX_LINE];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf) - 1, fmt, ap);
    va_end(ap);
    if (n < 0) return false;
    size_t len = ((size_t)n < sizeof(buf) - 1) ? (size_t)n : (sizeof(buf) - 2);
    if (len == 0 || buf[len - 1] != '\n') buf[len++] = '\n';
    return fd_write_all(fd, buf, len);
}

NetReadStatus net_recv_line_timeout(int fd, NetInBuf *in, char *line,
                                    size_t cap, int timeout_ms) {
    int popped = net_inbuf_pop_line(in, line, cap);
    if (popped > 0) return NET_READ_OK;
    if (popped < 0) return NET_READ_ERR;

    int64_t deadline = (timeout_ms >= 0) ? (monotonic_ms() + timeout_ms) : -1;
    for (;;) {
        int wait_ms = -1;
        if (deadline >= 0) {
            int64_t rem = deadline - monotonic_ms();
            if (rem <= 0) return NET_READ_AGAIN;
            wait_ms = (rem > 60000) ? 60000 : (int)rem;
        }
        struct pollfd pfd = {.fd = fd, .events = POLLIN};
        int rc = poll(&pfd, 1, wait_ms);
        if (rc < 0) return (errno == EINTR) ? NET_READ_INTR : NET_READ_ERR;
        if (rc == 0) return NET_READ_AGAIN;

        NetReadStatus st = net_inbuf_read_once(in, fd);
        if (st != NET_READ_OK) return st;

        popped = net_inbuf_pop_line(in, line, cap);
        if (popped > 0) return NET_READ_OK;
        if (popped < 0) return NET_READ_ERR;
    }
}
