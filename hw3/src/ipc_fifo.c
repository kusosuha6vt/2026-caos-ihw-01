#include "ipc_fifo.h"
#include "logger.h"
#include "model.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void fmt_sem(const char *sess, int kind, char out[32]) {
    if (kind == -2) snprintf(out, 32, "/g9_%s_r", sess);
    else if (kind == -1) snprintf(out, 32, "/g9_%s_g", sess);
    else snprintf(out, 32, "/g9_%s_p%d", sess, kind);
}

static sem_t *open_sem(const char *sess, int kind, bool create, unsigned int val) {
    char name[32];
    fmt_sem(sess, kind, name);
    sem_t *s = create ? sem_open(name, O_CREAT | O_EXCL, 0600, val) : sem_open(name, 0);
    if (s == SEM_FAILED) {
        fd_printf(STDERR_FILENO, "Ошибка sem_open('%s'): %s\n", name, strerror(errno));
        return NULL;
    }
    return s;
}

static void unlink_all_sems(const char *sess, int np) {
    char name[32];
    for (int k = -2; k < np; ++k) {
        fmt_sem(sess, k, name);
        (void)sem_unlink(name);
    }
}

bool fifo_sem_wait(sem_t *s, bool interruptible) {
    for (;;) {
        if (sem_wait(s) == 0) return true;
        if (errno != EINTR || interruptible) return false;
    }
}

/* Создаёт именованные семафоры и общий канал запросов req.fifo на стороне вахтёра. */
bool fifo_server_create(FifoIpc *ipc, const GalleryConfig *cfg) {
    *ipc = (FifoIpc){.is_server = true, .req_fd = -1, .rep_fd = -1, .num_paintings = cfg->num_paintings};
    snprintf(ipc->session, sizeof(ipc->session), "%s", cfg->session);
    snprintf(ipc->req_path, sizeof(ipc->req_path), "/tmp/gal9_%s_req.fifo", cfg->session);

    (void)unlink(ipc->req_path);
    unlink_all_sems(cfg->session, GALLERY_MAX_PAINTINGS);

    ipc->sem_req = open_sem(cfg->session, -2, true, 1u);
    ipc->sem_gallery = open_sem(cfg->session, -1, true, (unsigned int)cfg->gallery_capacity);
    if (!ipc->sem_req || !ipc->sem_gallery) { fifo_ipc_close(ipc); return false; }

    for (int i = 0; i < cfg->num_paintings; ++i) {
        ipc->sem_paint[i] = open_sem(cfg->session, i, true, (unsigned int)cfg->painting_capacity);
        if (!ipc->sem_paint[i]) { fifo_ipc_close(ipc); return false; }
    }

    /* Канал создаётся и открывается последним (сигнал готовности для клиентов). */
    if (mkfifo(ipc->req_path, 0600) != 0 || (ipc->req_fd = open(ipc->req_path, O_RDWR)) < 0) {
        fd_printf(STDERR_FILENO, "Ошибка FIFO '%s': %s\n", ipc->req_path, strerror(errno));
        fifo_ipc_close(ipc);
        return false;
    }
    return true;
}

/* Создаёт личный канал ответов rep_<pid>.fifo и ждёт открытия req.fifo вахтёром. */
bool fifo_client_connect(FifoIpc *ipc, const char *session, int timeout_ms) {
    *ipc = (FifoIpc){.req_fd = -1, .rep_fd = -1};
    snprintf(ipc->session, sizeof(ipc->session), "%s", session);
    snprintf(ipc->req_path, sizeof(ipc->req_path), "/tmp/gal9_%s_req.fifo", session);
    snprintf(ipc->rep_path, sizeof(ipc->rep_path), "/tmp/gal9_%s_rep_%ld.fifo",
             session, (long)getpid());

    (void)unlink(ipc->rep_path);
    if (mkfifo(ipc->rep_path, 0600) != 0 || (ipc->rep_fd = open(ipc->rep_path, O_RDWR)) < 0) {
        fifo_ipc_close(ipc);
        return false;
    }

    int64_t deadline = monotonic_ms() + timeout_ms;
    while ((ipc->req_fd = open(ipc->req_path, O_WRONLY | O_NONBLOCK)) < 0) {
        if ((errno != ENOENT && errno != ENXIO) || monotonic_ms() >= deadline ||
            !sleep_ms_interruptible(25)) {
            fifo_ipc_close(ipc);
            return false;
        }
    }
    int flags = fcntl(ipc->req_fd, F_GETFL, 0);
    if (flags >= 0) (void)fcntl(ipc->req_fd, F_SETFL, flags & ~O_NONBLOCK);

    ipc->sem_req = open_sem(session, -2, false, 0);
    ipc->sem_gallery = open_sem(session, -1, false, 0);
    if (!ipc->sem_req || !ipc->sem_gallery) { fifo_ipc_close(ipc); return false; }
    return true;
}

bool fifo_client_open_paintings(FifoIpc *ipc, int num_paintings) {
    ipc->num_paintings = num_paintings;
    for (int i = 0; i < num_paintings; ++i) {
        ipc->sem_paint[i] = open_sem(ipc->session, i, false, 0);
        if (!ipc->sem_paint[i]) return false;
    }
    return true;
}

void fifo_ipc_close(FifoIpc *ipc) {
    if (ipc->req_fd >= 0) { close(ipc->req_fd); ipc->req_fd = -1; }
    if (ipc->rep_fd >= 0) { close(ipc->rep_fd); ipc->rep_fd = -1; }
    if (ipc->is_server && ipc->req_path[0]) (void)unlink(ipc->req_path);
    if (!ipc->is_server && ipc->rep_path[0]) (void)unlink(ipc->rep_path);

    if (ipc->sem_req) { (void)sem_close(ipc->sem_req); ipc->sem_req = NULL; }
    if (ipc->sem_gallery) { (void)sem_close(ipc->sem_gallery); ipc->sem_gallery = NULL; }
    for (int i = 0; i < ipc->num_paintings; ++i) {
        if (ipc->sem_paint[i]) { (void)sem_close(ipc->sem_paint[i]); ipc->sem_paint[i] = NULL; }
    }
    if (ipc->is_server && ipc->session[0]) {
        unlink_all_sems(ipc->session, ipc->num_paintings ? ipc->num_paintings : GALLERY_MAX_PAINTINGS);
    }
}

/* Открывает личный FIFO клиента на время одной записи ответа (O(1) fd у вахтёра). */
bool fifo_server_reply(const char *session, int32_t pid, const FifoReply *rep) {
    char path[128];
    snprintf(path, sizeof(path), "/tmp/gal9_%s_rep_%ld.fifo", session, (long)pid);
    int fd = open(path, O_WRONLY | O_NONBLOCK);
    if (fd < 0) return false;
    bool ok = fd_write_all(fd, rep, sizeof(*rep));
    close(fd);
    return ok;
}

bool fifo_client_send(FifoIpc *ipc, const FifoRequest *req) {
    if (!fifo_sem_wait(ipc->sem_req, true)) return false;
    bool ok = fd_write_all(ipc->req_fd, req, sizeof(*req));
    (void)sem_post(ipc->sem_req);
    return ok;
}
