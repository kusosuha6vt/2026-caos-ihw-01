#include "net.h"
#include "logger.h"
#include "model.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int g_drop_pct = 0;
static uint32_t g_drop_rng = 0x9E3779B9u;
static uint64_t g_dropped_pkts = 0;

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

void udp_init_fault_sim(int drop_pct, uint32_t seed) {
    if (drop_pct <= 0) {
        const char *env = getenv("GALLERY_UDP_DROP_PCT");
        if (env && *env) drop_pct = atoi(env);
    }
    if (drop_pct < 0) drop_pct = 0;
    if (drop_pct > 90) drop_pct = 90;
    g_drop_pct = drop_pct;
    g_drop_rng = seed ^ ((uint32_t)getpid() * 2654435761u) ^ (uint32_t)monotonic_ms();
    if (g_drop_rng == 0) g_drop_rng = 0x9E3779B9u;
    g_dropped_pkts = 0;
}

uint64_t udp_dropped_packets(void) {
    return g_dropped_pkts;
}

static bool tune_udp_socket(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) return false;
    int buf_sz = 262144;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf_sz, sizeof(buf_sz));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buf_sz, sizeof(buf_sz));
    return true;
}

int udp_bind_server(const char *host, int port) {
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_protocol = IPPROTO_UDP;
    hints.ai_flags = (host && host[0]) ? 0 : AI_PASSIVE;

    char port_s[16];
    snprintf(port_s, sizeof(port_s), "%d", port);
    int gai = getaddrinfo((host && host[0]) ? host : NULL, port_s, &hints, &res);
    if (gai != 0) {
        fd_printf(STDERR_FILENO, "Ошибка адреса '%s:%d': %s\n",
                  host ? host : "0.0.0.0", port, gai_strerror(gai));
        return -1;
    }

    int srv_fd = -1;
    for (struct addrinfo *it = res; it != NULL; it = it->ai_next) {
        int fd = socket(it->ai_family, it->ai_socktype, it->ai_protocol);
        if (fd < 0) continue;
        int reuse = 1;
        (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        if (bind(fd, it->ai_addr, it->ai_addrlen) == 0 && tune_udp_socket(fd)) {
            srv_fd = fd;
            break;
        }
        close(fd);
    }
    freeaddrinfo(res);
    if (srv_fd < 0) {
        fd_printf(STDERR_FILENO, "Не удалось привязать UDP-порт %s:%d (%s)\n",
                  host ? host : "0.0.0.0", port, strerror(errno));
    }
    return srv_fd;
}

int udp_open_client(const char *host, int port, struct sockaddr_in *server_out) {
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_protocol = IPPROTO_UDP;

    char port_s[16];
    snprintf(port_s, sizeof(port_s), "%d", port);
    int gai = getaddrinfo(host, port_s, &hints, &res);
    if (gai != 0) {
        fd_printf(STDERR_FILENO, "Ошибка разрешения '%s:%d': %s\n",
                  host, port, gai_strerror(gai));
        return -1;
    }

    int cli_fd = -1;
    for (struct addrinfo *it = res; it != NULL; it = it->ai_next) {
        if (it->ai_addrlen != sizeof(struct sockaddr_in)) continue;
        int fd = socket(it->ai_family, it->ai_socktype, it->ai_protocol);
        if (fd < 0) continue;
        if (tune_udp_socket(fd)) {
            memset(server_out, 0, sizeof(*server_out));
            memcpy(server_out, it->ai_addr, sizeof(*server_out));
            cli_fd = fd;
            break;
        }
        close(fd);
    }
    freeaddrinfo(res);
    return cli_fd;
}

bool udp_same_addr(const struct sockaddr_in *a, const struct sockaddr_in *b) {
    return a && b && a->sin_family == AF_INET && b->sin_family == AF_INET &&
           a->sin_port == b->sin_port && a->sin_addr.s_addr == b->sin_addr.s_addr;
}

void udp_format_addr(const struct sockaddr_in *a, char *buf, size_t cap) {
    if (!buf || cap == 0) return;
    if (!a) {
        snprintf(buf, cap, "?");
        return;
    }
    char ip[INET_ADDRSTRLEN] = "?";
    inet_ntop(AF_INET, &a->sin_addr, ip, sizeof(ip));
    snprintf(buf, cap, "%s:%u", ip, (unsigned)ntohs(a->sin_port));
}

bool udp_send_packet(int fd, const struct sockaddr_in *to, const char *fmt, ...) {
    if (fd < 0 || !to) return false;
    char buf[PROTO_MAX_PACKET];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0) return false;
    size_t len = ((size_t)n < sizeof(buf)) ? (size_t)n : (sizeof(buf) - 1);

    /* Управляемая инъекция потери датаграммы для тестирования ретраев и дедупликации. */
    if (g_drop_pct > 0 && (int)(rng_next(&g_drop_rng) % 100u) < g_drop_pct) {
        g_dropped_pkts++;
        return true;
    }

    for (;;) {
        ssize_t sent = sendto(fd, buf, len, 0, (const struct sockaddr *)to, sizeof(*to));
        if (sent >= 0) return true;
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == ECONNREFUSED) return true;
        return false;
    }
}

int udp_recv_packet(int fd, char *buf, size_t cap, struct sockaddr_in *from) {
    if (fd < 0 || !buf || cap < 2) return -1;
    struct sockaddr_in peer;
    memset(&peer, 0, sizeof(peer));
    socklen_t plen = sizeof(peer);

    ssize_t n = recvfrom(fd, buf, cap, 0, (struct sockaddr *)&peer, &plen);
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == ECONNREFUSED) return 0;
        return -1;
    }
    /* Отбрасываем некорректные пакеты, не помещающиеся в PROTO_MAX_PACKET. */
    if ((size_t)n >= cap || peer.sin_family != AF_INET) return 0;

    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) --n;
    buf[n] = '\0';
    if (from) *from = peer;
    return 1;
}

void pushq_free(PushQueue *q) {
    free(q->items);
    *q = (PushQueue){0};
}

void pushq_reset(PushQueue *q, bool reset_seq) {
    q->len = 0;
    if (reset_seq) q->next_seq = 0;
}

static void pushq_send_head(PushQueue *q, int fd, const struct sockaddr_in *peer,
                            uint32_t sess, int64_t now_ms) {
    if (q->len <= 0) return;
    (void)udp_send_packet(fd, peer, "PUSH %08x %u %s", sess, q->items[0].seq, q->items[0].msg);
    q->items[0].last_sent_ms = (now_ms > 0) ? now_ms : 1;
}

bool pushq_enqueue(PushQueue *q, int fd, const struct sockaddr_in *peer,
                   uint32_t sess, int64_t now_ms, const char *fmt, ...) {
    if (q->len == q->cap) {
        int ncap = (q->cap == 0) ? 8 : q->cap * 2;
        PushItem *ni = (PushItem *)realloc(q->items, (size_t)ncap * sizeof(PushItem));
        if (!ni) return false;
        q->items = ni;
        q->cap = ncap;
    }
    PushItem *it = &q->items[q->len];
    it->seq = ++q->next_seq;
    it->last_sent_ms = 0;

    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(it->msg, sizeof(it->msg), fmt, ap);
    va_end(ap);
    if (n < 0) {
        --q->next_seq;
        return false;
    }
    q->len++;
    if (q->len == 1) pushq_send_head(q, fd, peer, sess, now_ms);
    return true;
}

bool pushq_on_ack(PushQueue *q, int fd, const struct sockaddr_in *peer,
                  uint32_t sess, uint32_t ack_seq, int64_t now_ms) {
    if (q->len <= 0 || q->items[0].seq != ack_seq) return false;
    if (--q->len > 0) {
        memmove(q->items, q->items + 1, (size_t)q->len * sizeof(PushItem));
        if (q->items[0].last_sent_ms == 0) pushq_send_head(q, fd, peer, sess, now_ms);
    }
    return true;
}

void pushq_tick(PushQueue *q, int fd, const struct sockaddr_in *peer,
                uint32_t sess, int64_t now_ms, uint64_t *retry_counter) {
    if (q->len <= 0) return;
    if (q->items[0].last_sent_ms == 0 || now_ms - q->items[0].last_sent_ms >= PROTO_RETRY_MS) {
        if (q->items[0].last_sent_ms > 0 && retry_counter) (*retry_counter)++;
        pushq_send_head(q, fd, peer, sess, now_ms);
    }
}

static bool inbox_push(UdpClient *c, const char *text) {
    if (c->inbox_len == c->inbox_cap) {
        int ncap = (c->inbox_cap == 0) ? 16 : c->inbox_cap * 2;
        UdpInboxItem *ni = (UdpInboxItem *)realloc(c->inbox, (size_t)ncap * sizeof(UdpInboxItem));
        if (!ni) return false;
        c->inbox = ni;
        c->inbox_cap = ncap;
    }
    snprintf(c->inbox[c->inbox_len++].text, PROTO_MAX_PACKET, "%s", text);
    return true;
}

static bool inbox_pop(UdpClient *c, char *out, size_t cap) {
    if (c->inbox_len <= 0) return false;
    snprintf(out, cap, "%s", c->inbox[0].text);
    if (--c->inbox_len > 0) {
        memmove(c->inbox, c->inbox + 1, (size_t)c->inbox_len * sizeof(UdpInboxItem));
    }
    return true;
}

static bool inbox_pop_shutdown(UdpClient *c, char *out, size_t cap) {
    for (int i = 0; i < c->inbox_len; ++i) {
        if (strncmp(c->inbox[i].text, "SHUTDOWN ", 9) == 0) {
            snprintf(out, cap, "%s", c->inbox[i].text);
            if (i + 1 < c->inbox_len) {
                memmove(c->inbox + i, c->inbox + i + 1,
                        (size_t)(c->inbox_len - i - 1) * sizeof(UdpInboxItem));
            }
            --c->inbox_len;
            return true;
        }
    }
    return false;
}

bool udp_client_init(UdpClient *c, const char *host, int port, int ttl_ms,
                     const volatile sig_atomic_t *stop_flag) {
    memset(c, 0, sizeof(*c));
    c->fd = udp_open_client(host, port, &c->server_addr);
    if (c->fd < 0) return false;

    static uint32_t seq_salt = 1;
    uint32_t seed = (uint32_t)monotonic_ms() ^ ((uint32_t)getpid() * 2654435761u) ^
                    (++seq_salt * 40503u);
    c->sess = rng_next(&seed);
    if (c->sess == 0) c->sess = 1;
    c->ttl_ms = (ttl_ms >= 300) ? ttl_ms : PROTO_DEFAULT_TTL_MS;
    c->last_rx_ms = monotonic_ms();
    c->stop_flag = stop_flag;
    return true;
}

static bool drain_client_socket(UdpClient *c, uint32_t wait_req_seq,
                                char *rep_out, size_t rep_cap, bool *got_rep) {
    char pkt[PROTO_MAX_PACKET + 1];
    struct sockaddr_in from;
    for (;;) {
        int rc = udp_recv_packet(c->fd, pkt, sizeof(pkt), &from);
        if (rc == 0) return true;
        if (rc < 0) return (errno == EINTR);

        if (from.sin_port != c->server_addr.sin_port) continue;
        if (c->server_addr.sin_addr.s_addr != htonl(INADDR_ANY) &&
            from.sin_addr.s_addr != c->server_addr.sin_addr.s_addr) {
            continue;
        }
        c->last_rx_ms = monotonic_ms();

        unsigned int psess = 0, pseq = 0;
        int off = 0;
        if (sscanf(pkt, "REP %x %u%n", &psess, &pseq, &off) == 2 && off > 0) {
            if (psess == c->sess && pseq == wait_req_seq && got_rep && !*got_rep) {
                const char *body = pkt + off;
                if (*body == ' ') ++body;
                snprintf(rep_out, rep_cap, "%s", body);
                *got_rep = true;
            }
        } else if (sscanf(pkt, "PUSH %x %u%n", &psess, &pseq, &off) == 2 && off > 0) {
            if (psess == c->sess) {
                (void)udp_send_packet(c->fd, &c->server_addr, "ACK %08x %u", c->sess, pseq);
                if (pseq > c->last_push_seq) {
                    c->last_push_seq = pseq;
                    const char *body = pkt + off;
                    if (*body == ' ') ++body;
                    (void)inbox_push(c, body);
                }
            }
        } else if (sscanf(pkt, "OBS %x %u%n", &psess, &pseq, &off) == 2 && off > 0) {
            if (psess == c->sess && pseq > c->last_obs_seq) {
                c->last_obs_seq = pseq;
                const char *body = pkt + off;
                if (*body == ' ') ++body;
                (void)inbox_push(c, body);
            }
        }
        /* PONG просто освежает c->last_rx_ms, что уже сделано выше. */
    }
}

UdpStatus udp_client_request(UdpClient *c, int timeout_ms, char *rep_out,
                             size_t rep_cap, const char *fmt, ...) {
    if (!c || c->fd < 0 || !rep_out || rep_cap == 0) return UDP_ERR;
    if (c->next_req_seq > 0 && inbox_pop_shutdown(c, rep_out, rep_cap)) return UDP_OK;

    char cmd[PROTO_MAX_PACKET - 64];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(cmd, sizeof(cmd), fmt, ap);
    va_end(ap);
    if (n < 0) return UDP_ERR;

    uint32_t seq = ++c->next_req_seq;
    int eff_ms = (timeout_ms > 0) ? timeout_ms : c->ttl_ms;
    int64_t deadline = monotonic_ms() + eff_ms;
    bool got_rep = false;

    for (;;) {
        if (c->stop_flag && *c->stop_flag) return UDP_INTR;
        if (!udp_send_packet(c->fd, &c->server_addr, "REQ %08x %u %s", c->sess, seq, cmd)) {
            return UDP_ERR;
        }
        int64_t next_retry = monotonic_ms() + PROTO_RETRY_MS;
        while (monotonic_ms() < next_retry) {
            if (c->stop_flag && *c->stop_flag) return UDP_INTR;
            int64_t now = monotonic_ms();
            if (now >= deadline) return UDP_LOST;
            int64_t stop_at = (next_retry < deadline) ? next_retry : deadline;
            int wait_ms = (int)(stop_at - now);
            if (wait_ms < 1) wait_ms = 1;

            struct pollfd pfd = {.fd = c->fd, .events = POLLIN};
            int rc = poll(&pfd, 1, wait_ms);
            if (rc < 0) {
                if (errno == EINTR) {
                    if (c->stop_flag && *c->stop_flag) return UDP_INTR;
                    continue;
                }
                return UDP_ERR;
            }
            if (rc > 0) {
                if (!drain_client_socket(c, seq, rep_out, rep_cap, &got_rep)) return UDP_ERR;
                if (got_rep) return UDP_OK;
                if (seq > 1 && inbox_pop_shutdown(c, rep_out, rep_cap)) return UDP_OK;
            }
        }
        if (monotonic_ms() >= deadline) return UDP_LOST;
    }
}

UdpStatus udp_client_recv(UdpClient *c, char *msg_out, size_t msg_cap, int timeout_ms) {
    if (!c || c->fd < 0 || !msg_out || msg_cap == 0) return UDP_ERR;
    if (inbox_pop(c, msg_out, msg_cap)) return UDP_OK;

    int64_t deadline = (timeout_ms >= 0) ? (monotonic_ms() + timeout_ms) : -1;
    int ping_ms = c->ttl_ms / 4;
    if (ping_ms < 80) ping_ms = 80;
    if (ping_ms > 400) ping_ms = 400;

    for (;;) {
        if (c->stop_flag && *c->stop_flag) return UDP_INTR;
        int64_t now = monotonic_ms();
        if (now - c->last_rx_ms > c->ttl_ms) return UDP_LOST;
        if (deadline >= 0 && now >= deadline) return UDP_AGAIN;

        if (c->last_ping_ms == 0 || now - c->last_ping_ms >= ping_ms) {
            (void)udp_send_packet(c->fd, &c->server_addr, "PING %08x", c->sess);
            c->last_ping_ms = now;
        }

        int64_t wake = c->last_ping_ms + ping_ms;
        int64_t live_end = c->last_rx_ms + c->ttl_ms + 1;
        if (live_end < wake) wake = live_end;
        if (deadline >= 0 && deadline < wake) wake = deadline;
        int wait_ms = (int)(wake - now);
        if (wait_ms < 1) wait_ms = 1;

        struct pollfd pfd = {.fd = c->fd, .events = POLLIN};
        int rc = poll(&pfd, 1, wait_ms);
        if (rc < 0) {
            if (errno == EINTR) {
                if (c->stop_flag && *c->stop_flag) return UDP_INTR;
                continue;
            }
            return UDP_ERR;
        }
        if (rc > 0) {
            if (!drain_client_socket(c, 0, NULL, 0, NULL)) return UDP_ERR;
            if (inbox_pop(c, msg_out, msg_cap)) return UDP_OK;
        }
    }
}

void udp_client_bye(UdpClient *c) {
    if (!c || c->fd < 0 || c->sess == 0) return;
    char pkt[PROTO_MAX_PACKET + 1];
    struct sockaddr_in from;
    for (int attempt = 0; attempt < 2; ++attempt) {
        (void)udp_send_packet(c->fd, &c->server_addr, "BYE %08x", c->sess);
        struct pollfd pfd = {.fd = c->fd, .events = POLLIN};
        if (poll(&pfd, 1, 35) > 0) {
            while (udp_recv_packet(c->fd, pkt, sizeof(pkt), &from) > 0) {
                unsigned int bsess = 0;
                if (sscanf(pkt, "BYE_ACK %x", &bsess) == 1 && bsess == c->sess) return;
            }
        }
    }
}

void udp_client_close(UdpClient *c) {
    if (!c) return;
    free(c->inbox);
    if (c->fd >= 0) close(c->fd);
    *c = (UdpClient){.fd = -1};
}
