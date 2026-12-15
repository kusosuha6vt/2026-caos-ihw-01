#include "config.h"
#include "logger.h"
#include "net.h"

#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;

static void on_stop(int sig) {
    (void)sig;
    g_stop = 1;
}

static void format_time_prefix(long ms, char *out, size_t cap) {
    if (ms < 0) ms = 0;
    snprintf(out, cap, "%02ld:%02ld.%03ld", ms / 60000, (ms / 1000) % 60, ms % 1000);
}

static void render_snapshot(const GalleryLogger *log, const char *line) {
    long ms = 0;
    int in_g = 0, cap = 0, qlen = 0, closed = 0, w_on = 0;
    int arrived = 0, done = 0, views = 0, pcnt = 0, pcap = 0;
    char vcsv[256];
    if (sscanf(line, "SNAPSHOT %ld %d %d %d %d %d %d %d %d %d %d %255s",
               &ms, &in_g, &cap, &qlen, &closed, &w_on,
               &arrived, &done, &views, &pcnt, &pcap, vcsv) != 12) {
        return;
    }

    if (pcnt < 0) pcnt = 0;
    if (pcnt > GALLERY_MAX_PAINTINGS) pcnt = GALLERY_MAX_PAINTINGS;
    int viewers[GALLERY_MAX_PAINTINGS] = {0};
    (void)proto_parse_csv(vcsv, viewers, pcnt);
    char tbuf[32], pbuf[384] = "", out[768];
    format_time_prefix(ms, tbuf, sizeof(tbuf));

    size_t pos = 0;
    for (int i = 0; i < pcnt && pos + 1 < sizeof(pbuf); ++i) {
        int w = snprintf(pbuf + pos, sizeof(pbuf) - pos, "%s#%d:%d/%d",
                         (i > 0) ? " " : "", i, viewers[i], pcap);
        if (w < 0) break;
        pos += ((size_t)w < sizeof(pbuf) - pos) ? (size_t)w : (sizeof(pbuf) - pos - 1);
    }
    snprintf(out, sizeof(out),
             "--- Сводка [%s]: вахтёр=%s, вход=%s, внутри=%d/%d, очередь=%d, "
             "прибыло=%d, завершили=%d, осмотров=%d | картины: %s ---\n",
             tbuf, w_on ? "ONLINE" : "OFFLINE", closed ? "ЗАКРЫТ" : "открыт",
             in_g, cap, qlen, arrived, done, views, pbuf);
    logger_write_raw(log, out, false);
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
    UdpStatus st = udp_client_request(&cli, hello_ms, line, sizeof(line), "HELLO OBSERVER");
    if (st != UDP_OK || strcmp(line, "WELCOME OBSERVER") != 0) {
        if (!g_stop) {
            fd_printf(STDERR_FILENO, "Наблюдатель: сервер отклонил подключение (%s)\n",
                      (st == UDP_OK) ? line : "нет ответа от UDP-сервера");
        }
        udp_client_close(&cli);
        logger_close(&log);
        return g_stop ? 0 : 1;
    }

    logger_event(&log, "OBSERVER", "Подключён к UDP-серверу %s:%d (комплексный мониторинг)",
                 cfg.host, cfg.port);

    int exit_code = 0;
    bool got_shutdown = false;
    while (!g_stop) {
        st = udp_client_recv(&cli, line, sizeof(line), -1);
        if (st == UDP_INTR) break;
        if (st == UDP_LOST || st == UDP_ERR) {
            logger_event(&log, "ERROR", "Потеряна связь с UDP-сервером (таймаут)");
            exit_code = 1;
            break;
        }
        if (st != UDP_OK) continue;

        if (strncmp(line, "SNAPSHOT ", 9) == 0) {
            if (!cfg.no_board) render_snapshot(&log, line);
        } else if (strncmp(line, "EVENT ", 6) == 0) {
            long ms = 0;
            char tag[32];
            int offset = 0;
            if (sscanf(line, "EVENT %ld %31s %n", &ms, tag, &offset) >= 2 && offset > 0) {
                char tbuf[32], out[PROTO_MAX_PACKET];
                format_time_prefix(ms, tbuf, sizeof(tbuf));
                snprintf(out, sizeof(out), "[%s] [%s] %s\n", tbuf, tag, line + offset);
                logger_write_raw(&log, out, false);
            }
        } else if (strncmp(line, "SUMMARY\n", 8) == 0) {
            logger_write_raw(&log, line + 8, false);
            logger_write_raw(&log, "\n", false);
        } else if (strncmp(line, "SHUTDOWN ", 9) == 0) {
            logger_event(&log, "SHUTDOWN", "Сервер завершил работу (%s)", line + 9);
            got_shutdown = true;
            exit_code = 0;
            break;
        }
    }

    if (g_stop) logger_event(&log, "STOP", "Наблюдатель отключён пользователем");
    if (!got_shutdown && exit_code == 0) udp_client_bye(&cli);
    udp_client_close(&cli);
    logger_close(&log);
    return exit_code;
}
