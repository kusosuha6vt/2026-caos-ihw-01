#include "ipc_shm.h"
#include "model.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static void sem_name_for(const char *sess, int idx, char out[32]) {
    static const char keys[] = "mlwe";
    if (idx < IPC_SEM_PAINTING_BASE) {
        snprintf(out, 32, "/g_%s_%c", sess, keys[idx]);
    } else {
        snprintf(out, 32, "/g_%s_p%d", sess, idx - IPC_SEM_PAINTING_BASE);
    }
}

static unsigned int sem_init_val(const GalleryConfig *cfg, int idx) {
    if (idx <= IPC_SEM_LOG) return 1u;
    if (idx <= IPC_SEM_PERMIT) return 0u;
    return (unsigned int)cfg->painting_capacity;
}

static void unlink_named_sems(const char *sess, int n) {
    char name[32];
    for (int i = 0; i < n; ++i) {
        sem_name_for(sess, i, name);
        (void)sem_unlink(name);
    }
}

/* Создаёт сегмент разделяемой памяти и набор неименованных либо именованных семафоров. */
bool ipc_shm_create(IpcShmContext *ctx, const GalleryConfig *cfg, IpcSemMode mode) {
    *ctx = (IpcShmContext){
        .mode = mode, .is_owner = true,
        .num_sems = IPC_SEM_PAINTING_BASE + cfg->num_paintings, .shm_fd = -1
    };
    snprintf(ctx->session, sizeof(ctx->session), "%s", cfg->session);
    snprintf(ctx->shm_name, sizeof(ctx->shm_name), "/g_%s", cfg->session);

    (void)shm_unlink(ctx->shm_name);
    if (mode == IPC_SEM_NAMED) unlink_named_sems(cfg->session, IPC_SEM_MAX);

    ctx->shm_fd = shm_open(ctx->shm_name, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (ctx->shm_fd < 0 || ftruncate(ctx->shm_fd, (off_t)sizeof(GalleryShm)) != 0) {
        fd_printf(STDERR_FILENO, "Ошибка создания SHM '%s': %s\n", ctx->shm_name, strerror(errno));
        ipc_shm_destroy(ctx);
        return false;
    }
    void *ptr = mmap(NULL, sizeof(GalleryShm), PROT_READ | PROT_WRITE, MAP_SHARED, ctx->shm_fd, 0);
    if (ptr == MAP_FAILED) {
        fd_printf(STDERR_FILENO, "Ошибка mmap: %s\n", strerror(errno));
        ipc_shm_destroy(ctx);
        return false;
    }
    ctx->shm = (GalleryShm *)ptr;
    memset(ctx->shm, 0, sizeof(GalleryShm));
    ctx->shm->cfg = *cfg;
    ctx->shm->start_ms = monotonic_ms();

    for (int i = 0; i < ctx->num_sems; ++i) {
        unsigned int val = sem_init_val(cfg, i);
        if (mode == IPC_SEM_UNNAMED) {
#if defined(__APPLE__)
            fd_printf(STDERR_FILENO, "Ошибка: sem_init не поддерживается в macOS (запускайте в Linux).\n");
            (void)val;
            ipc_shm_destroy(ctx);
            return false;
#else
            if (sem_init(&ctx->shm->unnamed_sems[i], 1, val) != 0) {
                fd_printf(STDERR_FILENO, "Ошибка sem_init(%d): %s\n", i, strerror(errno));
                ipc_shm_destroy(ctx);
                return false;
            }
            ctx->sems[i] = &ctx->shm->unnamed_sems[i];
#endif
        } else {
            char name[32];
            sem_name_for(cfg->session, i, name);
            sem_t *s = sem_open(name, O_CREAT | O_EXCL, 0600, val);
            if (s == SEM_FAILED) {
                fd_printf(STDERR_FILENO, "Ошибка sem_open('%s'): %s\n", name, strerror(errno));
                ipc_shm_destroy(ctx);
                return false;
            }
            ctx->sems[i] = s;
        }
    }
    ctx->shm->magic = GALLERY_SHM_MAGIC;
    atomic_store_explicit(&ctx->shm->ready, 1, memory_order_release);
    return true;
}

/* Подключается к существующему сегменту SHM и ждёт флага готовности ready == 1. */
bool ipc_shm_attach(IpcShmContext *ctx, const char *session, int timeout_ms) {
    *ctx = (IpcShmContext){.mode = IPC_SEM_NAMED, .shm_fd = -1};
    snprintf(ctx->session, sizeof(ctx->session), "%s", session);
    snprintf(ctx->shm_name, sizeof(ctx->shm_name), "/g_%s", session);

    int64_t deadline = monotonic_ms() + timeout_ms;
    while ((ctx->shm_fd = shm_open(ctx->shm_name, O_RDWR, 0)) < 0) {
        if (errno != ENOENT || monotonic_ms() >= deadline || !sleep_ms_interruptible(25)) {
            fd_printf(STDERR_FILENO, "Ошибка подключения к SHM '%s': %s\n",
                      ctx->shm_name, strerror(errno));
            return false;
        }
    }

    struct stat st;
    while (fstat(ctx->shm_fd, &st) != 0 || (size_t)st.st_size < sizeof(GalleryShm)) {
        if (monotonic_ms() >= deadline || !sleep_ms_interruptible(20)) {
            ipc_shm_destroy(ctx);
            return false;
        }
    }
    void *ptr = mmap(NULL, sizeof(GalleryShm), PROT_READ | PROT_WRITE, MAP_SHARED, ctx->shm_fd, 0);
    if (ptr == MAP_FAILED) {
        ipc_shm_destroy(ctx);
        return false;
    }
    ctx->shm = (GalleryShm *)ptr;
    while (atomic_load_explicit(&ctx->shm->ready, memory_order_acquire) != 1 ||
           ctx->shm->magic != GALLERY_SHM_MAGIC) {
        if (monotonic_ms() >= deadline || !sleep_ms_interruptible(20)) {
            ipc_shm_destroy(ctx);
            return false;
        }
    }

    ctx->num_sems = IPC_SEM_PAINTING_BASE + ctx->shm->cfg.num_paintings;
    for (int i = 0; i < ctx->num_sems; ++i) {
        char name[32];
        sem_name_for(session, i, name);
        sem_t *s = sem_open(name, 0);
        if (s == SEM_FAILED) {
            ipc_shm_destroy(ctx);
            return false;
        }
        ctx->sems[i] = s;
    }
    return true;
}

void ipc_shm_destroy(IpcShmContext *ctx) {
    for (int i = 0; i < ctx->num_sems; ++i) {
        if (!ctx->sems[i]) continue;
        if (ctx->mode == IPC_SEM_UNNAMED) {
#if !defined(__APPLE__)
            if (ctx->is_owner) (void)sem_destroy(ctx->sems[i]);
#endif
        } else {
            (void)sem_close(ctx->sems[i]);
        }
        ctx->sems[i] = NULL;
    }
    if (ctx->is_owner && ctx->mode == IPC_SEM_NAMED && ctx->session[0]) {
        unlink_named_sems(ctx->session, ctx->num_sems ? ctx->num_sems : IPC_SEM_MAX);
    }
    if (ctx->shm && ctx->shm != MAP_FAILED) {
        (void)munmap(ctx->shm, sizeof(GalleryShm));
        ctx->shm = NULL;
    }
    if (ctx->shm_fd >= 0) {
        close(ctx->shm_fd);
        ctx->shm_fd = -1;
    }
    if (ctx->is_owner && ctx->shm_name[0]) (void)shm_unlink(ctx->shm_name);
}

bool ipc_sem_wait(IpcShmContext *ctx, int idx, bool interruptible) {
    for (;;) {
        if (sem_wait(ctx->sems[idx]) == 0) return true;
        if (errno != EINTR || interruptible) return false;
    }
}

bool ipc_sem_trywait(IpcShmContext *ctx, int idx) {
    for (;;) {
        if (sem_trywait(ctx->sems[idx]) == 0) return true;
        if (errno != EINTR) return false;
    }
}

void ipc_sem_post(IpcShmContext *ctx, int idx) { (void)sem_post(ctx->sems[idx]); }

/* Аварийное завершение: устанавливает shutdown и будит всех заблокированных участников. */
void ipc_shm_broadcast_shutdown(IpcShmContext *ctx) {
    if (!ctx->shm || !ctx->sems[IPC_SEM_MUTEX] || !ipc_sem_wait(ctx, IPC_SEM_MUTEX, false)) return;
    atomic_store(&ctx->shm->shutdown, 1);
    atomic_store(&ctx->shm->entrance_closed, 1);
    int w_ent = ctx->shm->waiting_entrance, np = ctx->shm->cfg.num_paintings;
    int pw[GALLERY_MAX_PAINTINGS];
    ctx->shm->waiting_entrance = 0;
    for (int i = 0; i < np; ++i) pw[i] = ctx->shm->painting_waiters[i];
    ipc_sem_post(ctx, IPC_SEM_MUTEX);

    for (int i = 0; i < w_ent; ++i) ipc_sem_post(ctx, IPC_SEM_PERMIT);
    for (int i = 0; i < np; ++i) {
        for (int k = 0; k < pw[i]; ++k) ipc_sem_post(ctx, IPC_SEM_PAINTING_BASE + i);
    }
    ipc_sem_post(ctx, IPC_SEM_WATCHMAN);
}

void ipc_shm_close_entrance(IpcShmContext *ctx) {
    if (!ctx->shm || !ctx->sems[IPC_SEM_MUTEX] || !ipc_sem_wait(ctx, IPC_SEM_MUTEX, false)) return;
    atomic_store(&ctx->shm->entrance_closed, 1);
    int w_ent = ctx->shm->waiting_entrance;
    ctx->shm->waiting_entrance = 0;
    ipc_sem_post(ctx, IPC_SEM_MUTEX);

    for (int i = 0; i < w_ent; ++i) ipc_sem_post(ctx, IPC_SEM_PERMIT);
    ipc_sem_post(ctx, IPC_SEM_WATCHMAN);
}
