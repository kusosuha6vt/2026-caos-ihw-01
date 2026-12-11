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

/* Выдаёт разрешения из очереди, пока есть свободные места и вход открыт. */
static bool try_admit(int fd, const GalleryLogger *log, int *in_gallery,
                      int capacity, bool closed, IntQueue *q) {
    while (!closed && *in_gallery < capacity && q->len > 0) {
        int vid = iq_pop(q);
        (*in_gallery)++;
        logger_event(log, "PERMIT", "Вахтёр разрешил вход посетителю #%d (занято %d/%d)",
                     vid, *in_gallery, capacity);
        if (!net_send_line(fd, "PERMIT %d", vid)) return false;
    }
    return true;
}

int main(int argc, char **argv) {
    GalleryConfig cfg;
    if (!config_parse_args(&cfg, argc, argv)) return 1;
    if (cfg.show_help) { config_print_help(argv[0]); return 0; }

    net_ignore_sigpipe();
    install_signal_handler(SIGINT, on_stop);
    install_signal_handler(SIGTERM, on_stop);

    GalleryLogger log;
    if (!logger_init(&log, cfg.log_path, cfg.quiet, true, monotonic_ms())) return 1;

    int fd = net_connect_retry(cfg.host, cfg.port, cfg.wait_sec, &g_stop);
    if (fd < 0) {
        fd_printf(STDERR_FILENO, "Вахтёр: не удалось подключиться к %s:%d\n", cfg.host, cfg.port);
        logger_close(&log);
        return 1;
    }

    if (!net_send_line(fd, "HELLO WATCHMAN")) {
        close(fd);
        logger_close(&log);
        return 1;
    }

    NetInBuf in = {0};
    char line[PROTO_MAX_LINE];
    NetReadStatus st = net_recv_line_timeout(fd, &in, line, sizeof(line), 10000);
    if (st != NET_READ_OK) {
        fd_printf(STDERR_FILENO, "Вахтёр: нет ответа WELCOME от сервера\n");
        close(fd);
        logger_close(&log);
        return 1;
    }

    int capacity = 0, paintings = 0, total = 0, delay = 0;
    if (sscanf(line, "WELCOME WATCHMAN %d %d %d %d", &capacity, &paintings, &total, &delay) != 4) {
        fd_printf(STDERR_FILENO, "Вахтёр: сервер отклонил подключение (%s)\n", line);
        close(fd);
        logger_close(&log);
        return 1;
    }

    logger_event(&log, "WATCHMAN", "Подключён к %s:%d (вместимость=%d, картин=%d, план=%d)",
                 cfg.host, cfg.port, capacity, paintings, total);

    int in_gallery = 0;
    bool closed = false;
    IntQueue q = {0};
    int exit_code = 0;

    while (!g_stop) {
        st = net_recv_line_timeout(fd, &in, line, sizeof(line), -1);
        if (st == NET_READ_INTR) break;
        if (st == NET_READ_EOF || st == NET_READ_ERR) {
            logger_event(&log, "ERROR", "Соединение с сервером разорвано (EOF)");
            exit_code = 1;
            break;
        }
        if (st != NET_READ_OK) continue;

        int vid = 0, s_in = 0, s_cap = 0, s_closed = 0;
        char reason[128];

        if (sscanf(line, "SYNC %d %d %d", &s_in, &s_cap, &s_closed) == 3) {
            in_gallery = s_in;
            capacity = s_cap;
            closed = (s_closed != 0);
            q.len = 0;
        } else if (sscanf(line, "QUEUE %d", &vid) == 1) {
            (void)iq_push(&q, vid);
        } else if (strcmp(line, "ADMIT") == 0) {
            logger_event(&log, "SYNC", "Синхронизация входа: внутри=%d/%d, закрыт=%d, в очереди=%d",
                         in_gallery, capacity, closed ? 1 : 0, q.len);
            if (!try_admit(fd, &log, &in_gallery, capacity, closed, &q)) { exit_code = 1; break; }
        } else if (sscanf(line, "ARRIVE %d", &vid) == 1) {
            logger_event(&log, "ARRIVE", "Посетитель #%d прибыл ко входу", vid);
            if (closed) {
                logger_event(&log, "REJECT", "Вход закрыт — отказ посетителю #%d", vid);
                if (!net_send_line(fd, "REJECT %d", vid)) { exit_code = 1; break; }
            } else if (in_gallery < capacity && q.len == 0) {
                in_gallery++;
                logger_event(&log, "PERMIT", "Вахтёр разрешил вход посетителю #%d (занято %d/%d)",
                             vid, in_gallery, capacity);
                if (!net_send_line(fd, "PERMIT %d", vid)) { exit_code = 1; break; }
            } else {
                (void)iq_push(&q, vid);
                logger_event(&log, "WAIT_ENTRANCE", "Посетитель #%d ждёт у входа (очередь=%d)",
                             vid, q.len);
                if (!net_send_line(fd, "WAIT_ENTRANCE %d", vid)) { exit_code = 1; break; }
            }
        } else if (sscanf(line, "LEFT %d", &vid) == 1) {
            if (in_gallery > 0) in_gallery--;
            logger_event(&log, "LEAVE", "Посетитель #%d вышел из галереи (внутри %d/%d)",
                         vid, in_gallery, capacity);
            if (!try_admit(fd, &log, &in_gallery, capacity, closed, &q)) { exit_code = 1; break; }
        } else if (sscanf(line, "OFFLINE %d", &vid) == 1) {
            iq_remove(&q, vid);
            logger_event(&log, "OFFLINE", "Посетитель #%d отключился от очереди (очередь=%d)",
                         vid, q.len);
        } else if (sscanf(line, "PERMIT_CANCEL %d", &vid) == 1) {
            if (in_gallery > 0) in_gallery--;
            if (!try_admit(fd, &log, &in_gallery, capacity, closed, &q)) { exit_code = 1; break; }
        } else if (strcmp(line, "CLOSE_ENTRANCE") == 0) {
            closed = true;
            logger_event(&log, "CLOSE", "Получена команда закрыть вход (очередь=%d)", q.len);
            while (q.len > 0) {
                int rvid = iq_pop(&q);
                if (!net_send_line(fd, "REJECT %d", rvid)) { exit_code = 1; break; }
            }
        } else if (sscanf(line, "SHUTDOWN %127s", reason) == 1) {
            logger_event(&log, "SHUTDOWN", "Сервер завершает работу (%s)", reason);
            exit_code = 0;
            break;
        }
    }

    if (g_stop) logger_event(&log, "STOP", "Вахтёр остановлен пользователем");
    iq_free(&q);
    close(fd);
    logger_close(&log);
    return exit_code;
}
