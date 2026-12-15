#ifndef GALLERY_IPC_FIFO_H
#define GALLERY_IPC_FIFO_H

#include "config.h"

#include <semaphore.h>
#include <stdbool.h>
#include <stdint.h>

/* Типы запросов посетитель -> вахтёр по общему каналу req.fifo. */
typedef enum FifoReqType {
    FIFO_REQ_ARRIVE = 1, FIFO_REQ_ENTER = 2, FIFO_REQ_VIEW = 3,
    FIFO_REQ_END_VIEW = 4, FIFO_REQ_LEAVE = 5
} FifoReqType;

/* Типы ответов вахтёр -> посетитель по личному каналу rep_<pid>.fifo. */
typedef enum FifoRepType {
    FIFO_REP_PERMIT = 1, FIFO_REP_CLOSED = 2, FIFO_REP_SHUTDOWN = 3,
    FIFO_REP_ACK = 4, FIFO_REP_VIEW_OK = 5
} FifoRepType;

/* Фиксированные сообщения (<< PIPE_BUF) для атомарного обмена через POSIX FIFO. */
typedef struct FifoRequest {
    int32_t type, visitor_id, pid, arg;
    uint32_t visited_mask, rng_state;
} FifoRequest;

typedef struct FifoReply {
    int32_t type, visitor_id, painting_id;
    int32_t num_paintings, view_min_ms, view_max_ms, delay_ms;
    uint32_t seed, rng_state;
} FifoReply;

/* Дескрипторы FIFO-каналов и именованных семафоров (уровень >8, без SHM). */
typedef struct FifoIpc {
    bool is_server; /* true у вахтёра (удаляет req.fifo и семафоры при выходе) */
    int req_fd, rep_fd, num_paintings;
    char session[GALLERY_SESSION_MAX + 1];
    char req_path[128], rep_path[128];
    sem_t *sem_req;                          /* мьютекс записи в общий req.fifo */
    sem_t *sem_gallery;                      /* контроль вместимости галереи */
    sem_t *sem_paint[GALLERY_MAX_PAINTINGS]; /* контроль мест у каждой картины */
} FifoIpc;

/* Инициализация, подключение, обмен сообщениями и освобождение ресурсов FIFO/семафоров. */
bool fifo_server_create(FifoIpc *ipc, const GalleryConfig *cfg);
bool fifo_client_connect(FifoIpc *ipc, const char *session, int timeout_ms);
bool fifo_client_open_paintings(FifoIpc *ipc, int num_paintings);
void fifo_ipc_close(FifoIpc *ipc);

bool fifo_server_reply(const char *session, int32_t pid, const FifoReply *rep);
bool fifo_client_send(FifoIpc *ipc, const FifoRequest *req);
bool fifo_sem_wait(sem_t *s, bool interruptible);

#endif
