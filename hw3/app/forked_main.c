#include "config.h"
#include "ipc_shm.h"
#include "logger.h"
#include "model.h"
#include "shm_actors.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef GALLERY_NAMED_SEM
#define GALLERY_NAMED_SEM 0
#endif

static volatile sig_atomic_t g_stop = 0;
static volatile sig_atomic_t g_close = 0;

static void on_stop(int sig) { (void)sig; g_stop = 1; }
static void on_close(int sig) { (void)sig; g_close = 1; }

static void reap_nonblocking(void) {
    while (waitpid(-1, NULL, WNOHANG) > 0) {}
}

int main(int argc, char **argv) {
    GalleryConfig cfg;
    if (!config_parse_args(&cfg, argc, argv)) return EXIT_FAILURE;
    if (cfg.show_help) { config_print_help(argv[0]); return EXIT_SUCCESS; }

    snprintf(cfg.session, sizeof(cfg.session), "f%ld", (long)(getpid() % 100000));
    IpcSemMode mode = GALLERY_NAMED_SEM ? IPC_SEM_NAMED : IPC_SEM_UNNAMED;
    const char *label = (mode == IPC_SEM_NAMED)
                            ? "6 баллов: fork + SHM + именованные POSIX-семафоры"
                            : "4-5 баллов: fork + SHM + неименованные POSIX-семафоры";

    IpcShmContext ctx;
    GalleryLogger log;
    if (!ipc_shm_create(&ctx, &cfg, mode)) return EXIT_FAILURE;
    if (!logger_init(&log, cfg.log_path, cfg.quiet, true, ctx.shm->start_ms)) {
        ipc_shm_destroy(&ctx);
        return EXIT_FAILURE;
    }

    install_signal_handler(SIGINT, on_stop);
    install_signal_handler(SIGTERM, on_stop);
    install_signal_handler(SIGUSR1, on_close);

    /* Процесс-вахтёр. */
    pid_t watch_pid = fork();
    if (watch_pid < 0) {
        fd_printf(STDERR_FILENO, "Ошибка fork(): %s\n", strerror(errno));
        logger_close(&log);
        ipc_shm_destroy(&ctx);
        return EXIT_FAILURE;
    }
    if (watch_pid == 0) {
        ctx.is_owner = false;
        watchman_shm_run(&ctx, &log, &g_stop, &g_close);
        logger_close(&log);
        ipc_shm_destroy(&ctx);
        _exit(EXIT_SUCCESS);
    }

    /* Порождение процессов-посетителей через случайные интервалы. */
    uint32_t rng = cfg.seed ^ 0xA5A5A5A5u;
    for (int spawned = 0; !g_stop && !g_close && !atomic_load(&ctx.shm->entrance_closed); ) {
        if (cfg.total_visitors > 0 && spawned >= cfg.total_visitors) break;
        reap_nonblocking();

        pid_t vpid = fork();
        if (vpid < 0) {
            if (errno == EAGAIN) { (void)sleep_ms_interruptible(20); continue; }
            break;
        }
        if (vpid == 0) {
            ctx.is_owner = false;
            visitor_shm_run(&ctx, &log, spawned + 1, &g_stop);
            logger_close(&log);
            ipc_shm_destroy(&ctx);
            _exit(EXIT_SUCCESS);
        }
        spawned++;

        int pause = rng_range(&rng, cfg.arrival_min_ms, cfg.arrival_max_ms);
        for (int left = pause; left > 0 && !g_stop && !g_close && !atomic_load(&ctx.shm->entrance_closed); left -= 25) {
            (void)sleep_ms_interruptible(left > 25 ? 25 : left);
            reap_nonblocking();
        }
    }

    bool watch_alive = true, stop_sent = false, close_sent = false;
    for (;;) {
        if (g_stop && !stop_sent) {
            stop_sent = true;
            ipc_shm_broadcast_shutdown(&ctx);
            if (watch_alive) (void)kill(watch_pid, SIGTERM);
        } else if (g_close && !close_sent && !stop_sent) {
            close_sent = true;
            ipc_shm_close_entrance(&ctx);
            if (watch_alive) (void)kill(watch_pid, SIGUSR1);
        }
        pid_t w = waitpid(-1, NULL, 0);
        if (w == watch_pid) {
            watch_alive = false;
        } else if (w < 0) {
            if (errno == EINTR) continue;
            break; /* ECHILD: все дочерние процессы завершились */
        }
    }

    const char *reason = (g_stop || atomic_load(&ctx.shm->shutdown))
                             ? "прерывание сигналом SIGINT/SIGTERM"
                             : (g_close ? "закрытие входа по SIGUSR1 и выход всех посетителей"
                                        : "штатное завершение (все посетители вышли)");
    GalleryStats st = ctx.shm->stats;
    logger_print_summary(&log, &cfg, &st, label, reason);
    logger_close(&log);
    ipc_shm_destroy(&ctx);
    return EXIT_SUCCESS;
}
