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

typedef enum SessionRole {
    SROLE_NONE = 0,
    SROLE_WATCHMAN,
    SROLE_OBSERVER,
    SROLE_VISITOR
} SessionRole;

/* Транспортное состояние одной логической UDP-сессии (отделено от сокета). */
typedef struct UdpSession {
    bool online;
    uint32_t sess;
    struct sockaddr_in peer;
    char peer_str[48];
    int64_t last_seen_ms;
    uint32_t last_req_seq;
    char last_rep[PROTO_MAX_PACKET];
    PushQueue push_q;
} UdpSession;

typedef struct ObserverSlot {
    UdpSession net;
    uint32_t next_obs_seq;
} ObserverSlot;

/* Состояние посетителя переживает потерю UDP-сессии и переподключение с новым session_id. */
typedef struct VisitorRec {
    bool exists;
    VisitorState state;
    uint32_t visited_mask;
    int cur_painting;
    bool arrived_counted;
    UdpSession net;
} VisitorRec;

typedef struct Server {
    GalleryConfig cfg;
    GalleryLogger log;
    GalleryStats stats;
    int fd;
    int64_t start_ms;

    UdpSession watchman;
    ObserverSlot observers[PROTO_MAX_OBSERVERS];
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

    uint64_t dup_reqs;
    uint64_t push_retries;
} Server;

static bool sess_matches(const UdpSession *u, uint32_t sess, const struct sockaddr_in *from) {
    return u->sess != 0 && u->sess == sess && udp_same_addr(&u->peer, from);
}

static void sess_bind(UdpSession *u, uint32_t sess, const struct sockaddr_in *from, int64_t now) {
    u->online = true;
    u->sess = sess;
    u->peer = *from;
    udp_format_addr(from, u->peer_str, sizeof(u->peer_str));
    u->last_seen_ms = now;
    u->last_req_seq = 0;
    u->last_rep[0] = '\0';
    pushq_reset(&u->push_q, true);
}

static void sess_reply(const Server *s, UdpSession *u, uint32_t seq, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(u->last_rep, sizeof(u->last_rep), fmt, ap);
    va_end(ap);
    u->last_req_seq = seq;
    (void)udp_send_packet(s->fd, &u->peer, "REP %08x %u %s", u->sess, seq, u->last_rep);
}

static void sess_resend_last(const Server *s, const UdpSession *u) {
    (void)udp_send_packet(s->fd, &u->peer, "REP %08x %u %s",
                          u->sess, u->last_req_seq, u->last_rep);
}

static void sess_push(const Server *s, UdpSession *u, int64_t now, const char *fmt, ...) {
    if (!u->online) return;
    char msg[PROTO_MAX_PACKET - 64];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    (void)pushq_enqueue(&u->push_q, s->fd, &u->peer, u->sess, now, "%s", msg);
}

static UdpSession *find_online_session(Server *s, uint32_t sess, const struct sockaddr_in *from,
                                       SessionRole *role_out, int *idx_out) {
    if (s->watchman.online && sess_matches(&s->watchman, sess, from)) {
        if (role_out) *role_out = SROLE_WATCHMAN;
        if (idx_out) *idx_out = 0;
        return &s->watchman;
    }
    for (int i = 0; i < PROTO_MAX_OBSERVERS; ++i) {
        if (s->observers[i].net.online && sess_matches(&s->observers[i].net, sess, from)) {
            if (role_out) *role_out = SROLE_OBSERVER;
            if (idx_out) *idx_out = i;
            return &s->observers[i].net;
        }
    }
    for (int id = 1; id < s->visitors_cap; ++id) {
        if (s->visitors[id].exists && s->visitors[id].net.online &&
            sess_matches(&s->visitors[id].net, sess, from)) {
            if (role_out) *role_out = SROLE_VISITOR;
            if (idx_out) *idx_out = id;
            return &s->visitors[id].net;
        }
    }
    return NULL;
}

static bool ensure_visitor_slot(Server *s, int id) {
    if (id <= 0 || id > GALLERY_MAX_VISITORS) return false;
    if (id < s->visitors_cap) return true;
    int ncap = (s->visitors_cap == 0) ? 64 : s->visitors_cap;
    while (ncap <= id) ncap *= 2;
    VisitorRec *nv = (VisitorRec *)realloc(s->visitors, (size_t)ncap * sizeof(VisitorRec));
    if (!nv) return false;
    for (int i = s->visitors_cap; i < ncap; ++i) nv[i] = (VisitorRec){.cur_painting = -1};
    s->visitors = nv;
    s->visitors_cap = ncap;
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
             s->entrance_closed ? 1 : 0, s->watchman.online ? 1 : 0,
             s->stats.total_arrived, s->stats.total_completed, s->stats.total_views,
             s->cfg.num_paintings, s->cfg.painting_capacity, vcsv[0] ? vcsv : "0");
}

static void broadcast_snapshot(Server *s) {
    if (s->observer_count == 0) return;
    char snap[PROTO_MAX_PACKET - 64];
    format_snapshot(s, snap, sizeof(snap));
    for (int i = 0; i < PROTO_MAX_OBSERVERS; ++i) {
        if (!s->observers[i].net.online) continue;
        uint32_t oseq = ++s->observers[i].next_obs_seq;
        (void)udp_send_packet(s->fd, &s->observers[i].net.peer,
                              "OBS %08x %u %s", s->observers[i].net.sess, oseq, snap);
    }
    s->events_since_snap = 0;
}

/* Рассылает интегрированные события модели ТОЛЬКО наблюдателям (уровни 6-8 vs 4-5). */
static void broadcast_event(Server *s, const char *tag, const char *fmt, ...) {
    if (s->observer_count == 0) return;
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    int64_t rel = monotonic_ms() - s->start_ms;
    if (rel < 0) rel = 0;
    for (int i = 0; i < PROTO_MAX_OBSERVERS; ++i) {
        if (!s->observers[i].net.online) continue;
        uint32_t oseq = ++s->observers[i].next_obs_seq;
        (void)udp_send_packet(s->fd, &s->observers[i].net.peer,
                              "OBS %08x %u EVENT %ld %s %s",
                              s->observers[i].net.sess, oseq, (long)rel, tag, msg);
    }
    if (++s->events_since_snap >= 6) broadcast_snapshot(s);
}

static void send_watchman_sync(Server *s, int64_t now) {
    if (!s->watchman.online) return;
    sess_push(s, &s->watchman, now, "SYNC %d %d %d",
              s->in_gallery, s->cfg.gallery_capacity, s->entrance_closed ? 1 : 0);
    /* Передаём очередь входа компактными пачками по 24 ID, не превышая MTU датаграммы. */
    for (int pos = 0; pos < s->entrance_q.len; pos += 24) {
        int chunk = (s->entrance_q.len - pos > 24) ? 24 : (s->entrance_q.len - pos);
        char qcsv[256];
        proto_format_csv(qcsv, sizeof(qcsv), s->entrance_q.items + pos, chunk);
        sess_push(s, &s->watchman, now, "QUEUE %s", qcsv);
    }
    sess_push(s, &s->watchman, now, "ADMIT");
}

static void apply_start_view(Server *s, int vid, int p) {
    VisitorRec *v = &s->visitors[vid];
    v->state = VST_VIEWING;
    v->cur_painting = p;
    s->painting_viewers[p]++;
    if (s->painting_viewers[p] > s->stats.peak_painting_viewers[p]) {
        s->stats.peak_painting_viewers[p] = s->painting_viewers[p];
    }
    if (s->painting_viewers[p] > s->cfg.painting_capacity) s->stats.invariant_violations++;
    broadcast_event(s, "START_VIEW", "Посетитель #%d начал осмотр картины #%d (зрителей %d/%d)",
                    vid, p, s->painting_viewers[p], s->cfg.painting_capacity);
}

static void wake_painting_waiter(Server *s, int p, int64_t now) {
    while (s->painting_viewers[p] < s->cfg.painting_capacity && s->painting_q[p].len > 0) {
        int next_id = iq_pop(&s->painting_q[p]);
        if (next_id <= 0 || next_id >= s->visitors_cap) continue;
        VisitorRec *nv = &s->visitors[next_id];
        if (!nv->net.online || nv->state != VST_WAITING_PAINTING) continue;
        apply_start_view(s, next_id, p);
        sess_push(s, &nv->net, now, "START_VIEW %d %d", p, s->painting_viewers[p]);
    }
}

static void enqueue_painting_wait(Server *s, int vid, int p) {
    VisitorRec *v = &s->visitors[vid];
    v->state = VST_WAITING_PAINTING;
    v->cur_painting = p;
    (void)iq_push(&s->painting_q[p], vid);
    s->stats.painting_waits++;
    broadcast_event(s, "WAIT_PAINTING",
                    "Посетитель #%d ожидает место у картины #%d (зрителей %d/%d)",
                    vid, p, s->painting_viewers[p], s->cfg.painting_capacity);
}

static void reject_visitor_async(Server *s, int vid, int64_t now) {
    if (vid <= 0 || vid >= s->visitors_cap) return;
    VisitorRec *v = &s->visitors[vid];
    if (v->state == VST_LEFT) return;
    iq_remove(&s->entrance_q, vid);
    v->state = VST_LEFT;
    s->stats.total_rejected++;
    broadcast_event(s, "REJECT", "Посетитель #%d не вошёл (вход закрыт)", vid);
    sess_push(s, &v->net, now, "REJECT");
}

static void close_entrance(Server *s, const char *reason, int64_t now) {
    if (s->entrance_closed) return;
    s->entrance_closed = true;
    logger_event(&s->log, "NET", "Вход закрыт (%s), внутри=%d, в очереди=%d",
                 reason, s->in_gallery, s->entrance_q.len);
    broadcast_event(s, "ENTRANCE_CLOSED", "Вход в галерею закрыт (%s)", reason);
    sess_push(s, &s->watchman, now, "CLOSE_ENTRANCE");
    while (s->entrance_q.len > 0) reject_visitor_async(s, iq_pop(&s->entrance_q), now);
    for (int id = 1; id < s->visitors_cap; ++id) {
        if (s->visitors[id].exists && s->visitors[id].state == VST_WAITING_ENTRANCE) {
            reject_visitor_async(s, id, now);
        }
    }
    broadcast_snapshot(s);
}

static void drop_watchman(Server *s, const char *reason) {
    if (!s->watchman.online) return;
    s->watchman.online = false;
    pushq_reset(&s->watchman.push_q, false);
    logger_event(&s->log, "NET", "Отключился вахтёр (%s, %s)", s->watchman.peer_str, reason);
    broadcast_event(s, "WATCHMAN_OFFLINE", "Вахтёр отключился — сервер продолжает работу");
    broadcast_snapshot(s);
}

static void drop_observer(Server *s, int slot, const char *reason) {
    if (slot < 0 || slot >= PROTO_MAX_OBSERVERS || !s->observers[slot].net.online) return;
    s->observers[slot].net.online = false;
    pushq_reset(&s->observers[slot].net.push_q, false);
    if (s->observer_count > 0) s->observer_count--;
    logger_event(&s->log, "NET", "Отключился наблюдатель (%s, %s; осталось %d)",
                 s->observers[slot].net.peer_str, reason, s->observer_count);
}

static void drop_visitor(Server *s, int vid, const char *reason, int64_t now) {
    if (vid <= 0 || vid >= s->visitors_cap || !s->visitors[vid].net.online) return;
    VisitorRec *v = &s->visitors[vid];
    v->net.online = false;
    pushq_reset(&v->net.push_q, false);

    if (v->state == VST_WAITING_ENTRANCE) {
        iq_remove(&s->entrance_q, vid);
        sess_push(s, &s->watchman, now, "OFFLINE %d", vid);
        logger_event(&s->log, "NET", "Отключился посетитель #%d в очереди у входа (%s)", vid, reason);
        broadcast_event(s, "VISITOR_OFFLINE",
                        "Посетитель #%d отключился у входа (ждёт переподключения)", vid);
    } else if (v->state == VST_VIEWING && v->cur_painting >= 0) {
        int p = v->cur_painting;
        if (s->painting_viewers[p] > 0) s->painting_viewers[p]--;
        v->cur_painting = -1;
        v->state = VST_INSIDE;
        logger_event(&s->log, "NET", "Отключился посетитель #%d у картины #%d — прогресс сохранён (%s)",
                     vid, p, reason);
        broadcast_event(s, "VISITOR_OFFLINE",
                        "Посетитель #%d отключился у картины #%d (место освобождено, прогресс сохранён)",
                        vid, p);
        wake_painting_waiter(s, p, now);
        broadcast_snapshot(s);
    } else if (v->state == VST_WAITING_PAINTING && v->cur_painting >= 0) {
        iq_remove(&s->painting_q[v->cur_painting], vid);
        v->cur_painting = -1;
        v->state = VST_INSIDE;
        logger_event(&s->log, "NET", "Отключился посетитель #%d в очереди у картины (%s)", vid, reason);
        broadcast_event(s, "VISITOR_OFFLINE",
                        "Посетитель #%d отключился в зале (прогресс сохранён)", vid);
    } else if (v->state == VST_PERMITTED || v->state == VST_INSIDE) {
        logger_event(&s->log, "NET", "Отключился посетитель #%d внутри галереи (%s)", vid, reason);
        broadcast_event(s, "VISITOR_OFFLINE",
                        "Посетитель #%d отключился в зале (прогресс сохранён)", vid);
    }
}

static void handle_hello(Server *s, uint32_t sess, uint32_t seq, const char *cmd,
                         const struct sockaddr_in *from, int64_t now) {
    if (seq != 1) {
        (void)udp_send_packet(s->fd, from, "REP %08x %u ERROR invalid_hello_seq", sess, seq);
        return;
    }
    /* Повторный HELLO той же сессии (при потере WELCOME) получает кэшированный ответ. */
    UdpSession *dup = find_online_session(s, sess, from, NULL, NULL);
    if (dup && dup->last_req_seq == 1) {
        s->dup_reqs++;
        dup->last_seen_ms = now;
        sess_resend_last(s, dup);
        return;
    }

    if (strcmp(cmd, "HELLO WATCHMAN") == 0) {
        if (s->watchman.online) {
            (void)udp_send_packet(s->fd, from, "REP %08x 1 ERROR watchman_already_connected", sess);
            return;
        }
        sess_bind(&s->watchman, sess, from, now);
        logger_event(&s->log, "NET", "Подключён вахтёр (%s, sess=%08x)", s->watchman.peer_str, sess);
        sess_reply(s, &s->watchman, 1, "WELCOME WATCHMAN %d %d %d %d",
                   s->cfg.gallery_capacity, s->cfg.num_paintings,
                   s->cfg.total_visitors, s->cfg.delay_ms);
        send_watchman_sync(s, now);
        broadcast_event(s, "WATCHMAN_ONLINE", "Вахтёр подключён к UDP-серверу");
        broadcast_snapshot(s);
        return;
    }

    if (strcmp(cmd, "HELLO OBSERVER") == 0) {
        int slot = -1;
        for (int i = 0; i < PROTO_MAX_OBSERVERS; ++i) {
            if (!s->observers[i].net.online) { slot = i; break; }
        }
        if (slot < 0) {
            (void)udp_send_packet(s->fd, from, "REP %08x 1 ERROR observer_limit_reached", sess);
            return;
        }
        sess_bind(&s->observers[slot].net, sess, from, now);
        s->observers[slot].next_obs_seq = 0;
        s->observer_count++;
        logger_event(&s->log, "NET", "Подключён наблюдатель #%d (%s, sess=%08x)",
                     s->observer_count, s->observers[slot].net.peer_str, sess);
        sess_reply(s, &s->observers[slot].net, 1, "WELCOME OBSERVER");
        char snap[PROTO_MAX_PACKET - 64];
        format_snapshot(s, snap, sizeof(snap));
        sess_push(s, &s->observers[slot].net, now, "%s", snap);
        return;
    }

    int req_id = -1;
    if (sscanf(cmd, "HELLO VISITOR %d", &req_id) == 1 && req_id >= 0) {
        int id = req_id;
        if (id == 0) {
            while (s->next_visitor_id <= GALLERY_MAX_VISITORS &&
                   s->next_visitor_id < s->visitors_cap &&
                   s->visitors[s->next_visitor_id].exists) {
                s->next_visitor_id++;
            }
            if (s->cfg.total_visitors > 0 && s->next_visitor_id > s->cfg.total_visitors) {
                (void)udp_send_packet(s->fd, from, "REP %08x 1 SHUTDOWN quota_reached", sess);
                return;
            }
            id = s->next_visitor_id++;
        }
        if (!ensure_visitor_slot(s, id)) {
            (void)udp_send_packet(s->fd, from, "REP %08x 1 ERROR invalid_visitor_id", sess);
            return;
        }
        VisitorRec *v = &s->visitors[id];
        if (v->exists && v->state == VST_LEFT) {
            (void)udp_send_packet(s->fd, from, "REP %08x 1 ALREADY_DONE %d", sess, id);
            return;
        }
        if (v->exists && v->net.online) {
            (void)udp_send_packet(s->fd, from, "REP %08x 1 ERROR visitor_already_online", sess);
            return;
        }
        bool is_reconnect = v->exists;
        if (!v->exists) {
            if (s->cfg.total_visitors > 0 && s->registered_visitors >= s->cfg.total_visitors) {
                (void)udp_send_packet(s->fd, from, "REP %08x 1 SHUTDOWN quota_reached", sess);
                return;
            }
            v->exists = true;
            v->state = VST_NEW;
            v->cur_painting = -1;
            s->registered_visitors++;
        }
        sess_bind(&v->net, sess, from, now);

        char vcsv[256];
        proto_format_csv(vcsv, sizeof(vcsv), s->painting_viewers, s->cfg.num_paintings);
        sess_reply(s, &v->net, 1, "WELCOME VISITOR %d %d %d %d %d %d %d %d %u %d %x %s",
                   id, s->cfg.num_paintings, s->cfg.painting_capacity,
                   s->cfg.view_min_ms, s->cfg.view_max_ms,
                   (int)s->cfg.strategy, (int)s->cfg.when_full,
                   s->cfg.delay_ms, s->cfg.seed, (int)v->state,
                   v->visited_mask, vcsv[0] ? vcsv : "0");

        if (is_reconnect) {
            logger_event(&s->log, "NET", "Переподключён посетитель #%d (%s, state=%d, mask=0x%x)",
                         id, v->net.peer_str, (int)v->state, v->visited_mask);
            broadcast_event(s, "VISITOR_RECONNECT",
                            "Посетитель #%d переподключился (состояние=%d, осмотрено=0x%x)",
                            id, (int)v->state, v->visited_mask);
            if (v->state == VST_WAITING_ENTRANCE) {
                if (s->entrance_closed) {
                    reject_visitor_async(s, id, now);
                } else {
                    (void)iq_push(&s->entrance_q, id);
                    if (s->watchman.online) sess_push(s, &s->watchman, now, "ARRIVE %d", id);
                    else sess_push(s, &v->net, now, "WAIT_ENTRANCE %d", s->entrance_q.len);
                }
            }
            broadcast_snapshot(s);
        } else {
            logger_event(&s->log, "NET", "Подключён посетитель #%d (%s, sess=%08x)",
                         id, v->net.peer_str, sess);
        }
        return;
    }

    (void)udp_send_packet(s->fd, from, "REP %08x %u ERROR expected_hello", sess, seq);
}

static void handle_watchman_req(Server *s, uint32_t seq, const char *cmd, int64_t now) {
    int vid = 0;
    if (sscanf(cmd, "PERMIT %d", &vid) == 1) {
        if (vid <= 0 || vid >= s->visitors_cap || s->entrance_closed ||
            !s->visitors[vid].net.online || s->visitors[vid].state != VST_WAITING_ENTRANCE ||
            s->in_gallery >= s->cfg.gallery_capacity) {
            sess_reply(s, &s->watchman, seq, "PERMIT_CANCEL");
            return;
        }
        VisitorRec *v = &s->visitors[vid];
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
        sess_reply(s, &s->watchman, seq, "PERMIT_OK");
        sess_push(s, &v->net, now, "PERMIT");
        return;
    }
    if (sscanf(cmd, "WAIT_ENTRANCE %d", &vid) == 1) {
        if (vid > 0 && vid < s->visitors_cap) {
            VisitorRec *v = &s->visitors[vid];
            if (v->net.online && v->state == VST_WAITING_ENTRANCE) {
                s->stats.entrance_waits++;
                logger_event(&s->log, "NET", "Вахтёр -> WAIT_ENTRANCE #%d (очередь %d)",
                             vid, s->entrance_q.len);
                broadcast_event(s, "WAIT_ENTRANCE",
                                "Посетитель #%d ожидает у входа (в галерее %d/%d, очередь %d)",
                                vid, s->in_gallery, s->cfg.gallery_capacity, s->entrance_q.len);
                sess_push(s, &v->net, now, "WAIT_ENTRANCE %d", s->entrance_q.len);
            }
        }
        sess_reply(s, &s->watchman, seq, "OK");
        return;
    }
    if (sscanf(cmd, "REJECT %d", &vid) == 1) {
        reject_visitor_async(s, vid, now);
        sess_reply(s, &s->watchman, seq, "OK");
        return;
    }
    sess_reply(s, &s->watchman, seq, "ERROR unknown_watchman_cmd");
}

static void handle_visitor_req(Server *s, int vid, uint32_t seq, const char *cmd, int64_t now) {
    VisitorRec *v = &s->visitors[vid];
    int p = -1, is_sw = 0;

    if (strcmp(cmd, "ARRIVE") == 0 && v->state == VST_NEW) {
        if (!v->arrived_counted) {
            v->arrived_counted = true;
            s->stats.total_arrived++;
        }
        logger_event(&s->log, "NET", "Посетитель #%d -> ARRIVE", vid);
        broadcast_event(s, "ARRIVE", "Посетитель #%d прибыл к галерее", vid);
        if (s->entrance_closed) {
            v->state = VST_LEFT;
            v->net.online = false;
            s->stats.total_rejected++;
            broadcast_event(s, "REJECT", "Посетитель #%d не вошёл (вход закрыт)", vid);
            sess_reply(s, &v->net, seq, "REJECT");
            return;
        }
        v->state = VST_WAITING_ENTRANCE;
        (void)iq_push(&s->entrance_q, vid);
        sess_reply(s, &v->net, seq, "ARRIVE_OK");
        if (s->watchman.online) {
            sess_push(s, &s->watchman, now, "ARRIVE %d", vid);
        } else {
            s->stats.entrance_waits++;
            broadcast_event(s, "WAIT_ENTRANCE",
                            "Посетитель #%d ожидает вахтёра у входа (очередь %d)",
                            vid, s->entrance_q.len);
            sess_push(s, &v->net, now, "WAIT_ENTRANCE %d", s->entrance_q.len);
        }
        return;
    }

    if (strcmp(cmd, "ENTER") == 0 && v->state == VST_PERMITTED) {
        v->state = VST_INSIDE;
        char vcsv[256];
        proto_format_csv(vcsv, sizeof(vcsv), s->painting_viewers, s->cfg.num_paintings);
        logger_event(&s->log, "NET", "Посетитель #%d -> ENTER (внутри %d/%d)",
                     vid, s->in_gallery, s->cfg.gallery_capacity);
        broadcast_event(s, "ENTER", "Посетитель #%d вошёл в галерею (внутри %d/%d)",
                        vid, s->in_gallery, s->cfg.gallery_capacity);
        sess_reply(s, &v->net, seq, "ENTER_OK %s", vcsv[0] ? vcsv : "0");
        return;
    }

    if (sscanf(cmd, "CHOOSE %d %d", &p, &is_sw) >= 1 && v->state == VST_INSIDE) {
        if (p < 0 || p >= s->cfg.num_paintings || (v->visited_mask & (1u << p))) {
            sess_reply(s, &v->net, seq, "ERROR invalid_painting");
            return;
        }
        if (is_sw) s->stats.painting_switches++;
        broadcast_event(s, "CHOOSE", "Посетитель #%d выбрал картину #%d%s",
                        vid, p, is_sw ? " (временно переключился)" : "");
        if (s->painting_viewers[p] < s->cfg.painting_capacity) {
            apply_start_view(s, vid, p);
            sess_reply(s, &v->net, seq, "START_VIEW %d %d", p, s->painting_viewers[p]);
        } else if (s->cfg.when_full == BUSY_SWITCH) {
            char vcsv[256];
            proto_format_csv(vcsv, sizeof(vcsv), s->painting_viewers, s->cfg.num_paintings);
            sess_reply(s, &v->net, seq, "PAINTING_FULL %d %s", p, vcsv[0] ? vcsv : "0");
        } else {
            enqueue_painting_wait(s, vid, p);
            sess_reply(s, &v->net, seq, "WAIT_PAINTING %d", p);
        }
        return;
    }

    if (sscanf(cmd, "WAIT_PAINTING %d", &p) == 1 && v->state == VST_INSIDE) {
        if (p < 0 || p >= s->cfg.num_paintings || (v->visited_mask & (1u << p))) {
            sess_reply(s, &v->net, seq, "ERROR invalid_painting");
            return;
        }
        if (s->painting_viewers[p] < s->cfg.painting_capacity) {
            apply_start_view(s, vid, p);
            sess_reply(s, &v->net, seq, "START_VIEW %d %d", p, s->painting_viewers[p]);
        } else {
            enqueue_painting_wait(s, vid, p);
            sess_reply(s, &v->net, seq, "WAIT_PAINTING %d", p);
        }
        return;
    }

    if (sscanf(cmd, "END_VIEW %d", &p) == 1 && v->state == VST_VIEWING && v->cur_painting == p) {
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
        wake_painting_waiter(s, p, now);

        char vcsv[256];
        proto_format_csv(vcsv, sizeof(vcsv), s->painting_viewers, s->cfg.num_paintings);
        sess_reply(s, &v->net, seq, "END_VIEW_OK %d %s", p, vcsv[0] ? vcsv : "0");
        return;
    }

    if (strcmp(cmd, "LEAVE") == 0 && v->state == VST_INSIDE) {
        if (v->visited_mask != full_mask(s->cfg.num_paintings)) s->stats.invariant_violations++;
        v->state = VST_LEFT;
        v->net.online = false;
        pushq_reset(&v->net.push_q, false);
        if (s->in_gallery > 0) s->in_gallery--;
        s->stats.total_completed++;
        logger_event(&s->log, "NET", "Посетитель #%d -> LEAVE (внутри %d/%d, всего завершили %d)",
                     vid, s->in_gallery, s->cfg.gallery_capacity, s->stats.total_completed);
        broadcast_event(s, "LEAVE", "Посетитель #%d покинул галерею (внутри %d/%d)",
                        vid, s->in_gallery, s->cfg.gallery_capacity);
        sess_reply(s, &v->net, seq, "LEAVE_OK");
        sess_push(s, &s->watchman, now, "LEFT %d", vid);
        broadcast_snapshot(s);
        return;
    }

    sess_reply(s, &v->net, seq, "ERROR invalid_state_or_cmd");
}

static void handle_datagram(Server *s, const char *pkt, const struct sockaddr_in *from, int64_t now) {
    unsigned int sess = 0, seq = 0;
    int off = 0, idx = 0;
    SessionRole role = SROLE_NONE;

    if (sscanf(pkt, "PING %x", &sess) == 1) {
        UdpSession *u = find_online_session(s, sess, from, NULL, NULL);
        if (u) {
            u->last_seen_ms = now;
            (void)udp_send_packet(s->fd, from, "PONG %08x", sess);
        }
        return;
    }

    if (sscanf(pkt, "BYE %x", &sess) == 1) {
        (void)udp_send_packet(s->fd, from, "BYE_ACK %08x", sess);
        if (find_online_session(s, sess, from, &role, &idx)) {
            if (role == SROLE_WATCHMAN) drop_watchman(s, "BYE");
            else if (role == SROLE_OBSERVER) drop_observer(s, idx, "BYE");
            else if (role == SROLE_VISITOR) drop_visitor(s, idx, "BYE", now);
        }
        return;
    }

    if (sscanf(pkt, "ACK %x %u", &sess, &seq) == 2) {
        UdpSession *u = find_online_session(s, sess, from, &role, &idx);
        if (u) {
            u->last_seen_ms = now;
            if (pushq_on_ack(&u->push_q, s->fd, &u->peer, sess, seq, now) &&
                role == SROLE_VISITOR && s->visitors[idx].state == VST_LEFT &&
                u->push_q.len == 0) {
                u->online = false;
            }
        }
        return;
    }

    if (sscanf(pkt, "REQ %x %u%n", &sess, &seq, &off) == 2 && off > 0 && sess != 0) {
        const char *cmd = pkt + off;
        if (*cmd == ' ') ++cmd;
        if (strncmp(cmd, "HELLO ", 6) == 0) {
            handle_hello(s, sess, seq, cmd, from, now);
            return;
        }
        if (s->watchman.online && sess_matches(&s->watchman, sess, from)) {
            s->watchman.last_seen_ms = now;
            if (seq == s->watchman.last_req_seq) {
                s->dup_reqs++;
                sess_resend_last(s, &s->watchman);
            } else if (seq == s->watchman.last_req_seq + 1) {
                handle_watchman_req(s, seq, cmd, now);
            }
            return;
        }
        for (int id = 1; id < s->visitors_cap; ++id) {
            VisitorRec *v = &s->visitors[id];
            if (!v->exists || !sess_matches(&v->net, sess, from)) continue;
            if (seq == v->net.last_req_seq) {
                /* Повтор последнего запроса (включая LEAVE/REJECT после смены online=false). */
                s->dup_reqs++;
                if (v->net.online) v->net.last_seen_ms = now;
                sess_resend_last(s, &v->net);
                return;
            }
            if (v->net.online && seq == v->net.last_req_seq + 1) {
                v->net.last_seen_ms = now;
                handle_visitor_req(s, id, seq, cmd, now);
                return;
            }
        }
        (void)udp_send_packet(s->fd, from, "REP %08x %u ERROR session_expired", sess, seq);
    }
}

static void tick_all_pushes(Server *s, int64_t now) {
    if (s->watchman.online) {
        pushq_tick(&s->watchman.push_q, s->fd, &s->watchman.peer,
                   s->watchman.sess, now, &s->push_retries);
    }
    for (int i = 0; i < PROTO_MAX_OBSERVERS; ++i) {
        if (s->observers[i].net.online) {
            pushq_tick(&s->observers[i].net.push_q, s->fd, &s->observers[i].net.peer,
                       s->observers[i].net.sess, now, &s->push_retries);
        }
    }
    for (int id = 1; id < s->visitors_cap; ++id) {
        if (s->visitors[id].exists && s->visitors[id].net.online) {
            pushq_tick(&s->visitors[id].net.push_q, s->fd, &s->visitors[id].net.peer,
                       s->visitors[id].net.sess, now, &s->push_retries);
        }
    }
}

static void tick_sessions(Server *s, int64_t now) {
    int ttl = s->cfg.ttl_ms;
    if (s->watchman.online && now - s->watchman.last_seen_ms > ttl) {
        drop_watchman(s, "таймаут UDP");
    }
    for (int i = 0; i < PROTO_MAX_OBSERVERS; ++i) {
        if (s->observers[i].net.online && now - s->observers[i].net.last_seen_ms > ttl) {
            drop_observer(s, i, "таймаут UDP");
        }
    }
    for (int id = 1; id < s->visitors_cap; ++id) {
        VisitorRec *v = &s->visitors[id];
        if (v->exists && v->net.online && now - v->net.last_seen_ms > ttl) {
            if (v->state == VST_LEFT) v->net.online = false;
            else drop_visitor(s, id, "таймаут UDP", now);
        }
    }
    tick_all_pushes(s, now);
}

static bool server_is_finished(const Server *s) {
    if (s->entrance_closed) return s->in_gallery == 0 && s->entrance_q.len == 0;
    if (s->cfg.total_visitors <= 0) return false;
    return (s->stats.total_completed + s->stats.total_rejected >= s->cfg.total_visitors) &&
           s->in_gallery == 0 && s->entrance_q.len == 0;
}

static int count_pending_pushes(const Server *s) {
    int pending = (s->watchman.online && s->watchman.push_q.len > 0) ? 1 : 0;
    for (int i = 0; i < PROTO_MAX_OBSERVERS; ++i) {
        if (s->observers[i].net.online && s->observers[i].net.push_q.len > 0) pending++;
    }
    for (int id = 1; id < s->visitors_cap; ++id) {
        if (s->visitors[id].exists && s->visitors[id].net.online &&
            s->visitors[id].net.push_q.len > 0) {
            pending++;
        }
    }
    return pending;
}

/* Рассылает SUMMARY наблюдателям и SHUTDOWN всем активным UDP-сессиям до ACK либо дедлайна. */
static void shutdown_all_clients(Server *s, const char *stop_reason, const char *code) {
    bool emergency = (strcmp(code, "signal") == 0);
    if (emergency) {
        for (int id = 1; id < s->visitors_cap; ++id) {
            if (s->visitors[id].exists && s->visitors[id].arrived_counted &&
                s->visitors[id].state != VST_LEFT) {
                s->stats.total_interrupted++;
            }
        }
    }

    int64_t now = monotonic_ms();
    char summary[PROTO_MAX_PACKET - 64];
    int sn = logger_format_summary(summary, sizeof(summary), &s->cfg, &s->stats,
                                   "UDP сервер", stop_reason);
    if (sn > 0) {
        logger_write_raw(&s->log, "\n", false);
        logger_write_raw(&s->log, summary, false);
        for (int i = 0; i < PROTO_MAX_OBSERVERS; ++i) {
            if (!s->observers[i].net.online) continue;
            if (emergency) pushq_reset(&s->observers[i].net.push_q, false);
            sess_push(s, &s->observers[i].net, now, "SUMMARY\n%s", summary);
        }
    }

    if (s->watchman.online) {
        if (emergency) pushq_reset(&s->watchman.push_q, false);
        sess_push(s, &s->watchman, now, "SHUTDOWN %s", code);
    }
    for (int i = 0; i < PROTO_MAX_OBSERVERS; ++i) {
        if (s->observers[i].net.online) sess_push(s, &s->observers[i].net, now, "SHUTDOWN %s", code);
    }
    for (int id = 1; id < s->visitors_cap; ++id) {
        VisitorRec *v = &s->visitors[id];
        if (!v->exists || !v->net.online) continue;
        if (emergency) pushq_reset(&v->net.push_q, false);
        sess_push(s, &v->net, now, "SHUTDOWN %s", code);
    }

    /* Общий дедлайн защищает от зависания на замороженных (SIGSTOP) или упавших клиентах. */
    int64_t deadline = monotonic_ms() + PROTO_SHUTDOWN_FLUSH_MS;
    while (monotonic_ms() < deadline && count_pending_pushes(s) > 0) {
        struct pollfd pfd = {.fd = s->fd, .events = POLLIN};
        int rc = poll(&pfd, 1, 25);
        now = monotonic_ms();
        if (rc > 0) {
            char pkt[PROTO_MAX_PACKET + 1];
            struct sockaddr_in from;
            while (udp_recv_packet(s->fd, pkt, sizeof(pkt), &from) > 0) {
                unsigned int psess = 0, pseq = 0;
                if (sscanf(pkt, "ACK %x %u", &psess, &pseq) == 2) {
                    UdpSession *u = find_online_session(s, psess, &from, NULL, NULL);
                    if (u) (void)pushq_on_ack(&u->push_q, s->fd, &u->peer, psess, pseq, now);
                } else if (sscanf(pkt, "BYE %x", &psess) == 1) {
                    (void)udp_send_packet(s->fd, &from, "BYE_ACK %08x", psess);
                    UdpSession *u = find_online_session(s, psess, &from, NULL, NULL);
                    if (u) u->online = false;
                } else if (sscanf(pkt, "REQ %x %u", &psess, &pseq) == 2) {
                    (void)udp_send_packet(s->fd, &from, "REP %08x %u SHUTDOWN %s",
                                          psess, pseq, code);
                }
            }
        }
        tick_all_pushes(s, now);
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
                     "внутри=%d/%d, очередь=%d, вахтёр=%s, набл=%d, завершили=%d, осмотров=%d | "
                     "UDP дубл=%lu, ретраи=%lu, сброшено=%lu",
                     s->in_gallery, s->cfg.gallery_capacity, s->entrance_q.len,
                     s->watchman.online ? "online" : "offline",
                     s->observer_count, s->stats.total_completed, s->stats.total_views,
                     (unsigned long)s->dup_reqs, (unsigned long)s->push_retries,
                     (unsigned long)udp_dropped_packets());
    }
}

int main(int argc, char **argv) {
    Server s = {.fd = -1, .next_visitor_id = 1};
    if (!config_parse_args(&s.cfg, argc, argv)) return 1;
    if (s.cfg.show_help) { config_print_help(argv[0]); return 0; }

    install_signal_handler(SIGINT, on_stop_signal);
    install_signal_handler(SIGTERM, on_stop_signal);
    install_signal_handler(SIGUSR1, on_close_signal);

    s.start_ms = monotonic_ms();
    udp_init_fault_sim(s.cfg.drop_pct, s.cfg.seed);
    if (!logger_init(&s.log, s.cfg.log_path, s.cfg.quiet, true, s.start_ms)) return 1;
    s.fd = udp_bind_server(s.cfg.host, s.cfg.port);
    if (s.fd < 0) { logger_close(&s.log); return 1; }

    logger_event(&s.log, "NET",
                 "UDP-сервер слушает %s:%d (вместимость=%d, картин=%d, мест=%d, план=%d, ttl=%dмс)",
                 s.cfg.host, s.cfg.port, s.cfg.gallery_capacity, s.cfg.num_paintings,
                 s.cfg.painting_capacity, s.cfg.total_visitors, s.cfg.ttl_ms);

    bool use_stdin = (isatty(STDIN_FILENO) == 1);
    while (!g_stop && !server_is_finished(&s)) {
        if (g_close_entrance) {
            g_close_entrance = 0;
            close_entrance(&s, "SIGUSR1/консоль", monotonic_ms());
            if (server_is_finished(&s)) break;
        }

        struct pollfd pfds[2];
        pfds[0] = (struct pollfd){.fd = s.fd, .events = POLLIN};
        pfds[1] = (struct pollfd){.fd = STDIN_FILENO, .events = POLLIN};
        nfds_t nfds = use_stdin ? 2 : 1;

        int rc = poll(pfds, nfds, 40);
        if (rc < 0 && errno != EINTR) break;

        int64_t now = monotonic_ms();
        if (rc > 0) {
            if (pfds[0].revents & POLLIN) {
                char pkt[PROTO_MAX_PACKET + 1];
                struct sockaddr_in from;
                while (udp_recv_packet(s.fd, pkt, sizeof(pkt), &from) > 0) {
                    handle_datagram(&s, pkt, &from, now);
                    now = monotonic_ms();
                }
            }
            if (use_stdin && (pfds[1].revents & POLLIN)) handle_stdin_cmd(&s);
        }
        tick_sessions(&s, monotonic_ms());
    }

    const char *reason = g_stop ? "прерывание по сигналу SIGINT/SIGTERM"
                       : (s.entrance_closed ? "вход закрыт, все посетители вышли"
                                            : "все посетители завершили осмотр");
    const char *code = g_stop ? "signal" : (s.entrance_closed ? "closed" : "completed");
    shutdown_all_clients(&s, reason, code);

    close(s.fd);
    pushq_free(&s.watchman.push_q);
    for (int i = 0; i < PROTO_MAX_OBSERVERS; ++i) pushq_free(&s.observers[i].net.push_q);
    for (int id = 1; id < s.visitors_cap; ++id) pushq_free(&s.visitors[id].net.push_q);
    iq_free(&s.entrance_q);
    for (int i = 0; i < GALLERY_MAX_PAINTINGS; ++i) iq_free(&s.painting_q[i]);
    free(s.visitors);
    logger_close(&s.log);
    return 0;
}
