#include "config.h"
#include "logger.h"
#include "model.h"
#include "net.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;
static volatile sig_atomic_t g_close_entrance = 0;

static void on_stop_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static void on_close_signal(int sig) {
    (void)sig;
    g_close_entrance = 1;
}

static uint32_t full_mask(int p) {
    return (p >= 32) ? 0xFFFFFFFFu : ((1u << p) - 1u);
}

typedef enum ClientRole {
    ROLE_UNKNOWN = 0,
    ROLE_WATCHMAN,
    ROLE_VISITOR,
    ROLE_OBSERVER
} ClientRole;

typedef struct Conn {
    int fd;
    ClientRole role;
    int visitor_id;
    int64_t connected_ms;
    char peer[48];
    NetInBuf in;
    NetOutBuf out;
    bool closing;
} Conn;

/* Состояние посетителя хранится отдельно от TCP-сокета, чтобы переживать переподключения. */
typedef struct VisitorRec {
    bool exists;
    bool online;
    int conn_idx;
    VisitorState state;
    uint32_t visited_mask;
    int cur_painting;
    bool arrived_counted;
} VisitorRec;

typedef struct Server {
    GalleryConfig cfg;
    GalleryLogger log;
    GalleryStats stats;
    int listen_fd;
    int64_t start_ms;

    Conn *conns;
    int conns_len, conns_cap;
    int watchman_conn;
    int observer_count;

    VisitorRec *visitors;
    int visitors_cap;
    int next_visitor_id;
    int registered_visitors;

    int in_gallery;
    int painting_viewers[GALLERY_MAX_PAINTINGS];
    IntQueue entrance_q;
    IntQueue painting_q[GALLERY_MAX_PAINTINGS];
    bool entrance_closed;
    int events_since_snap;
} Server;

static bool ensure_visitor_slot(Server *s, int id) {
    if (id <= 0 || id > GALLERY_MAX_VISITORS) return false;
    if (id < s->visitors_cap) return true;
    int ncap = (s->visitors_cap == 0) ? 64 : s->visitors_cap;
    while (ncap <= id) ncap *= 2;
    VisitorRec *nv = (VisitorRec *)realloc(s->visitors, (size_t)ncap * sizeof(VisitorRec));
    if (!nv) return false;
    for (int i = s->visitors_cap; i < ncap; ++i) {
        nv[i] = (VisitorRec){.conn_idx = -1, .cur_painting = -1};
    }
    s->visitors = nv;
    s->visitors_cap = ncap;
    return true;
}

static bool send_conn(Server *s, int idx, const char *fmt, ...) {
    if (idx < 0 || idx >= s->conns_len) return false;
    char buf[PROTO_MAX_LINE];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf) - 1, fmt, ap);
    va_end(ap);
    if (n < 0) return false;
    size_t len = ((size_t)n < sizeof(buf) - 1) ? (size_t)n : (sizeof(buf) - 2);
    if (len == 0 || buf[len - 1] != '\n') buf[len++] = '\n';
    int64_t now = monotonic_ms();
    if (!net_outbuf_push(&s->conns[idx].out, buf, len, now)) {
        s->conns[idx].out.len = 0;
        s->conns[idx].closing = true;
        return false;
    }
    if (net_outbuf_flush(&s->conns[idx].out, s->conns[idx].fd, now) < 0) {
        s->conns[idx].out.len = 0;
        s->conns[idx].closing = true;
        return false;
    }
    return true;
}

static void format_snapshot(const Server *s, char *out, size_t cap) {
    char vcsv[256];
    proto_format_csv(vcsv, sizeof(vcsv), s->painting_viewers, s->cfg.num_paintings);
    int64_t rel = monotonic_ms() - s->start_ms;
    if (rel < 0) rel = 0;
    snprintf(out, cap,
             "SNAPSHOT %ld %d %d %d %d %d %d %d %d %d %d %s",
             (long)rel, s->in_gallery, s->cfg.gallery_capacity, s->entrance_q.len,
             s->entrance_closed ? 1 : 0, (s->watchman_conn >= 0) ? 1 : 0,
             s->stats.total_arrived, s->stats.total_completed, s->stats.total_views,
             s->cfg.num_paintings, s->cfg.painting_capacity, vcsv[0] ? vcsv : "0");
}

static void send_snapshot_one(Server *s, int idx) {
    char snap[PROTO_MAX_LINE];
    format_snapshot(s, snap, sizeof(snap));
    (void)send_conn(s, idx, "%s", snap);
}

static void broadcast_snapshot(Server *s) {
    if (s->observer_count == 0) return;
    char snap[PROTO_MAX_LINE];
    format_snapshot(s, snap, sizeof(snap));
    for (int i = 0; i < s->conns_len; ++i) {
        if (s->conns[i].role == ROLE_OBSERVER && !s->conns[i].closing) {
            (void)send_conn(s, i, "%s", snap);
        }
    }
    s->events_since_snap = 0;
}

/* Рассылает интегрированное доменное событие ТОЛЬКО наблюдателям (требование 4-5 vs 6-8). */
static void broadcast_event(Server *s, const char *tag, const char *fmt, ...) {
    if (s->observer_count == 0) return;
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    int64_t rel = monotonic_ms() - s->start_ms;
    if (rel < 0) rel = 0;
    for (int i = 0; i < s->conns_len; ++i) {
        if (s->conns[i].role == ROLE_OBSERVER && !s->conns[i].closing) {
            (void)send_conn(s, i, "EVENT %ld %s %s", (long)rel, tag, msg);
        }
    }
    if (++s->events_since_snap >= 6) broadcast_snapshot(s);
}

static void send_watchman_sync(Server *s) {
    if (s->watchman_conn < 0) return;
    /* Передаём очередь построчно (SYNC + QUEUE + ADMIT), чтобы не упираться в PROTO_MAX_LINE. */
    (void)send_conn(s, s->watchman_conn, "SYNC %d %d %d",
                    s->in_gallery, s->cfg.gallery_capacity,
                    s->entrance_closed ? 1 : 0);
    for (int i = 0; i < s->entrance_q.len; ++i) {
        (void)send_conn(s, s->watchman_conn, "QUEUE %d", s->entrance_q.items[i]);
    }
    (void)send_conn(s, s->watchman_conn, "ADMIT");
}

static void start_viewing_painting(Server *s, int vid, int p) {
    VisitorRec *v = &s->visitors[vid];
    v->state = VST_VIEWING;
    v->cur_painting = p;
    s->painting_viewers[p]++;
    if (s->painting_viewers[p] > s->stats.peak_painting_viewers[p]) {
        s->stats.peak_painting_viewers[p] = s->painting_viewers[p];
    }
    if (s->painting_viewers[p] > s->cfg.painting_capacity) {
        s->stats.invariant_violations++;
    }
    broadcast_event(s, "START_VIEW", "Посетитель #%d начал осмотр картины #%d (зрителей %d/%d)",
                    vid, p, s->painting_viewers[p], s->cfg.painting_capacity);
    if (v->online && v->conn_idx >= 0) {
        (void)send_conn(s, v->conn_idx, "START_VIEW %d %d", p, s->painting_viewers[p]);
    }
}

static void wake_painting_waiter(Server *s, int p) {
    while (s->painting_viewers[p] < s->cfg.painting_capacity && s->painting_q[p].len > 0) {
        int next_id = iq_pop(&s->painting_q[p]);
        if (next_id <= 0 || next_id >= s->visitors_cap) continue;
        VisitorRec *nv = &s->visitors[next_id];
        if (!nv->online || nv->state != VST_WAITING_PAINTING) continue;
        start_viewing_painting(s, next_id, p);
    }
}

static void enqueue_painting_wait(Server *s, int idx, int vid, int p) {
    VisitorRec *v = &s->visitors[vid];
    v->state = VST_WAITING_PAINTING;
    v->cur_painting = p;
    (void)iq_push(&s->painting_q[p], vid);
    s->stats.painting_waits++;
    broadcast_event(s, "WAIT_PAINTING",
                    "Посетитель #%d ожидает место у картины #%d (зрителей %d/%d)",
                    vid, p, s->painting_viewers[p], s->cfg.painting_capacity);
    (void)send_conn(s, idx, "WAIT_PAINTING %d", p);
}

static void reject_visitor(Server *s, int vid) {
    if (vid <= 0 || vid >= s->visitors_cap) return;
    VisitorRec *v = &s->visitors[vid];
    if (v->state == VST_LEFT) return;
    iq_remove(&s->entrance_q, vid);
    v->state = VST_LEFT;
    s->stats.total_rejected++;
    broadcast_event(s, "REJECT", "Посетитель #%d не вошёл (вход закрыт)", vid);
    if (v->online && v->conn_idx >= 0) {
        (void)send_conn(s, v->conn_idx, "REJECT");
        s->conns[v->conn_idx].closing = true;
    }
}

static void close_entrance(Server *s, const char *reason) {
    if (s->entrance_closed) return;
    s->entrance_closed = true;
    logger_event(&s->log, "NET", "Вход закрыт (%s), внутри=%d, в очереди=%d",
                 reason, s->in_gallery, s->entrance_q.len);
    broadcast_event(s, "ENTRANCE_CLOSED", "Вход в галерею закрыт (%s)", reason);
    if (s->watchman_conn >= 0) (void)send_conn(s, s->watchman_conn, "CLOSE_ENTRANCE");
    while (s->entrance_q.len > 0) reject_visitor(s, iq_pop(&s->entrance_q));
    /* Отклоняем также временно отключившихся ожидающих у входа для точности счётчиков. */
    for (int id = 1; id < s->visitors_cap; ++id) {
        if (s->visitors[id].exists && s->visitors[id].state == VST_WAITING_ENTRANCE) {
            reject_visitor(s, id);
        }
    }
    broadcast_snapshot(s);
}

/* Освобождает соединение и сохраняет состояние роли на сервере для последующего reconnect. */
static void drop_conn(Server *s, int idx, const char *reason) {
    if (idx < 0 || idx >= s->conns_len) return;
    Conn c = s->conns[idx];

    if (c.role == ROLE_WATCHMAN) {
        s->watchman_conn = -1;
        logger_event(&s->log, "NET", "Отключился вахтёр (%s, %s)", c.peer, reason);
        broadcast_event(s, "WATCHMAN_OFFLINE", "Вахтёр отключился — сервер продолжает работу");
        broadcast_snapshot(s);
    } else if (c.role == ROLE_OBSERVER) {
        if (s->observer_count > 0) s->observer_count--;
        logger_event(&s->log, "NET", "Отключился наблюдатель (%s, %s; осталось %d)",
                     c.peer, reason, s->observer_count);
    } else if (c.role == ROLE_VISITOR && c.visitor_id > 0 && c.visitor_id < s->visitors_cap) {
        VisitorRec *v = &s->visitors[c.visitor_id];
        v->online = false;
        v->conn_idx = -1;
        if (v->state == VST_WAITING_ENTRANCE) {
            iq_remove(&s->entrance_q, c.visitor_id);
            if (s->watchman_conn >= 0) {
                (void)send_conn(s, s->watchman_conn, "OFFLINE %d", c.visitor_id);
            }
            logger_event(&s->log, "NET", "Отключился посетитель #%d в очереди у входа (%s)",
                         c.visitor_id, reason);
            broadcast_event(s, "VISITOR_OFFLINE",
                            "Посетитель #%d отключился у входа (ждёт переподключения)", c.visitor_id);
        } else if (v->state == VST_VIEWING && v->cur_painting >= 0) {
            /* Освобождаем место у картины, не засчитывая незавершённый осмотр. */
            int p = v->cur_painting;
            if (s->painting_viewers[p] > 0) s->painting_viewers[p]--;
            v->cur_painting = -1;
            v->state = VST_INSIDE;
            logger_event(&s->log, "NET", "Отключился посетитель #%d у картины #%d — прогресс сохранён (%s)",
                         c.visitor_id, p, reason);
            broadcast_event(s, "VISITOR_OFFLINE",
                            "Посетитель #%d отключился у картины #%d (место освобождено, прогресс сохранён)",
                            c.visitor_id, p);
            wake_painting_waiter(s, p);
            broadcast_snapshot(s);
        } else if (v->state == VST_WAITING_PAINTING && v->cur_painting >= 0) {
            iq_remove(&s->painting_q[v->cur_painting], c.visitor_id);
            v->cur_painting = -1;
            v->state = VST_INSIDE;
            logger_event(&s->log, "NET", "Отключился посетитель #%d в очереди у картины (%s)",
                         c.visitor_id, reason);
            broadcast_event(s, "VISITOR_OFFLINE",
                            "Посетитель #%d отключился в зале (прогресс сохранён)", c.visitor_id);
        } else if (v->state == VST_PERMITTED || v->state == VST_INSIDE) {
            logger_event(&s->log, "NET", "Отключился посетитель #%d внутри галереи (%s)",
                         c.visitor_id, reason);
            broadcast_event(s, "VISITOR_OFFLINE",
                            "Посетитель #%d отключился в зале (прогресс сохранён)", c.visitor_id);
        }
    }

    close(c.fd);
    net_outbuf_free(&c.out);

    int last = s->conns_len - 1;
    if (idx != last) {
        s->conns[idx] = s->conns[last];
        if (s->conns[idx].role == ROLE_WATCHMAN) {
            s->watchman_conn = idx;
        } else if (s->conns[idx].role == ROLE_VISITOR &&
                   s->conns[idx].visitor_id > 0 && s->conns[idx].visitor_id < s->visitors_cap) {
            s->visitors[s->conns[idx].visitor_id].conn_idx = idx;
        }
    }
    s->conns_len--;
}

static void handle_hello(Server *s, int idx, const char *line) {
    Conn *c = &s->conns[idx];
    if (strcmp(line, "HELLO WATCHMAN") == 0) {
        if (s->watchman_conn >= 0) {
            (void)send_conn(s, idx, "ERROR watchman_already_connected");
            c->closing = true;
            return;
        }
        c->role = ROLE_WATCHMAN;
        s->watchman_conn = idx;
        logger_event(&s->log, "NET", "Подключён вахтёр (%s)", c->peer);
        (void)send_conn(s, idx, "WELCOME WATCHMAN %d %d %d %d",
                        s->cfg.gallery_capacity, s->cfg.num_paintings,
                        s->cfg.total_visitors, s->cfg.delay_ms);
        send_watchman_sync(s);
        broadcast_event(s, "WATCHMAN_ONLINE", "Вахтёр подключён к серверу");
        broadcast_snapshot(s);
        return;
    }
    if (strcmp(line, "HELLO OBSERVER") == 0) {
        if (s->observer_count >= PROTO_MAX_OBSERVERS) {
            (void)send_conn(s, idx, "ERROR observer_limit_reached");
            c->closing = true;
            return;
        }
        c->role = ROLE_OBSERVER;
        s->observer_count++;
        logger_event(&s->log, "NET", "Подключён наблюдатель #%d (%s)", s->observer_count, c->peer);
        (void)send_conn(s, idx, "WELCOME OBSERVER");
        send_snapshot_one(s, idx);
        return;
    }
    int req_id = -1;
    if (sscanf(line, "HELLO VISITOR %d", &req_id) == 1 && req_id >= 0) {
        int id = req_id;
        if (id == 0) {
            while (s->next_visitor_id <= GALLERY_MAX_VISITORS &&
                   s->next_visitor_id < s->visitors_cap &&
                   s->visitors[s->next_visitor_id].exists) {
                s->next_visitor_id++;
            }
            if (s->cfg.total_visitors > 0 && s->next_visitor_id > s->cfg.total_visitors) {
                (void)send_conn(s, idx, "SHUTDOWN quota_reached");
                c->closing = true;
                return;
            }
            id = s->next_visitor_id++;
        }
        if (!ensure_visitor_slot(s, id)) {
            (void)send_conn(s, idx, "ERROR invalid_visitor_id");
            c->closing = true;
            return;
        }
        VisitorRec *v = &s->visitors[id];
        if (v->exists && v->online) {
            (void)send_conn(s, idx, "ERROR visitor_already_online");
            c->closing = true;
            return;
        }
        if (v->exists && v->state == VST_LEFT) {
            (void)send_conn(s, idx, "ALREADY_DONE %d", id);
            c->closing = true;
            return;
        }
        bool is_reconnect = v->exists;
        if (!v->exists) {
            if (s->cfg.total_visitors > 0 && s->registered_visitors >= s->cfg.total_visitors) {
                (void)send_conn(s, idx, "SHUTDOWN quota_reached");
                c->closing = true;
                return;
            }
            *v = (VisitorRec){.exists = true, .state = VST_NEW, .cur_painting = -1, .conn_idx = -1};
            s->registered_visitors++;
        }
        v->online = true;
        v->conn_idx = idx;
        c->role = ROLE_VISITOR;
        c->visitor_id = id;

        char vcsv[256];
        proto_format_csv(vcsv, sizeof(vcsv), s->painting_viewers, s->cfg.num_paintings);
        (void)send_conn(s, idx, "WELCOME VISITOR %d %d %d %d %d %d %d %d %u %d %x %s",
                        id, s->cfg.num_paintings, s->cfg.painting_capacity,
                        s->cfg.view_min_ms, s->cfg.view_max_ms,
                        (int)s->cfg.strategy, (int)s->cfg.when_full,
                        s->cfg.delay_ms, s->cfg.seed, (int)v->state,
                        v->visited_mask, vcsv[0] ? vcsv : "0");

        if (is_reconnect) {
            logger_event(&s->log, "NET", "Переподключён посетитель #%d (%s, state=%d, mask=0x%x)",
                         id, c->peer, (int)v->state, v->visited_mask);
            broadcast_event(s, "VISITOR_RECONNECT",
                            "Посетитель #%d переподключился (состояние=%d, осмотрено=0x%x)",
                            id, (int)v->state, v->visited_mask);
            if (v->state == VST_WAITING_ENTRANCE) {
                if (s->entrance_closed) {
                    reject_visitor(s, id);
                } else {
                    (void)iq_push(&s->entrance_q, id);
                    if (s->watchman_conn >= 0) {
                        (void)send_conn(s, s->watchman_conn, "ARRIVE %d", id);
                    }
                }
            }
            broadcast_snapshot(s);
        } else {
            logger_event(&s->log, "NET", "Подключён посетитель #%d (%s)", id, c->peer);
        }
        return;
    }
    (void)send_conn(s, idx, "ERROR expected_hello");
    c->closing = true;
}

static void handle_watchman_line(Server *s, const char *line) {
    int vid = 0;
    if (sscanf(line, "PERMIT %d", &vid) == 1) {
        if (vid <= 0 || vid >= s->visitors_cap) return;
        VisitorRec *v = &s->visitors[vid];
        if (!v->online || v->state != VST_WAITING_ENTRANCE ||
            s->in_gallery >= s->cfg.gallery_capacity) {
            /* Отменяем устаревшее разрешение (напр., клиент отключился во время пересылки). */
            if (s->watchman_conn >= 0) (void)send_conn(s, s->watchman_conn, "PERMIT_CANCEL %d", vid);
            return;
        }
        iq_remove(&s->entrance_q, vid);
        v->state = VST_PERMITTED;
        s->in_gallery++;
        s->stats.total_admitted++;
        if (s->in_gallery > s->stats.peak_in_gallery) s->stats.peak_in_gallery = s->in_gallery;
        if (s->in_gallery > s->cfg.gallery_capacity) s->stats.invariant_violations++;
        logger_event(&s->log, "NET", "Вахтёр -> PERMIT #%d (в галерее %d/%d)",
                     vid, s->in_gallery, s->cfg.gallery_capacity);
        broadcast_event(s, "PERMIT", "Вахтёр разрешил вход посетителю #%d (занято %d/%d)",
                        vid, s->in_gallery, s->cfg.gallery_capacity);
        (void)send_conn(s, v->conn_idx, "PERMIT");
        return;
    }
    if (sscanf(line, "WAIT_ENTRANCE %d", &vid) == 1) {
        if (vid <= 0 || vid >= s->visitors_cap) return;
        VisitorRec *v = &s->visitors[vid];
        if (!v->online || v->state != VST_WAITING_ENTRANCE) return;
        s->stats.entrance_waits++;
        logger_event(&s->log, "NET", "Вахтёр -> WAIT_ENTRANCE #%d (очередь %d)",
                     vid, s->entrance_q.len);
        broadcast_event(s, "WAIT_ENTRANCE",
                        "Посетитель #%d ожидает у входа (в галерее %d/%d, очередь %d)",
                        vid, s->in_gallery, s->cfg.gallery_capacity, s->entrance_q.len);
        (void)send_conn(s, v->conn_idx, "WAIT_ENTRANCE %d", s->entrance_q.len);
        return;
    }
    if (sscanf(line, "REJECT %d", &vid) == 1) {
        reject_visitor(s, vid);
    }
}

static void handle_visitor_line(Server *s, int idx, const char *line) {
    int vid = s->conns[idx].visitor_id;
    VisitorRec *v = &s->visitors[vid];
    int p = -1, is_sw = 0;

    if (strcmp(line, "ARRIVE") == 0 && v->state == VST_NEW) {
        if (!v->arrived_counted) {
            v->arrived_counted = true;
            s->stats.total_arrived++;
        }
        v->state = VST_WAITING_ENTRANCE;
        logger_event(&s->log, "NET", "Посетитель #%d -> ARRIVE", vid);
        broadcast_event(s, "ARRIVE", "Посетитель #%d прибыл к галерее", vid);
        if (s->entrance_closed) {
            reject_visitor(s, vid);
            return;
        }
        (void)iq_push(&s->entrance_q, vid);
        if (s->watchman_conn >= 0) {
            (void)send_conn(s, s->watchman_conn, "ARRIVE %d", vid);
        } else {
            s->stats.entrance_waits++;
            broadcast_event(s, "WAIT_ENTRANCE",
                            "Посетитель #%d ожидает вахтёра у входа (очередь %d)",
                            vid, s->entrance_q.len);
            (void)send_conn(s, idx, "WAIT_ENTRANCE %d", s->entrance_q.len);
        }
        return;
    }
    if (strcmp(line, "ENTER") == 0 && v->state == VST_PERMITTED) {
        v->state = VST_INSIDE;
        char vcsv[256];
        proto_format_csv(vcsv, sizeof(vcsv), s->painting_viewers, s->cfg.num_paintings);
        logger_event(&s->log, "NET", "Посетитель #%d -> ENTER (внутри %d/%d)",
                     vid, s->in_gallery, s->cfg.gallery_capacity);
        broadcast_event(s, "ENTER", "Посетитель #%d вошёл в галерею (внутри %d/%d)",
                        vid, s->in_gallery, s->cfg.gallery_capacity);
        (void)send_conn(s, idx, "ENTER_OK %s", vcsv[0] ? vcsv : "0");
        return;
    }
    if (sscanf(line, "CHOOSE %d %d", &p, &is_sw) >= 1 && v->state == VST_INSIDE) {
        if (p < 0 || p >= s->cfg.num_paintings || (v->visited_mask & (1u << p))) {
            (void)send_conn(s, idx, "ERROR invalid_painting");
            s->conns[idx].closing = true;
            return;
        }
        if (is_sw) s->stats.painting_switches++;
        broadcast_event(s, "CHOOSE", "Посетитель #%d выбрал картину #%d%s",
                        vid, p, is_sw ? " (временно переключился)" : "");
        if (s->painting_viewers[p] < s->cfg.painting_capacity) {
            start_viewing_painting(s, vid, p);
        } else if (s->cfg.when_full == BUSY_SWITCH) {
            char vcsv[256];
            proto_format_csv(vcsv, sizeof(vcsv), s->painting_viewers, s->cfg.num_paintings);
            (void)send_conn(s, idx, "PAINTING_FULL %d %s", p, vcsv[0] ? vcsv : "0");
        } else {
            enqueue_painting_wait(s, idx, vid, p);
        }
        return;
    }
    if (sscanf(line, "WAIT_PAINTING %d", &p) == 1 && v->state == VST_INSIDE) {
        if (p < 0 || p >= s->cfg.num_paintings || (v->visited_mask & (1u << p))) {
            (void)send_conn(s, idx, "ERROR invalid_painting");
            s->conns[idx].closing = true;
            return;
        }
        if (s->painting_viewers[p] < s->cfg.painting_capacity) {
            start_viewing_painting(s, vid, p);
        } else {
            enqueue_painting_wait(s, idx, vid, p);
        }
        return;
    }
    if (sscanf(line, "END_VIEW %d", &p) == 1 && v->state == VST_VIEWING && v->cur_painting == p) {
        if (v->visited_mask & (1u << p)) s->stats.invariant_violations++;
        v->visited_mask |= (1u << p);
        v->cur_painting = -1;
        v->state = VST_INSIDE;
        if (s->painting_viewers[p] > 0) s->painting_viewers[p]--;
        s->stats.total_views++;

        int done_p = 0;
        for (int k = 0; k < s->cfg.num_paintings; ++k) {
            if (v->visited_mask & (1u << k)) done_p++;
        }
        broadcast_event(s, "END_VIEW", "Посетитель #%d закончил осмотр картины #%d (осмотрено %d/%d)",
                        vid, p, done_p, s->cfg.num_paintings);
        wake_painting_waiter(s, p);

        char vcsv[256];
        proto_format_csv(vcsv, sizeof(vcsv), s->painting_viewers, s->cfg.num_paintings);
        (void)send_conn(s, idx, "END_VIEW_OK %d %s", p, vcsv[0] ? vcsv : "0");
        return;
    }
    if (strcmp(line, "LEAVE") == 0 && v->state == VST_INSIDE) {
        if (v->visited_mask != full_mask(s->cfg.num_paintings)) {
            s->stats.invariant_violations++;
        }
        v->state = VST_LEFT;
        if (s->in_gallery > 0) s->in_gallery--;
        s->stats.total_completed++;
        logger_event(&s->log, "NET", "Посетитель #%d -> LEAVE (внутри %d/%d, всего завершили %d)",
                     vid, s->in_gallery, s->cfg.gallery_capacity, s->stats.total_completed);
        broadcast_event(s, "LEAVE", "Посетитель #%d покинул галерею (внутри %d/%d)",
                        vid, s->in_gallery, s->cfg.gallery_capacity);
        (void)send_conn(s, idx, "LEAVE_OK");
        s->conns[idx].closing = true;
        if (s->watchman_conn >= 0) (void)send_conn(s, s->watchman_conn, "LEFT %d", vid);
        broadcast_snapshot(s);
    }
}

static bool server_is_finished(const Server *s) {
    if (s->entrance_closed) return s->in_gallery == 0 && s->entrance_q.len == 0;
    if (s->cfg.total_visitors <= 0) return false;
    return (s->stats.total_completed + s->stats.total_rejected >= s->cfg.total_visitors) &&
           s->in_gallery == 0 && s->entrance_q.len == 0;
}

/* Рассылает итоги наблюдателям и SHUTDOWN всем подключённым клиентам с ограниченным flush. */
static void shutdown_all_clients(Server *s, const char *stop_reason, const char *code) {
    if (strcmp(code, "signal") == 0) {
        for (int id = 1; id < s->visitors_cap; ++id) {
            if (s->visitors[id].exists && s->visitors[id].arrived_counted &&
                s->visitors[id].state != VST_LEFT) {
                s->stats.total_interrupted++;
            }
        }
    }
    char summary[1536];
    int sn = logger_format_summary(summary, sizeof(summary), &s->cfg, &s->stats,
                                   "TCP сервер", stop_reason);
    if (sn > 0) {
        /* В тихом режиме (-q) итог пишется в файл лога и наблюдателям, не дублируясь в stdout. */
        logger_write_raw(&s->log, "\n", false);
        logger_write_raw(&s->log, summary, false);
        for (int i = 0; i < s->conns_len; ++i) {
            if (s->conns[i].role != ROLE_OBSERVER || s->conns[i].closing) continue;
            char *p = summary;
            while (*p) {
                char *nl = strchr(p, '\n');
                if (nl) *nl = '\0';
                (void)send_conn(s, i, "SUMMARY %s", p);
                if (!nl) break;
                *nl = '\n';
                p = nl + 1;
            }
        }
    }

    for (int i = 0; i < s->conns_len; ++i) {
        if (!s->conns[i].closing) (void)send_conn(s, i, "SHUTDOWN %s", code);
    }

    /* Ограниченный по времени flush защищает от зависания на замороженных (SIGSTOP) клиентах. */
    int64_t deadline = monotonic_ms() + PROTO_SHUTDOWN_FLUSH_MS;
    while (monotonic_ms() < deadline) {
        int pending = 0;
        struct pollfd *pfds = (s->conns_len > 0)
            ? (struct pollfd *)calloc((size_t)s->conns_len, sizeof(struct pollfd)) : NULL;
        if (!pfds) break;
        for (int i = 0; i < s->conns_len; ++i) {
            if (s->conns[i].out.len > 0) {
                pfds[i] = (struct pollfd){.fd = s->conns[i].fd, .events = POLLOUT};
                pending++;
            } else {
                pfds[i] = (struct pollfd){.fd = -1};
            }
        }
        if (pending == 0) { free(pfds); break; }
        int rem = (int)(deadline - monotonic_ms());
        int rc = poll(pfds, (nfds_t)s->conns_len, rem > 0 ? rem : 1);
        int64_t now = monotonic_ms();
        if (rc > 0) {
            for (int i = 0; i < s->conns_len; ++i) {
                if (pfds[i].revents & (POLLOUT | POLLERR | POLLHUP)) {
                    (void)net_outbuf_flush(&s->conns[i].out, s->conns[i].fd, now);
                }
            }
        }
        free(pfds);
        if (rc <= 0) break;
    }

    while (s->conns_len > 0) {
        close(s->conns[s->conns_len - 1].fd);
        net_outbuf_free(&s->conns[s->conns_len - 1].out);
        s->conns_len--;
    }
}

static void accept_pending(Server *s) {
    for (;;) {
        char peer[48];
        int fd = net_accept_client(s->listen_fd, peer, sizeof(peer));
        if (fd < 0) break;
        if (s->conns_len == s->conns_cap) {
            int ncap = (s->conns_cap == 0) ? 64 : s->conns_cap * 2;
            Conn *nc = (Conn *)realloc(s->conns, (size_t)ncap * sizeof(Conn));
            if (!nc) { close(fd); continue; }
            s->conns = nc;
            s->conns_cap = ncap;
        }
        Conn *c = &s->conns[s->conns_len];
        *c = (Conn){.fd = fd, .role = ROLE_UNKNOWN, .connected_ms = monotonic_ms()};
        snprintf(c->peer, sizeof(c->peer), "%s", peer);
        if (!net_outbuf_init(&c->out, NET_OUTBUF_CAP)) { close(fd); continue; }
        s->conns_len++;
    }
}

static void handle_stdin_cmd(Server *s) {
    char buf[128];
    ssize_t n = read(STDIN_FILENO, buf, sizeof(buf) - 1);
    if (n <= 0) return;
    buf[n] = '\0';
    if (buf[0] == 'q') {
        g_stop = 1;
    } else if (buf[0] == 'c') {
        g_close_entrance = 1;
    } else if (buf[0] == 's') {
        logger_event(&s->log, "STATUS",
                     "внутри=%d/%d, очередь=%d, вахтёр=%s, наблюдателей=%d, завершили=%d, осмотров=%d",
                     s->in_gallery, s->cfg.gallery_capacity, s->entrance_q.len,
                     (s->watchman_conn >= 0) ? "online" : "offline",
                     s->observer_count, s->stats.total_completed, s->stats.total_views);
    }
}

int main(int argc, char **argv) {
    Server s = {.listen_fd = -1, .watchman_conn = -1, .next_visitor_id = 1};
    if (!config_parse_args(&s.cfg, argc, argv)) return 1;
    if (s.cfg.show_help) { config_print_help(argv[0]); return 0; }

    net_ignore_sigpipe();
    install_signal_handler(SIGINT, on_stop_signal);
    install_signal_handler(SIGTERM, on_stop_signal);
    install_signal_handler(SIGUSR1, on_close_signal);

    s.start_ms = monotonic_ms();
    if (!logger_init(&s.log, s.cfg.log_path, s.cfg.quiet, true, s.start_ms)) return 1;
    s.listen_fd = net_listen(s.cfg.host, s.cfg.port, 128);
    if (s.listen_fd < 0) { logger_close(&s.log); return 1; }

    logger_event(&s.log, "NET", "Сервер слушает %s:%d (вместимость=%d, картин=%d, мест=%d, план=%d)",
                 s.cfg.host, s.cfg.port, s.cfg.gallery_capacity, s.cfg.num_paintings,
                 s.cfg.painting_capacity, s.cfg.total_visitors);

    bool use_stdin = (isatty(STDIN_FILENO) == 1);
    while (!g_stop && !server_is_finished(&s)) {
        if (g_close_entrance) {
            g_close_entrance = 0;
            close_entrance(&s, "SIGUSR1/консоль");
            if (server_is_finished(&s)) break;
        }

        int polled_conns = s.conns_len;
        int base = use_stdin ? 2 : 1;
        nfds_t nfds = (nfds_t)(base + polled_conns);
        struct pollfd *pfds = (struct pollfd *)calloc(nfds, sizeof(struct pollfd));
        if (!pfds) break;
        pfds[0] = (struct pollfd){.fd = s.listen_fd, .events = POLLIN};
        if (use_stdin) pfds[1] = (struct pollfd){.fd = STDIN_FILENO, .events = POLLIN};
        for (int i = 0; i < polled_conns; ++i) {
            short ev = POLLIN;
            if (s.conns[i].out.len > 0) ev |= POLLOUT;
            pfds[base + i] = (struct pollfd){.fd = s.conns[i].fd, .events = ev};
        }

        int rc = poll(pfds, nfds, 200);
        if (rc < 0 && errno != EINTR) { free(pfds); break; }

        if (rc > 0) {
            int64_t now = monotonic_ms();
            for (int i = 0; i < polled_conns; ++i) {
                short rev = pfds[base + i].revents;
                if (rev & POLLOUT) {
                    if (net_outbuf_flush(&s.conns[i].out, s.conns[i].fd, now) < 0) {
                        s.conns[i].out.len = 0;
                        s.conns[i].closing = true;
                    }
                }
                if ((rev & POLLIN) && !s.conns[i].closing) {
                    NetReadStatus st = net_inbuf_read_once(&s.conns[i].in, s.conns[i].fd);
                    if (st == NET_READ_EOF || st == NET_READ_ERR) {
                        s.conns[i].out.len = 0;
                        s.conns[i].closing = true;
                    } else if (st == NET_READ_OK) {
                        char line[PROTO_MAX_LINE];
                        int pop = 0;
                        while (!s.conns[i].closing &&
                               (pop = net_inbuf_pop_line(&s.conns[i].in, line, sizeof(line))) > 0) {
                            if (s.conns[i].role == ROLE_UNKNOWN) handle_hello(&s, i, line);
                            else if (s.conns[i].role == ROLE_WATCHMAN) handle_watchman_line(&s, line);
                            else if (s.conns[i].role == ROLE_VISITOR) handle_visitor_line(&s, i, line);
                        }
                        if (pop < 0) {
                            s.conns[i].out.len = 0;
                            s.conns[i].closing = true;
                        }
                    }
                }
                if (rev & (POLLERR | POLLHUP | POLLNVAL)) {
                    if (s.conns[i].in.len == 0) {
                        s.conns[i].out.len = 0;
                        s.conns[i].closing = true;
                    }
                }
            }
            if (pfds[0].revents & POLLIN) accept_pending(&s);
            if (use_stdin && (pfds[1].revents & POLLIN)) handle_stdin_cmd(&s);
        }
        free(pfds);

        /* Проверка таймаутов HELLO, застрявших буферов вывода и удаление закрытых сокетов. */
        int64_t now = monotonic_ms();
        for (int i = s.conns_len - 1; i >= 0; --i) {
            const char *why = NULL;
            if (s.conns[i].closing && s.conns[i].out.len == 0) why = "закрыто";
            else if (s.conns[i].role == ROLE_UNKNOWN &&
                     now - s.conns[i].connected_ms > PROTO_HANDSHAKE_MS) why = "таймаут HELLO";
            else if (s.conns[i].out.len > 0 && s.conns[i].out.stall_since_ms > 0 &&
                     now - s.conns[i].out.stall_since_ms > PROTO_STALL_MS) why = "медленный клиент";
            if (why) drop_conn(&s, i, why);
        }
    }

    const char *reason = g_stop ? "прерывание по сигналу SIGINT/SIGTERM"
                       : (s.entrance_closed ? "вход закрыт, все посетители вышли"
                                            : "все посетители завершили осмотр");
    const char *code = g_stop ? "signal" : (s.entrance_closed ? "closed" : "completed");
    shutdown_all_clients(&s, reason, code);

    close(s.listen_fd);
    iq_free(&s.entrance_q);
    for (int i = 0; i < GALLERY_MAX_PAINTINGS; ++i) iq_free(&s.painting_q[i]);
    free(s.conns);
    free(s.visitors);
    logger_close(&s.log);
    return 0;
}
