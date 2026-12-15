#include "config.h"
#include "logger.h"
#include "model.h"
#include "net.h"

#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;

static void on_stop(int sig) {
    (void)sig;
    g_stop = 1;
}

static uint32_t full_mask(int p) {
    return (p >= 32) ? 0xFFFFFFFFu : ((1u << p) - 1u);
}

enum { VIS_RC_OK = 0, VIS_RC_ERR = 1, VIS_RC_SERVER_STOP = 2 };

static int check_udp_status(const GalleryLogger *log, UdpStatus st,
                            const char *line, int id) {
    if (st == UDP_INTR || g_stop) return VIS_RC_OK;
    if (st == UDP_LOST || st == UDP_ERR) {
        logger_event(log, "ERROR", "Посетитель #%d: потеряна связь с UDP-сервером", id);
        return VIS_RC_ERR;
    }
    char reason[128];
    if (st == UDP_OK && sscanf(line, "SHUTDOWN %127s", reason) == 1) {
        logger_event(log, "SHUTDOWN", "Посетитель #%d: сервер завершает работу (%s)", id, reason);
        return VIS_RC_SERVER_STOP;
    }
    return -1;
}

static int wait_for_start_view(UdpClient *cli, const GalleryLogger *log,
                               int id, int pcap, int *cur_p) {
    char line[PROTO_MAX_PACKET];
    for (;;) {
        UdpStatus st = udp_client_recv(cli, line, sizeof(line), -1);
        int sig_rc = check_udp_status(log, st, line, id);
        if (sig_rc >= 0) return sig_rc;
        int rp = -1, cnt = 0;
        if (sscanf(line, "START_VIEW %d %d", &rp, &cnt) == 2) {
            *cur_p = rp;
            logger_event(log, "START_VIEW", "Посетитель #%d начал осмотр картины #%d (%d/%d)",
                         id, *cur_p, cnt, pcap);
            return -1; /* -1 означает успешное начало осмотра */
        }
    }
}

/* Жизненный цикл одного UDP-посетителя (с поддержкой продолжения после reconnect). */
static int run_single_visitor(const GalleryConfig *cfg, int req_id) {
    udp_init_fault_sim(cfg->drop_pct, cfg->seed ^ (uint32_t)getpid());

    GalleryLogger log;
    if (!logger_init(&log, cfg->log_path, cfg->quiet, (cfg->count == 1), monotonic_ms())) {
        return VIS_RC_ERR;
    }

    UdpClient cli;
    if (!udp_client_init(&cli, cfg->host, cfg->port, cfg->ttl_ms, &g_stop)) {
        logger_close(&log);
        return VIS_RC_ERR;
    }

    int hello_ms = (cfg->wait_sec * 1000 > cfg->ttl_ms) ? (cfg->wait_sec * 1000) : cfg->ttl_ms;
    char line[PROTO_MAX_PACKET];
    UdpStatus st = udp_client_request(&cli, hello_ms, line, sizeof(line),
                                      "HELLO VISITOR %d", req_id);
    if (st != UDP_OK) {
        if (!g_stop) {
            fd_printf(STDERR_FILENO, "Посетитель: нет ответа от UDP-сервера %s:%d\n",
                      cfg->host, cfg->port);
        }
        udp_client_close(&cli);
        logger_close(&log);
        return (st == UDP_INTR || g_stop) ? VIS_RC_OK : VIS_RC_ERR;
    }

    int done_id = 0;
    char reason[128], vcsv[256];
    if (sscanf(line, "ALREADY_DONE %d", &done_id) == 1) {
        logger_event(&log, "INFO", "Посетитель #%d уже завершил осмотр ранее", done_id);
        udp_client_close(&cli);
        logger_close(&log);
        return VIS_RC_OK;
    }
    if (sscanf(line, "SHUTDOWN %127s", reason) == 1) {
        logger_event(&log, "SHUTDOWN", "Сервер завершает работу (%s)", reason);
        udp_client_close(&cli);
        logger_close(&log);
        return VIS_RC_SERVER_STOP;
    }

    int id = 0, strat_i = 0, full_i = 0, state_i = 0;
    unsigned int mask_hex = 0;
    GalleryConfig mcfg = *cfg;
    if (sscanf(line, "WELCOME VISITOR %d %d %d %d %d %d %d %d %u %d %x %255s",
               &id, &mcfg.num_paintings, &mcfg.painting_capacity,
               &mcfg.view_min_ms, &mcfg.view_max_ms, &strat_i, &full_i,
               &mcfg.delay_ms, &mcfg.seed, &state_i, &mask_hex, vcsv) != 12 ||
        mcfg.num_paintings < 1 || mcfg.num_paintings > GALLERY_MAX_PAINTINGS) {
        fd_printf(STDERR_FILENO, "Посетитель: сервер отклонил подключение (%s)\n", line);
        udp_client_close(&cli);
        logger_close(&log);
        return VIS_RC_ERR;
    }

    mcfg.strategy = (PaintingStrategy)strat_i;
    mcfg.when_full = (BusyPolicy)full_i;
    VisitorState state = (VisitorState)state_i;
    uint32_t visited_mask = (uint32_t)mask_hex;
    int viewers[GALLERY_MAX_PAINTINGS] = {0};
    (void)proto_parse_csv(vcsv, viewers, mcfg.num_paintings);
    uint32_t rng = mcfg.seed ^ ((uint32_t)id * 2654435761u) ^ (visited_mask * 40503u);

    int rc = VIS_RC_OK;
    bool session_closed_on_server = false;

    if (state == VST_NEW) {
        logger_event(&log, "ARRIVE", "Посетитель #%d прибыл к галерее", id);
        st = udp_client_request(&cli, cli.ttl_ms, line, sizeof(line), "ARRIVE");
        int sig_rc = check_udp_status(&log, st, line, id);
        if (sig_rc >= 0) { rc = sig_rc; goto cleanup; }
        if (strcmp(line, "REJECT") == 0) {
            logger_event(&log, "REJECT", "Посетитель #%d: вход закрыт", id);
            session_closed_on_server = true;
            rc = VIS_RC_SERVER_STOP;
            goto cleanup;
        }
        if (strcmp(line, "ARRIVE_OK") != 0) { rc = VIS_RC_ERR; goto cleanup; }
        state = VST_WAITING_ENTRANCE;
    } else {
        logger_event(&log, "RECONNECT", "Посетитель #%d переподключился (состояние=%d, маска=0x%x)",
                     id, (int)state, visited_mask);
    }

    while (state == VST_WAITING_ENTRANCE && !g_stop) {
        st = udp_client_recv(&cli, line, sizeof(line), -1);
        int sig_rc = check_udp_status(&log, st, line, id);
        if (sig_rc >= 0) { rc = sig_rc; goto cleanup; }
        int qlen = 0;
        if (strcmp(line, "PERMIT") == 0) {
            logger_event(&log, "PERMIT", "Посетитель #%d получил разрешение вахтёра", id);
            state = VST_PERMITTED;
        } else if (sscanf(line, "WAIT_ENTRANCE %d", &qlen) == 1) {
            logger_event(&log, "WAIT_ENTRANCE", "Посетитель #%d ждёт у входа (очередь=%d)", id, qlen);
        } else if (strcmp(line, "REJECT") == 0) {
            logger_event(&log, "REJECT", "Посетитель #%d: вход закрыт", id);
            session_closed_on_server = true;
            rc = VIS_RC_SERVER_STOP;
            goto cleanup;
        }
    }

    if (state == VST_PERMITTED && !g_stop) {
        st = udp_client_request(&cli, cli.ttl_ms, line, sizeof(line), "ENTER");
        int sig_rc = check_udp_status(&log, st, line, id);
        if (sig_rc >= 0) { rc = sig_rc; goto cleanup; }
        if (sscanf(line, "ENTER_OK %255s", vcsv) == 1) {
            (void)proto_parse_csv(vcsv, viewers, mcfg.num_paintings);
            logger_event(&log, "ENTER", "Посетитель #%d вошёл в галерею", id);
            state = VST_INSIDE;
        } else {
            rc = VIS_RC_ERR;
            goto cleanup;
        }
    }

    uint32_t target_mask = full_mask(mcfg.num_paintings);
    while (state == VST_INSIDE && visited_mask != target_mask && !g_stop) {
        int p = model_pick_painting(&mcfg, visited_mask, -1, false, viewers, &rng);
        if (p < 0) break;

        int cur_p = p;
        bool is_switch = false;
        int switches = 0;
        bool started = false;

        while (!started && !g_stop) {
            logger_event(&log, "CHOOSE", "Посетитель #%d выбрал картину #%d%s",
                         id, cur_p, is_switch ? " (переключение)" : "");
            st = udp_client_request(&cli, cli.ttl_ms, line, sizeof(line),
                                    "CHOOSE %d %d", cur_p, is_switch ? 1 : 0);
            int sig_rc = check_udp_status(&log, st, line, id);
            if (sig_rc >= 0) { rc = sig_rc; goto cleanup; }

            int rp = -1, cnt = 0;
            if (sscanf(line, "START_VIEW %d %d", &rp, &cnt) == 2) {
                cur_p = rp;
                logger_event(&log, "START_VIEW", "Посетитель #%d начал осмотр картины #%d (%d/%d)",
                             id, cur_p, cnt, mcfg.painting_capacity);
                started = true;
            } else if (sscanf(line, "PAINTING_FULL %d %255s", &rp, vcsv) == 2) {
                (void)proto_parse_csv(vcsv, viewers, mcfg.num_paintings);
                int alt = (switches < mcfg.num_paintings)
                    ? model_pick_painting(&mcfg, visited_mask, cur_p, true, viewers, &rng) : -1;
                if (alt >= 0) {
                    cur_p = alt;
                    is_switch = true;
                    switches++;
                } else {
                    logger_event(&log, "WAIT_PAINTING", "Посетитель #%d ждёт место у картины #%d",
                                 id, cur_p);
                    st = udp_client_request(&cli, cli.ttl_ms, line, sizeof(line),
                                            "WAIT_PAINTING %d", cur_p);
                    sig_rc = check_udp_status(&log, st, line, id);
                    if (sig_rc >= 0) { rc = sig_rc; goto cleanup; }
                    if (sscanf(line, "START_VIEW %d %d", &rp, &cnt) == 2) {
                        cur_p = rp;
                        logger_event(&log, "START_VIEW",
                                     "Посетитель #%d начал осмотр картины #%d (%d/%d)",
                                     id, cur_p, cnt, mcfg.painting_capacity);
                        started = true;
                    } else if (sscanf(line, "WAIT_PAINTING %d", &rp) == 1) {
                        int wrc = wait_for_start_view(&cli, &log, id, mcfg.painting_capacity, &cur_p);
                        if (wrc >= 0) { rc = wrc; goto cleanup; }
                        started = true;
                    } else {
                        rc = VIS_RC_ERR;
                        goto cleanup;
                    }
                }
            } else if (sscanf(line, "WAIT_PAINTING %d", &rp) == 1) {
                logger_event(&log, "WAIT_PAINTING", "Посетитель #%d ждёт место у картины #%d",
                             id, rp);
                int wrc = wait_for_start_view(&cli, &log, id, mcfg.painting_capacity, &cur_p);
                if (wrc >= 0) { rc = wrc; goto cleanup; }
                started = true;
            } else {
                rc = VIS_RC_ERR;
                goto cleanup;
            }
        }
        if (g_stop) break;

        /* Ожидание времени осмотра через UDP poll (+ PING/PONG и мгновенная реакция на SHUTDOWN). */
        int view_ms = rng_range(&rng, mcfg.view_min_ms, mcfg.view_max_ms) + mcfg.delay_ms;
        int64_t view_end = monotonic_ms() + view_ms;
        while (view_ms > 0) {
            int64_t rem = view_end - monotonic_ms();
            if (rem <= 0) break;
            st = udp_client_recv(&cli, line, sizeof(line), (int)rem);
            if (st == UDP_AGAIN) break;
            int sig_rc = check_udp_status(&log, st, line, id);
            if (sig_rc >= 0) { rc = sig_rc; goto cleanup; }
        }

        st = udp_client_request(&cli, cli.ttl_ms, line, sizeof(line), "END_VIEW %d", cur_p);
        int sig_rc = check_udp_status(&log, st, line, id);
        if (sig_rc >= 0) { rc = sig_rc; goto cleanup; }
        int ep = -1;
        if (sscanf(line, "END_VIEW_OK %d %255s", &ep, vcsv) == 2) {
            (void)proto_parse_csv(vcsv, viewers, mcfg.num_paintings);
            visited_mask |= (1u << cur_p);
            logger_event(&log, "END_VIEW", "Посетитель #%d закончил осмотр картины #%d", id, cur_p);
        } else {
            rc = VIS_RC_ERR;
            goto cleanup;
        }
    }

    if (state == VST_INSIDE && visited_mask == target_mask && !g_stop) {
        st = udp_client_request(&cli, cli.ttl_ms, line, sizeof(line), "LEAVE");
        int sig_rc = check_udp_status(&log, st, line, id);
        if (sig_rc >= 0) { rc = sig_rc; goto cleanup; }
        if (strcmp(line, "LEAVE_OK") != 0) { rc = VIS_RC_ERR; goto cleanup; }
        logger_event(&log, "LEAVE", "Посетитель #%d покинул галерею", id);
        session_closed_on_server = true;
    }

cleanup:
    if (!session_closed_on_server && rc == VIS_RC_OK) udp_client_bye(&cli);
    udp_client_close(&cli);
    logger_close(&log);
    return rc;
}

static void remove_pid(pid_t *pids, int *len, pid_t target) {
    for (int i = 0; i < *len; ++i) {
        if (pids[i] == target) {
            pids[i] = pids[--(*len)];
            return;
        }
    }
}

static void reap_children(bool block, pid_t *pids, int *pids_len,
                          bool *server_stopped, bool *had_err) {
    int status = 0;
    pid_t pid;
    while ((pid = waitpid(-1, &status, block ? 0 : WNOHANG)) > 0 ||
           (pid < 0 && errno == EINTR && block)) {
        if (pid <= 0) continue;
        remove_pid(pids, pids_len, pid);
        if (WIFEXITED(status)) {
            int code = WEXITSTATUS(status);
            if (code == VIS_RC_SERVER_STOP) *server_stopped = true;
            else if (code != VIS_RC_OK) *had_err = true;
        }
    }
}

int main(int argc, char **argv) {
    GalleryConfig cfg;
    if (!config_parse_args(&cfg, argc, argv)) return 1;
    if (cfg.show_help) { config_print_help(argv[0]); return 0; }

    install_signal_handler(SIGINT, on_stop);
    install_signal_handler(SIGTERM, on_stop);

    /* Одиночный режим (--count 1, по умолчанию): один процесс = один посетитель. */
    if (cfg.count == 1) {
        int id = (cfg.visitor_id > 0) ? cfg.visitor_id : cfg.id_from;
        int rc = run_single_visitor(&cfg, id);
        return (rc == VIS_RC_ERR) ? 1 : 0;
    }

    /* Пакетный режим (--count N или 0 = бесконечно): асинхронный запуск дочерних процессов. */
    uint32_t rng = cfg.seed ^ 0xA5A55A5Au;
    bool server_stopped = false, had_err = false;
    pid_t *pids = NULL;
    int pids_len = 0, pids_cap = 0;

    for (int i = 0; !g_stop && !server_stopped && (cfg.count == 0 || i < cfg.count); ++i) {
        if (i > 0) {
            int gap = rng_range(&rng, cfg.arrival_min_ms, cfg.arrival_max_ms);
            if (!sleep_ms_interruptible(gap)) break;
        }
        reap_children(false, pids, &pids_len, &server_stopped, &had_err);
        if (server_stopped || g_stop) break;

        int id = (cfg.id_from > 0) ? (cfg.id_from + i) : 0;
        pid_t pid = fork();
        if (pid < 0) { had_err = true; break; }
        if (pid == 0) {
            int rc = run_single_visitor(&cfg, id);
            _exit(rc);
        }
        if (pids_len == pids_cap) {
            int ncap = (pids_cap == 0) ? 64 : pids_cap * 2;
            pid_t *np = (pid_t *)realloc(pids, (size_t)ncap * sizeof(pid_t));
            if (np) { pids = np; pids_cap = ncap; }
        }
        if (pids_len < pids_cap) pids[pids_len++] = pid;
    }

    if (g_stop) {
        for (int i = 0; i < pids_len; ++i) (void)kill(pids[i], SIGTERM);
    }
    reap_children(true, pids, &pids_len, &server_stopped, &had_err);
    free(pids);
    return (had_err && !g_stop && !server_stopped) ? 1 : 0;
}
