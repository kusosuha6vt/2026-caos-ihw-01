#include "config.h"
#include "logger.h"
#include "model.h"
#include "net.h"

#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;

static void on_stop(int sig) {
    (void)sig;
    g_stop = 1;
}

enum { W_ACT_OK = 0, W_ACT_SHUTDOWN = 1, W_ACT_ERR = 2 };

static int send_watchman_cmd(UdpClient *cli, const GalleryLogger *log,
                             char *rep, size_t rep_cap, const char *fmt, int vid) {
    UdpStatus st = udp_client_request(cli, cli->ttl_ms, rep, rep_cap, fmt, vid);
    if (st == UDP_INTR || g_stop) return W_ACT_OK;
    if (st != UDP_OK) {
        logger_event(log, "ERROR", "Потеряна связь с UDP-сервером при отправке решения");
        return W_ACT_ERR;
    }
    char reason[128];
    if (sscanf(rep, "SHUTDOWN %127s", reason) == 1) {
        logger_event(log, "SHUTDOWN", "Сервер завершает работу (%s)", reason);
        return W_ACT_SHUTDOWN;
    }
    return W_ACT_OK;
}

/* Допускает ожидающих из очереди, подтверждая каждое разрешение у сервера по UDP. */
static int try_admit(UdpClient *cli, const GalleryLogger *log, int *in_gallery,
                     int capacity, bool closed, IntQueue *q) {
    char rep[PROTO_MAX_PACKET];
    while (!closed && *in_gallery < capacity && q->len > 0 && !g_stop) {
        int vid = iq_pop(q);
        int rc = send_watchman_cmd(cli, log, rep, sizeof(rep), "PERMIT %d", vid);
        if (rc != W_ACT_OK) return rc;
        if (g_stop) break;
        if (strcmp(rep, "PERMIT_OK") == 0) {
            (*in_gallery)++;
            logger_event(log, "PERMIT", "Вахтёр разрешил вход посетителю #%d (занято %d/%d)",
                         vid, *in_gallery, capacity);
        }
        /* При PERMIT_CANCEL посетитель уже отключился — слот не расходуется, берём следующего. */
    }
    return W_ACT_OK;
}

int main(int argc, char **argv) {
    GalleryConfig cfg;
    if (!config_parse_args(&cfg, argc, argv)) return 1;
    if (cfg.show_help) { config_print_help(argv[0]); return 0; }

    install_signal_handler(SIGINT, on_stop);
    install_signal_handler(SIGTERM, on_stop);
    udp_init_fault_sim(cfg.drop_pct, cfg.seed ^ (uint32_t)getpid());

    GalleryLogger log;
    if (!logger_init(&log, cfg.log_path, cfg.quiet, true, monotonic_ms())) return 1;

    UdpClient cli;
    if (!udp_client_init(&cli, cfg.host, cfg.port, cfg.ttl_ms, &g_stop)) {
        logger_close(&log);
        return 1;
    }

    int hello_ms = (cfg.wait_sec * 1000 > cfg.ttl_ms) ? (cfg.wait_sec * 1000) : cfg.ttl_ms;
    char line[PROTO_MAX_PACKET];
    UdpStatus st = udp_client_request(&cli, hello_ms, line, sizeof(line), "HELLO WATCHMAN");
    if (st != UDP_OK) {
        if (!g_stop) {
            fd_printf(STDERR_FILENO, "Вахтёр: нет ответа от UDP-сервера %s:%d\n",
                      cfg.host, cfg.port);
        }
        udp_client_close(&cli);
        logger_close(&log);
        return g_stop ? 0 : 1;
    }

    int capacity = 0, paintings = 0, total = 0, delay = 0;
    if (sscanf(line, "WELCOME WATCHMAN %d %d %d %d", &capacity, &paintings, &total, &delay) != 4) {
        fd_printf(STDERR_FILENO, "Вахтёр: сервер отклонил подключение (%s)\n", line);
        udp_client_close(&cli);
        logger_close(&log);
        return 1;
    }

    logger_event(&log, "WATCHMAN", "UDP-вахтёр подключён к %s:%d (вместимость=%d, картин=%d, план=%d)",
                 cfg.host, cfg.port, capacity, paintings, total);

    int in_gallery = 0;
    bool closed = false;
    bool got_shutdown = false;
    IntQueue q = {0};
    int exit_code = 0;

    while (!g_stop && !got_shutdown) {
        st = udp_client_recv(&cli, line, sizeof(line), -1);
        if (st == UDP_INTR) break;
        if (st == UDP_LOST || st == UDP_ERR) {
            logger_event(&log, "ERROR", "Потеряна связь с UDP-сервером (таймаут)");
            exit_code = 1;
            break;
        }
        if (st != UDP_OK) continue;

        int vid = 0, s_in = 0, s_cap = 0, s_closed = 0;
        char reason[128], qcsv[256], rep[PROTO_MAX_PACKET];

        if (sscanf(line, "SYNC %d %d %d", &s_in, &s_cap, &s_closed) == 3) {
            in_gallery = s_in;
            capacity = s_cap;
            closed = (s_closed != 0);
            q.len = 0;
        } else if (sscanf(line, "QUEUE %255s", qcsv) == 1) {
            int ids[32];
            int n = proto_parse_csv(qcsv, ids, 32);
            for (int i = 0; i < n; ++i) (void)iq_push(&q, ids[i]);
        } else if (strcmp(line, "ADMIT") == 0) {
            logger_event(&log, "SYNC", "Синхронизация входа: внутри=%d/%d, закрыт=%d, в очереди=%d",
                         in_gallery, capacity, closed ? 1 : 0, q.len);
            int rc = try_admit(&cli, &log, &in_gallery, capacity, closed, &q);
            if (rc == W_ACT_SHUTDOWN) got_shutdown = true;
            else if (rc == W_ACT_ERR) { exit_code = 1; break; }
        } else if (sscanf(line, "ARRIVE %d", &vid) == 1) {
            logger_event(&log, "ARRIVE", "Посетитель #%d прибыл ко входу", vid);
            if (closed) {
                logger_event(&log, "REJECT", "Вход закрыт — отказ посетителю #%d", vid);
                int rc = send_watchman_cmd(&cli, &log, rep, sizeof(rep), "REJECT %d", vid);
                if (rc == W_ACT_SHUTDOWN) got_shutdown = true;
                else if (rc == W_ACT_ERR) { exit_code = 1; break; }
            } else if (in_gallery < capacity && q.len == 0) {
                int rc = send_watchman_cmd(&cli, &log, rep, sizeof(rep), "PERMIT %d", vid);
                if (rc == W_ACT_SHUTDOWN) got_shutdown = true;
                else if (rc == W_ACT_ERR) { exit_code = 1; break; }
                else if (!g_stop && strcmp(rep, "PERMIT_OK") == 0) {
                    in_gallery++;
                    logger_event(&log, "PERMIT", "Вахтёр разрешил вход посетителю #%d (занято %d/%d)",
                                 vid, in_gallery, capacity);
                }
            } else {
                (void)iq_push(&q, vid);
                logger_event(&log, "WAIT_ENTRANCE", "Посетитель #%d ждёт у входа (очередь=%d)",
                             vid, q.len);
                int rc = send_watchman_cmd(&cli, &log, rep, sizeof(rep), "WAIT_ENTRANCE %d", vid);
                if (rc == W_ACT_SHUTDOWN) got_shutdown = true;
                else if (rc == W_ACT_ERR) { exit_code = 1; break; }
            }
        } else if (sscanf(line, "LEFT %d", &vid) == 1) {
            if (in_gallery > 0) in_gallery--;
            logger_event(&log, "LEAVE", "Посетитель #%d вышел из галереи (внутри %d/%d)",
                         vid, in_gallery, capacity);
            int rc = try_admit(&cli, &log, &in_gallery, capacity, closed, &q);
            if (rc == W_ACT_SHUTDOWN) got_shutdown = true;
            else if (rc == W_ACT_ERR) { exit_code = 1; break; }
        } else if (sscanf(line, "OFFLINE %d", &vid) == 1) {
            iq_remove(&q, vid);
            logger_event(&log, "OFFLINE", "Посетитель #%d отключился от очереди (очередь=%d)",
                         vid, q.len);
        } else if (strcmp(line, "CLOSE_ENTRANCE") == 0) {
            closed = true;
            logger_event(&log, "CLOSE", "Получена команда закрыть вход (очередь=%d)", q.len);
            while (q.len > 0 && !g_stop) {
                int rvid = iq_pop(&q);
                int rc = send_watchman_cmd(&cli, &log, rep, sizeof(rep), "REJECT %d", rvid);
                if (rc == W_ACT_SHUTDOWN) { got_shutdown = true; break; }
                if (rc == W_ACT_ERR) { exit_code = 1; break; }
            }
            if (exit_code != 0) break;
        } else if (sscanf(line, "SHUTDOWN %127s", reason) == 1) {
            logger_event(&log, "SHUTDOWN", "Сервер завершает работу (%s)", reason);
            got_shutdown = true;
        }
    }

    if (g_stop) logger_event(&log, "STOP", "Вахтёр остановлен пользователем");
    if (!got_shutdown && exit_code == 0) udp_client_bye(&cli);
    iq_free(&q);
    udp_client_close(&cli);
    logger_close(&log);
    return exit_code;
}
