#ifndef GALLERY_SHM_ACTORS_H
#define GALLERY_SHM_ACTORS_H

#include "ipc_shm.h"
#include "logger.h"

#include <signal.h>

/* Цикл процесса-вахтёра (общий для уровней 4-5, 6 и 7-8). */
void watchman_shm_run(IpcShmContext *ctx, const GalleryLogger *log,
                      volatile sig_atomic_t *stop_flag,
                      volatile sig_atomic_t *close_flag);

/* Жизненный цикл процесса-посетителя (общий для уровней 4-5, 6 и 7-8). */
void visitor_shm_run(IpcShmContext *ctx, const GalleryLogger *log,
                     int explicit_id, volatile sig_atomic_t *stop_flag);

#endif
