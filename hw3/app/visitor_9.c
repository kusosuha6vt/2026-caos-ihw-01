#include "config.h"
#include "ipc_fifo.h"
#include "logger.h"
#include "model.h"

#include <signal.h>
#include <stdlib.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;
static void on_stop(int sig) { (void)sig; g_stop = 1; }

static bool rpc(FifoIpc *ipc, const FifoRequest *req, FifoReply *rep) {
    return fifo_client_send(ipc, req) && fd_read_exact(ipc->rep_fd, rep, sizeof(*rep), true);
}

int main(int argc, char **argv) {
    GalleryConfig cli;
    if (!config_parse_args(&cli, argc, argv)) return EXIT_FAILURE;
    if (cli.show_help) { config_print_help(argv[0]); return EXIT_SUCCESS; }

    install_signal_handler(SIGPIPE, SIG_IGN);
    install_signal_handler(SIGINT, on_stop);
    install_signal_handler(SIGTERM, on_stop);

    FifoIpc ipc;
    if (!fifo_client_connect(&ipc, cli.session, 15000)) return EXIT_FAILURE;

    int32_t pid = (int32_t)getpid();
    FifoReply rep;
    FifoRequest req = {.type = FIFO_REQ_ARRIVE, .visitor_id = cli.visitor_id, .pid = pid};
    if (!rpc(&ipc, &req, &rep) || rep.type != FIFO_REP_PERMIT) {
        fifo_ipc_close(&ipc);
        return EXIT_SUCCESS;
    }

    int32_t id = rep.visitor_id;
    int np = rep.num_paintings, vmin = rep.view_min_ms, vmax = rep.view_max_ms, delay = rep.delay_ms;
    uint32_t rng = rep.seed ^ (uint32_t)(id * 2654435761u), mask = 0u;
    int viewed = 0;
    bool interrupted = false;

    bool has_gal_sem = false;
    if (fifo_client_open_paintings(&ipc, np) && fifo_sem_wait(ipc.sem_gallery, true)) {
        has_gal_sem = true;
    } else {
        /* Разрешение уже выдано вахтёром: гарантированно возвращаем слот в галерее. */
        interrupted = true;
    }

    if (!interrupted) {
        req = (FifoRequest){.type = FIFO_REQ_ENTER, .visitor_id = id, .pid = pid};
        if (!rpc(&ipc, &req, &rep) || rep.type == FIFO_REP_SHUTDOWN) {
            interrupted = true;
        }
    }

    /* Осмотр всех картин с освобождением семафора картины ДО отправки END_VIEW. */
    while (!interrupted && viewed < np && !g_stop) {
        req = (FifoRequest){.type = FIFO_REQ_VIEW, .visitor_id = id, .pid = pid,
                            .visited_mask = mask, .rng_state = rng};
        if (!rpc(&ipc, &req, &rep) || rep.type != FIFO_REP_VIEW_OK) { interrupted = true; break; }
        int p = rep.painting_id;
        rng = rep.rng_state;

        if (!fifo_sem_wait(ipc.sem_paint[p], true)) {
            req = (FifoRequest){.type = FIFO_REQ_END_VIEW, .visitor_id = id, .pid = pid, .arg = p};
            (void)fifo_client_send(&ipc, &req);
            interrupted = true;
            break;
        }
        bool ok = sleep_ms_interruptible(rng_range(&rng, vmin, vmax)) && !g_stop;
        (void)sem_post(ipc.sem_paint[p]);
        if (ok) { mask |= (1u << p); viewed++; }

        req = (FifoRequest){.type = FIFO_REQ_END_VIEW, .visitor_id = id, .pid = pid,
                            .arg = p, .visited_mask = ok ? (uint32_t)viewed : 0u};
        if (!rpc(&ipc, &req, &rep) || rep.type == FIFO_REP_SHUTDOWN || !ok) {
            interrupted = true;
            break;
        }
        if (delay > 0 && !g_stop) (void)sleep_ms_interruptible(delay);
    }

    /* Освобождение семафора вместимости галереи ДО отправки LEAVE вахтёру. */
    if (has_gal_sem) (void)sem_post(ipc.sem_gallery);
    req = (FifoRequest){.type = FIFO_REQ_LEAVE, .visitor_id = id, .pid = pid,
                        .arg = (!interrupted && viewed == np) ? 1 : 0,
                        .visited_mask = (uint32_t)viewed};
    if (g_stop) (void)fifo_client_send(&ipc, &req);
    else (void)rpc(&ipc, &req, &rep);

    fifo_ipc_close(&ipc);
    return EXIT_SUCCESS;
}
