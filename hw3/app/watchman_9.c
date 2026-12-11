#include "config.h"
#include "ipc_fifo.h"
#include "logger.h"
#include "model.h"

#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>

static volatile sig_atomic_t g_stop = 0;
static volatile sig_atomic_t g_close = 0;

static void on_stop(int sig) { (void)sig; g_stop = 1; }
static void on_close(int sig) { (void)sig; g_close = 1; }

/* Динамическая FIFO-очередь ожидающих посетителей в приватной памяти вахтёра. */
typedef struct Waiter { int32_t id, pid; uint32_t rng; } Waiter;
typedef struct Queue { Waiter *items; size_t head, count, cap; } Queue;

static bool q_push(Queue *q, Waiter w) {
    if (q->count == q->cap) {
        size_t ncap = q->cap ? q->cap * 2 : 16;
        Waiter *buf = (Waiter *)malloc(ncap * sizeof(Waiter));
        if (!buf) return false;
        for (size_t i = 0; i < q->count; ++i) buf[i] = q->items[(q->head + i) % q->cap];
        free(q->items);
        q->items = buf;
        q->head = 0;
        q->cap = ncap;
    }
    q->items[(q->head + q->count++) % q->cap] = w;
    return true;
}

static bool q_pop(Queue *q, Waiter *out) {
    if (!q->count) return false;
    *out = q->items[q->head];
    q->head = (q->head + 1) % q->cap;
    q->count--;
    return true;
}

/* Приватное состояние галереи процесса-вахтёра (разделяемая память не используется). */
typedef struct Watchman {
    GalleryConfig cfg;
    GalleryLogger log;
    GalleryStats stats;
    int next_id, in_gallery;
    bool entrance_closed, shutdown;
    int viewers[GALLERY_MAX_PAINTINGS];
    Queue entrance_q, painting_q[GALLERY_MAX_PAINTINGS];
} Watchman;

/* Пропускает ожидающих из FIFO-очереди у входа, пока в галерее есть свободные места. */
static void admit_queued(Watchman *w) {
    Waiter nxt;
    while (!w->entrance_closed && !w->shutdown &&
           w->in_gallery < w->cfg.gallery_capacity && q_pop(&w->entrance_q, &nxt)) {
        FifoReply rep = {
            .type = FIFO_REP_PERMIT, .visitor_id = nxt.id,
            .num_paintings = w->cfg.num_paintings, .view_min_ms = w->cfg.view_min_ms,
            .view_max_ms = w->cfg.view_max_ms, .delay_ms = w->cfg.delay_ms, .seed = w->cfg.seed
        };
        if (!fifo_server_reply(w->cfg.session, nxt.pid, &rep)) {
            w->stats.total_interrupted++;
            continue;
        }
        w->in_gallery++;
        w->stats.total_admitted++;
        if (w->in_gallery > w->stats.peak_in_gallery) w->stats.peak_in_gallery = w->in_gallery;
        if (w->in_gallery > w->cfg.gallery_capacity) w->stats.invariant_violations++;
        logger_event(&w->log, "PERMIT",
                     "Вахтёр разрешил вход посетителю #%d (в галерее: %d/%d, в очереди: %zu)",
                     nxt.id, w->in_gallery, w->cfg.gallery_capacity, w->entrance_q.count);
    }
}

/* Выдаёт посетителю слот возле картины p и отправляет ответ FIFO_REP_VIEW_OK. */
static bool grant_painting(Watchman *w, int p, Waiter v) {
    FifoReply rep = {
        .type = FIFO_REP_VIEW_OK, .visitor_id = v.id, .painting_id = p, .rng_state = v.rng
    };
    if (!fifo_server_reply(w->cfg.session, v.pid, &rep)) return false;
    w->viewers[p]++;
    if (w->viewers[p] > w->stats.peak_painting_viewers[p]) {
        w->stats.peak_painting_viewers[p] = w->viewers[p];
    }
    if (w->viewers[p] > w->cfg.painting_capacity) w->stats.invariant_violations++;
    logger_event(&w->log, "START_VIEW",
                 "Посетитель #%d начал осмотр картины #%d (зрителей: %d/%d)",
                 v.id, p + 1, w->viewers[p], w->cfg.painting_capacity);
    return true;
}

static void drain_queue(Watchman *w, Queue *q, FifoRepType rtype, bool log_reject) {
    Waiter v;
    while (q_pop(q, &v)) {
        FifoReply rep = {.type = rtype, .visitor_id = v.id};
        (void)fifo_server_reply(w->cfg.session, v.pid, &rep);
        if (log_reject) {
            w->stats.total_rejected++;
            logger_event(&w->log, "LEAVE", "Посетитель #%d покинул очередь: вход закрыт", v.id);
        } else if (rtype == FIFO_REP_SHUTDOWN && q == &w->entrance_q) {
            w->stats.total_interrupted++;
        }
    }
}

/* Разбирает входящее сообщение посетителя и обновляет состояние галереи. */
static void handle_req(Watchman *w, const FifoRequest *req) {
    FifoReply ack = {.type = w->shutdown ? FIFO_REP_SHUTDOWN : FIFO_REP_ACK, .visitor_id = req->visitor_id};

    switch (req->type) {
        case FIFO_REQ_ARRIVE: {
            int32_t id = (req->visitor_id > 0) ? req->visitor_id : ++w->next_id;
            w->stats.total_arrived++;
            logger_event(&w->log, "ARRIVE", "Посетитель #%d прибыл к галерее", id);
            if (w->shutdown || w->entrance_closed ||
                (w->cfg.total_visitors > 0 && w->stats.total_arrived > w->cfg.total_visitors)) {
                w->stats.total_rejected++;
                logger_event(&w->log, "LEAVE", "Посетитель #%d ушёл от входа: приём закрыт", id);
                FifoReply rep = {.type = w->shutdown ? FIFO_REP_SHUTDOWN : FIFO_REP_CLOSED, .visitor_id = id};
                (void)fifo_server_reply(w->cfg.session, req->pid, &rep);
                return;
            }
            bool full = (w->in_gallery >= w->cfg.gallery_capacity || w->entrance_q.count > 0);
            if (!q_push(&w->entrance_q, (Waiter){id, req->pid, 0u})) {
                FifoReply rep = {.type = FIFO_REP_SHUTDOWN, .visitor_id = id};
                (void)fifo_server_reply(w->cfg.session, req->pid, &rep);
                return;
            }
            if (full) {
                w->stats.entrance_waits++;
                logger_event(&w->log, "WAIT_ENTRANCE",
                             "Посетитель #%d ожидает у входа (в галерее: %d/%d, в очереди: %zu)",
                             id, w->in_gallery, w->cfg.gallery_capacity, w->entrance_q.count);
            }
            admit_queued(w);
            break;
        }
        case FIFO_REQ_ENTER:
            logger_event(&w->log, "ENTER", "Посетитель #%d вошёл в галерею (в галерее: %d/%d)",
                         req->visitor_id, w->in_gallery, w->cfg.gallery_capacity);
            (void)fifo_server_reply(w->cfg.session, req->pid, &ack);
            break;

        case FIFO_REQ_VIEW: {
            if (w->shutdown) { (void)fifo_server_reply(w->cfg.session, req->pid, &ack); return; }
            uint32_t rng = req->rng_state;
            int target = model_pick_painting(&w->cfg, req->visited_mask, -1, false, w->viewers, &rng);
            if (target < 0) { (void)fifo_server_reply(w->cfg.session, req->pid, &ack); return; }
            logger_event(&w->log, "CHOOSE", "Посетитель #%d выбрал картину #%d (зрителей: %d/%d)",
                         req->visitor_id, target + 1, w->viewers[target], w->cfg.painting_capacity);

            bool free_now = w->viewers[target] < w->cfg.painting_capacity && w->painting_q[target].count == 0;
            if (!free_now && w->cfg.when_full == BUSY_SWITCH) {
                int alt = model_pick_painting(&w->cfg, req->visited_mask, target, true, w->viewers, &rng);
                if (alt >= 0 && w->painting_q[alt].count == 0) {
                    w->stats.painting_switches++;
                    logger_event(&w->log, "CHOOSE",
                                 "Посетитель #%d переключился с картины #%d на свободную #%d",
                                 req->visitor_id, target + 1, alt + 1);
                    target = alt;
                    free_now = true;
                }
            }
            if (free_now) {
                (void)grant_painting(w, target, (Waiter){req->visitor_id, req->pid, rng});
            } else {
                w->stats.painting_waits++;
                if (!q_push(&w->painting_q[target], (Waiter){req->visitor_id, req->pid, rng})) {
                    FifoReply rep = {.type = FIFO_REP_SHUTDOWN, .visitor_id = req->visitor_id};
                    (void)fifo_server_reply(w->cfg.session, req->pid, &rep);
                    return;
                }
                logger_event(&w->log, "WAIT_PAINTING",
                             "Посетитель #%d ожидает место возле картины #%d (зрителей: %d/%d)",
                             req->visitor_id, target + 1, w->viewers[target], w->cfg.painting_capacity);
            }
            break;
        }
        case FIFO_REQ_END_VIEW: {
            int p = req->arg;
            if (p >= 0 && p < w->cfg.num_paintings && w->viewers[p] > 0) w->viewers[p]--;
            if (req->visited_mask > 0) {
                w->stats.total_views++;
                logger_event(&w->log, "END_VIEW",
                             "Посетитель #%d закончил осмотр картины #%d (осмотрено: %u/%d)",
                             req->visitor_id, p + 1, req->visited_mask, w->cfg.num_paintings);
            }
            (void)fifo_server_reply(w->cfg.session, req->pid, &ack);
            Waiter nxt;
            while (!w->shutdown && p >= 0 && p < w->cfg.num_paintings &&
                   w->viewers[p] < w->cfg.painting_capacity && q_pop(&w->painting_q[p], &nxt)) {
                (void)grant_painting(w, p, nxt);
            }
            break;
        }
        case FIFO_REQ_LEAVE:
            if (w->in_gallery > 0) w->in_gallery--;
            if (req->arg == 1 && (int)req->visited_mask == w->cfg.num_paintings) w->stats.total_completed++;
            else w->stats.total_interrupted++;
            logger_event(&w->log, "LEAVE",
                         "Посетитель #%d покинул галерею (осмотрено: %u/%d, в галерее: %d/%d)",
                         req->visitor_id, req->visited_mask, w->cfg.num_paintings,
                         w->in_gallery, w->cfg.gallery_capacity);
            (void)fifo_server_reply(w->cfg.session, req->pid, &ack);
            admit_queued(w);
            break;
        default: break;
    }

    if (w->cfg.total_visitors > 0 && w->stats.total_arrived >= w->cfg.total_visitors &&
        w->entrance_q.count == 0) {
        w->entrance_closed = true;
    }
}

int main(int argc, char **argv) {
    Watchman w;
    memset(&w, 0, sizeof(w));
    if (!config_parse_args(&w.cfg, argc, argv)) return EXIT_FAILURE;
    if (w.cfg.show_help) { config_print_help(argv[0]); return EXIT_SUCCESS; }

    FifoIpc ipc;
    if (!fifo_server_create(&ipc, &w.cfg)) return EXIT_FAILURE;
    if (!logger_init(&w.log, w.cfg.log_path, w.cfg.quiet, true, monotonic_ms())) {
        fifo_ipc_close(&ipc);
        return EXIT_FAILURE;
    }

    install_signal_handler(SIGPIPE, SIG_IGN);
    install_signal_handler(SIGINT, on_stop);
    install_signal_handler(SIGTERM, on_stop);
    install_signal_handler(SIGUSR1, on_close);

    logger_event(&w.log, "WATCHMAN", "Сессия '%s' готова (POSIX FIFO + именованные семафоры, без SHM)",
                 w.cfg.session);

    bool close_logged = false;
    for (;;) {
        if (g_stop) {
            w.shutdown = w.entrance_closed = true;
            drain_queue(&w, &w.entrance_q, FIFO_REP_SHUTDOWN, false);
            for (int p = 0; p < w.cfg.num_paintings; ++p) {
                drain_queue(&w, &w.painting_q[p], FIFO_REP_SHUTDOWN, false);
            }
            break;
        }
        if (g_close && !close_logged) {
            close_logged = true;
            w.entrance_closed = true;
            logger_event(&w.log, "WATCHMAN", "Вход закрыт по SIGUSR1; ожидание выхода посетителей");
            drain_queue(&w, &w.entrance_q, FIFO_REP_CLOSED, true);
        }
        if (w.entrance_closed && w.in_gallery == 0 && w.entrance_q.count == 0) break;

        FifoRequest req;
        if (fd_read_exact(ipc.req_fd, &req, sizeof(req), true)) handle_req(&w, &req);
    }

    /* При SIGINT/SIGTERM коротко добираем выходы активных посетителей. */
    if (w.shutdown && w.in_gallery > 0) {
        for (int64_t end = monotonic_ms() + 350; w.in_gallery > 0 && monotonic_ms() < end; ) {
            struct pollfd pfd = {ipc.req_fd, POLLIN, 0};
            FifoRequest req;
            if (poll(&pfd, 1, 25) > 0 && (pfd.revents & POLLIN) &&
                fd_read_exact(ipc.req_fd, &req, sizeof(req), false)) {
                handle_req(&w, &req);
            }
        }
    }

    const char *reason = (g_stop || w.shutdown)
                             ? "прерывание сигналом SIGINT/SIGTERM"
                             : (g_close ? "закрытие входа по SIGUSR1 и выход всех посетителей"
                                        : "штатное завершение (все посетители вышли)");
    logger_print_summary(&w.log, &w.cfg, &w.stats,
                         ">8 баллов: независимые процессы + POSIX FIFO + именованные семафоры", reason);

    free(w.entrance_q.items);
    for (int p = 0; p < w.cfg.num_paintings; ++p) free(w.painting_q[p].items);
    logger_close(&w.log);
    fifo_ipc_close(&ipc);
    return EXIT_SUCCESS;
}
