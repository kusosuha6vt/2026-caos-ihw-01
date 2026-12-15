#ifndef GALLERY_IPC_SHM_H
#define GALLERY_IPC_SHM_H

#include "config.h"
#include "logger.h"

#include <semaphore.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

enum {
    IPC_SEM_MUTEX = 0,        /* доступ к GalleryShm */
    IPC_SEM_LOG = 1,          /* сериализация журнала */
    IPC_SEM_WATCHMAN = 2,     /* пробуждение вахтёра */
    IPC_SEM_PERMIT = 3,       /* выдача разрешений у входа */
    IPC_SEM_PAINTING_BASE = 4,/* далее P семафоров картин */
    IPC_SEM_MAX = 4 + GALLERY_MAX_PAINTINGS
};

typedef enum IpcSemMode { IPC_SEM_UNNAMED = 0, IPC_SEM_NAMED = 1 } IpcSemMode;

#define GALLERY_SHM_MAGIC 0x47414C33u

/* Разделяемая память модели (без указателей; межпроцессные флаги — C11 atomic_int). */
typedef struct GalleryShm {
    uint32_t magic;            /* сигнатура валидности сегмента */
    atomic_int ready;          /* 1 после полной инициализации SHM и семафоров */
    GalleryConfig cfg;         /* параметры текущей сессии */
    int64_t start_ms;          /* время запуска для синхронных меток в журнале */
    int next_visitor_id;       /* автоинкремент номеров посетителей */
    int waiting_entrance;      /* число посетителей в очереди у входа */
    int granted_permits;       /* выданные, но ещё не забранные разрешения */
    atomic_int in_gallery;     /* текущее число посетителей внутри галереи */
    atomic_int entrance_closed;/* 1 после закрытия входа (лимит или SIGUSR1) */
    atomic_int shutdown;       /* 1 при прерывании по SIGINT/SIGTERM */
    int painting_viewers[GALLERY_MAX_PAINTINGS]; /* зрителей у каждой картины */
    int painting_waiters[GALLERY_MAX_PAINTINGS]; /* ожидающих у каждой картины */
    GalleryStats stats;
    sem_t unnamed_sems[IPC_SEM_MAX]; /* неименованные семафоры (только 4-5 баллов) */
} GalleryShm;

/* Локальные дескрипторы процесса для работы с SHM и набором семафоров. */
typedef struct IpcShmContext {
    IpcSemMode mode;
    bool is_owner;  /* владелец (создатель) удаляет SHM и семафоры при выходе */
    int num_sems, shm_fd;
    char session[GALLERY_SESSION_MAX + 1], shm_name[32];
    GalleryShm *shm;
    sem_t *sems[IPC_SEM_MAX];
} IpcShmContext;

/* Создание/подключение/освобождение SHM и семафоров. */
bool ipc_shm_create(IpcShmContext *ctx, const GalleryConfig *cfg, IpcSemMode mode);
bool ipc_shm_attach(IpcShmContext *ctx, const char *session, int timeout_ms);
void ipc_shm_destroy(IpcShmContext *ctx);

/* Обёртки над POSIX-семафорами с корректной обработкой EINTR. */
bool ipc_sem_wait(IpcShmContext *ctx, int idx, bool interruptible);
bool ipc_sem_trywait(IpcShmContext *ctx, int idx);
void ipc_sem_post(IpcShmContext *ctx, int idx);

/* Пробуждение всех заблокированных участников при SIGINT/SIGTERM и SIGUSR1. */
void ipc_shm_broadcast_shutdown(IpcShmContext *ctx);
void ipc_shm_close_entrance(IpcShmContext *ctx);

#endif
