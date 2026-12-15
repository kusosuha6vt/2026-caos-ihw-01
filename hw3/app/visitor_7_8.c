#include "config.h"
#include "ipc_shm.h"
#include "logger.h"
#include "shm_actors.h"

#include <signal.h>
#include <stdlib.h>

static volatile sig_atomic_t g_stop = 0;
static void on_stop(int sig) { (void)sig; g_stop = 1; }

int main(int argc, char **argv) {
    GalleryConfig cli;
    if (!config_parse_args(&cli, argc, argv)) return EXIT_FAILURE;
    if (cli.show_help) { config_print_help(argv[0]); return EXIT_SUCCESS; }

    install_signal_handler(SIGINT, on_stop);
    install_signal_handler(SIGTERM, on_stop);

    IpcShmContext ctx;
    if (!ipc_shm_attach(&ctx, cli.session, 15000)) return EXIT_FAILURE;

    const char *log_path = cli.log_path[0] ? cli.log_path : ctx.shm->cfg.log_path;
    GalleryLogger log;
    if (!logger_init(&log, log_path, cli.quiet || ctx.shm->cfg.quiet, false, ctx.shm->start_ms)) {
        ipc_shm_destroy(&ctx);
        return EXIT_FAILURE;
    }

    visitor_shm_run(&ctx, &log, cli.visitor_id, &g_stop);
    logger_close(&log);
    ipc_shm_destroy(&ctx);
    return EXIT_SUCCESS;
}
