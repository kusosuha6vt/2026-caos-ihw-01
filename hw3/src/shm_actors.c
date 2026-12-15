#include "shm_actors.h"
#include "model.h"

#include <stdarg.h>
#include <stdio.h>

/* Строгий порядок блокировок: SEM_MUTEX -> SEM_LOG (deadlock невозможен). */
static void shm_log(IpcShmContext *ctx, const GalleryLogger *log,
                    const char *tag, const char *fmt, ...) {
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    ipc_sem_wait(ctx, IPC_SEM_LOG, false);
    logger_event(log, tag, "%s", msg);
    ipc_sem_post(ctx, IPC_SEM_LOG);
}

static bool sleep_viewing(IpcShmContext *ctx, int ms, volatile sig_atomic_t *stop_flag) {
    for (int left = ms; left > 0; left -= 20) {
        if ((stop_flag && *stop_flag) || atomic_load(&ctx->shm->shutdown)) return false;
        (void)sleep_ms_interruptible(left > 20 ? 20 : left);
    }
    return !((stop_flag && *stop_flag) || atomic_load(&ctx->shm->shutdown));
}

void watchman_shm_run(IpcShmContext *ctx, const GalleryLogger *log,
                      volatile sig_atomic_t *stop_flag,
                      volatile sig_atomic_t *close_flag) {
    GalleryShm *shm = ctx->shm;
    bool close_announced = false;

    for (;;) {
        if (stop_flag && *stop_flag) { ipc_shm_broadcast_shutdown(ctx); break; }
        if (close_flag && *close_flag && !close_announced) {
            close_announced = true;
            ipc_shm_close_entrance(ctx);
            shm_log(ctx, log, "WATCHMAN", "Вход закрыт по SIGUSR1; ожидание выхода посетителей");
        }
        if (!ipc_sem_wait(ctx, IPC_SEM_MUTEX, false)) break;
        if (shm->shutdown) { ipc_sem_post(ctx, IPC_SEM_MUTEX); break; }

        int to_post = 0;
        while (!shm->entrance_closed && shm->waiting_entrance > 0 &&
               shm->in_gallery < shm->cfg.gallery_capacity) {
            shm->waiting_entrance--;
            shm->in_gallery++;
            shm->granted_permits++;
            shm->stats.total_admitted++;
            if (shm->in_gallery > shm->stats.peak_in_gallery) {
                shm->stats.peak_in_gallery = shm->in_gallery;
            }
            if (shm->in_gallery > shm->cfg.gallery_capacity) shm->stats.invariant_violations++;
            shm_log(ctx, log, "PERMIT",
                    "Вахтёр разрешил вход очередному посетителю (в галерее: %d/%d, в очереди: %d)",
                    (int)atomic_load(&shm->in_gallery), shm->cfg.gallery_capacity, shm->waiting_entrance);
            to_post++;
        }
        if (shm->entrance_closed && shm->waiting_entrance > 0) {
            to_post += shm->waiting_entrance;
            shm->waiting_entrance = 0;
        }
        if (shm->cfg.total_visitors > 0 && shm->stats.total_arrived >= shm->cfg.total_visitors &&
            shm->waiting_entrance == 0) {
            shm->entrance_closed = 1;
        }
        bool done = shm->entrance_closed && shm->in_gallery == 0 &&
                    shm->waiting_entrance == 0 && shm->granted_permits == 0;
        ipc_sem_post(ctx, IPC_SEM_MUTEX);

        for (int i = 0; i < to_post; ++i) ipc_sem_post(ctx, IPC_SEM_PERMIT);
        if (done) break;
        (void)ipc_sem_wait(ctx, IPC_SEM_WATCHMAN, true);
    }

    if (atomic_load(&shm->shutdown)) {
        for (int64_t end = monotonic_ms() + 400;
             atomic_load(&shm->in_gallery) > 0 && monotonic_ms() < end; ) {
            (void)sleep_ms_interruptible(15);
        }
    }
}

void visitor_shm_run(IpcShmContext *ctx, const GalleryLogger *log,
                     int explicit_id, volatile sig_atomic_t *stop_flag) {
    GalleryShm *shm = ctx->shm;
    const GalleryConfig cfg = shm->cfg;

    /* 1. Прибытие и очередь у входа. */
    if (!ipc_sem_wait(ctx, IPC_SEM_MUTEX, false)) return;
    int id = (explicit_id > 0) ? explicit_id : ++shm->next_visitor_id;
    shm->stats.total_arrived++;
    shm_log(ctx, log, "ARRIVE", "Посетитель #%d прибыл к галерее", id);

    if (shm->shutdown || shm->entrance_closed ||
        (cfg.total_visitors > 0 && shm->stats.total_arrived > cfg.total_visitors)) {
        shm->stats.total_rejected++;
        shm_log(ctx, log, "LEAVE", "Посетитель #%d ушёл от входа: приём закрыт", id);
        ipc_sem_post(ctx, IPC_SEM_MUTEX);
        ipc_sem_post(ctx, IPC_SEM_WATCHMAN);
        return;
    }
    bool full = shm->in_gallery >= cfg.gallery_capacity || shm->waiting_entrance > 0;
    shm->waiting_entrance++;
    if (full) {
        shm->stats.entrance_waits++;
        shm_log(ctx, log, "WAIT_ENTRANCE",
                "Посетитель #%d ожидает у входа (в галерее: %d/%d, в очереди: %d)",
                id, (int)atomic_load(&shm->in_gallery), cfg.gallery_capacity, shm->waiting_entrance);
    }
    ipc_sem_post(ctx, IPC_SEM_MUTEX);
    ipc_sem_post(ctx, IPC_SEM_WATCHMAN);

    bool sig_wake = !ipc_sem_wait(ctx, IPC_SEM_PERMIT, true);
    if (!ipc_sem_wait(ctx, IPC_SEM_MUTEX, false)) return;

    if (sig_wake || (stop_flag && *stop_flag) || shm->shutdown) {
        if (sig_wake && shm->waiting_entrance > 0) shm->waiting_entrance--;
        else if (!sig_wake && shm->granted_permits > 0) {
            shm->granted_permits--;
            if (shm->in_gallery > 0) shm->in_gallery--;
        }
        shm->stats.total_interrupted++;
        ipc_sem_post(ctx, IPC_SEM_MUTEX);
        ipc_sem_post(ctx, IPC_SEM_WATCHMAN);
        return;
    }
    if (shm->granted_permits <= 0) {
        shm->stats.total_rejected++;
        shm_log(ctx, log, "LEAVE", "Посетитель #%d покинул очередь: вход закрыт", id);
        ipc_sem_post(ctx, IPC_SEM_MUTEX);
        ipc_sem_post(ctx, IPC_SEM_WATCHMAN);
        return;
    }

    /* 2. Вход в галерею. */
    shm->granted_permits--;
    shm_log(ctx, log, "ENTER", "Посетитель #%d вошёл в галерею (в галерее: %d/%d)",
            id, (int)atomic_load(&shm->in_gallery), cfg.gallery_capacity);
    ipc_sem_post(ctx, IPC_SEM_MUTEX);
    if (cfg.delay_ms > 0) (void)sleep_ms_interruptible(cfg.delay_ms);

    /* 3. Осмотр всех картин. */
    uint32_t rng = cfg.seed ^ (uint32_t)(id * 2654435761u), mask = 0u;
    int viewed = 0;
    bool interrupted = false;

    while (viewed < cfg.num_paintings && !(stop_flag && *stop_flag) &&
           !atomic_load(&shm->shutdown)) {
        if (!ipc_sem_wait(ctx, IPC_SEM_MUTEX, false)) { interrupted = true; break; }
        if (shm->shutdown) { ipc_sem_post(ctx, IPC_SEM_MUTEX); interrupted = true; break; }

        int target = model_pick_painting(&cfg, mask, -1, false, shm->painting_viewers, &rng);
        if (target < 0) { ipc_sem_post(ctx, IPC_SEM_MUTEX); break; }
        shm_log(ctx, log, "CHOOSE", "Посетитель #%d выбрал картину #%d (зрителей: %d/%d)",
                id, target + 1, shm->painting_viewers[target], cfg.painting_capacity);

        bool got = ipc_sem_trywait(ctx, IPC_SEM_PAINTING_BASE + target);
        if (!got && cfg.when_full == BUSY_SWITCH) {
            int alt = model_pick_painting(&cfg, mask, target, true, shm->painting_viewers, &rng);
            if (alt >= 0 && ipc_sem_trywait(ctx, IPC_SEM_PAINTING_BASE + alt)) {
                shm->stats.painting_switches++;
                shm_log(ctx, log, "CHOOSE",
                        "Посетитель #%d переключился с картины #%d на свободную #%d",
                        id, target + 1, alt + 1);
                target = alt;
                got = true;
            }
        }
        if (!got) {
            shm->painting_waiters[target]++;
            shm->stats.painting_waits++;
            shm_log(ctx, log, "WAIT_PAINTING",
                    "Посетитель #%d ожидает место возле картины #%d (зрителей: %d/%d)",
                    id, target + 1, shm->painting_viewers[target], cfg.painting_capacity);
            ipc_sem_post(ctx, IPC_SEM_MUTEX);

            bool ok = ipc_sem_wait(ctx, IPC_SEM_PAINTING_BASE + target, true);
            if (!ipc_sem_wait(ctx, IPC_SEM_MUTEX, false)) {
                if (ok) ipc_sem_post(ctx, IPC_SEM_PAINTING_BASE + target);
                interrupted = true;
                break;
            }
            if (shm->painting_waiters[target] > 0) shm->painting_waiters[target]--;
            if (!ok || (stop_flag && *stop_flag) || shm->shutdown) {
                if (ok) ipc_sem_post(ctx, IPC_SEM_PAINTING_BASE + target);
                ipc_sem_post(ctx, IPC_SEM_MUTEX);
                interrupted = true;
                break;
            }
        }

        shm->painting_viewers[target]++;
        if (shm->painting_viewers[target] > shm->stats.peak_painting_viewers[target]) {
            shm->stats.peak_painting_viewers[target] = shm->painting_viewers[target];
        }
        if (shm->painting_viewers[target] > cfg.painting_capacity) shm->stats.invariant_violations++;
        shm_log(ctx, log, "START_VIEW",
                "Посетитель #%d начал осмотр картины #%d (зрителей: %d/%d)",
                id, target + 1, shm->painting_viewers[target], cfg.painting_capacity);
        ipc_sem_post(ctx, IPC_SEM_MUTEX);

        bool viewed_ok = sleep_viewing(ctx, rng_range(&rng, cfg.view_min_ms, cfg.view_max_ms), stop_flag);

        if (ipc_sem_wait(ctx, IPC_SEM_MUTEX, false)) {
            shm->painting_viewers[target]--;
            if (viewed_ok) {
                mask |= (1u << target);
                viewed++;
                shm->stats.total_views++;
                shm_log(ctx, log, "END_VIEW",
                        "Посетитель #%d закончил осмотр картины #%d (осмотрено: %d/%d)",
                        id, target + 1, viewed, cfg.num_paintings);
            }
            ipc_sem_post(ctx, IPC_SEM_PAINTING_BASE + target);
            ipc_sem_post(ctx, IPC_SEM_MUTEX);
        } else {
            ipc_sem_post(ctx, IPC_SEM_PAINTING_BASE + target);
            interrupted = true;
            break;
        }
        if (!viewed_ok) { interrupted = true; break; }
        if (cfg.delay_ms > 0) (void)sleep_ms_interruptible(cfg.delay_ms);
    }

    /* 4. Выход и освобождение места в галерее. */
    if (ipc_sem_wait(ctx, IPC_SEM_MUTEX, false)) {
        if (shm->in_gallery > 0) shm->in_gallery--;
        if (!interrupted && viewed == cfg.num_paintings) shm->stats.total_completed++;
        else shm->stats.total_interrupted++;
        shm_log(ctx, log, "LEAVE",
                "Посетитель #%d покинул галерею (осмотрено: %d/%d, в галерее: %d/%d)",
                id, viewed, cfg.num_paintings, (int)atomic_load(&shm->in_gallery), cfg.gallery_capacity);
        ipc_sem_post(ctx, IPC_SEM_MUTEX);
    }
    ipc_sem_post(ctx, IPC_SEM_WATCHMAN);
}
