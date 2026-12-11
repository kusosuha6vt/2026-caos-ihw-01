#include "config.h"
#include "ipc_shm.h"
#include "logger.h"
#include "shm_actors.h"

#include <signal.h>
#include <stdlib.h>

static volatile sig_atomic_t g_stop = 0;
static volatile sig_atomic_t g_close = 0;

static void on_stop(int sig) { (void)sig; g_stop = 1; }
static void on_close(int sig) { (void)sig; g_close = 1; }

int main(int argc, char **argv) {
    GalleryConfig cfg;
    if (!config_parse_args(&cfg, argc, argv)) return EXIT_FAILURE;
    if (cfg.show_help) { config_print_help(argv[0]); return EXIT_SUCCESS; }

    IpcShmContext ctx;
    GalleryLogger log;
    if (!ipc_shm_create(&ctx, &cfg, IPC_SEM_NAMED)) return EXIT_FAILURE;
    if (!logger_init(&log, cfg.log_path, cfg.quiet, true, ctx.shm->start_ms)) {
        ipc_shm_destroy(&ctx);
        return EXIT_FAILURE;
    }

    install_signal_handler(SIGINT, on_stop);
    install_signal_handler(SIGTERM, on_stop);
    install_signal_handler(SIGUSR1, on_close);

    ipc_sem_wait(&ctx, IPC_SEM_LOG, false);
    logger_event(&log, "WATCHMAN", "Сессия '%s' готова (SHM + именованные семафоры)", cfg.session);
    ipc_sem_post(&ctx, IPC_SEM_LOG);

    watchman_shm_run(&ctx, &log, &g_stop, &g_close);

    const char *reason = (g_stop || atomic_load(&ctx.shm->shutdown))
                             ? "прерывание сигналом SIGINT/SIGTERM"
                             : (g_close ? "закрытие входа по SIGUSR1 и выход всех посетителей"
                                        : "штатное завершение (все посетители вышли)");
    GalleryStats st = ctx.shm->stats;
    logger_print_summary(&log, &cfg, &st,
                         "7-8 баллов: независимые процессы + SHM + именованные семафоры", reason);
    logger_close(&log);
    ipc_shm_destroy(&ctx);
    return EXIT_SUCCESS;
}
