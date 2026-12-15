#ifndef GALLERY_NET_H
#define GALLERY_NET_H

#include "proto.h"

#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum NetReadStatus {
    NET_READ_OK = 0,    /* получена строка или новые байты */
    NET_READ_AGAIN = 1, /* нет данных (EAGAIN) или истёк таймаут */
    NET_READ_EOF = 2,   /* удалённая сторона закрыла соединение */
    NET_READ_INTR = 3,  /* системный вызов прерван сигналом (EINTR) */
    NET_READ_ERR = 4    /* сетевая ошибка или переполнение длины строки */
} NetReadStatus;

/* Построчный входной буфер поверх потокового TCP-сокета. */
typedef struct NetInBuf {
    char data[NET_INBUF_CAP];
    size_t len;
} NetInBuf;

/* Ограниченный неблокирующий кольцевой буфер отправки (защита от медленных клиентов). */
typedef struct NetOutBuf {
    char *data;
    size_t cap;
    size_t head;
    size_t len;
    int64_t stall_since_ms;
} NetOutBuf;

void net_ignore_sigpipe(void);
bool net_set_nonblock(int fd);

/* Создание слушающего TCP-сокета (SO_REUSEADDR + O_NONBLOCK). */
int net_listen(const char *host, int port, int backlog);
/* Неблокирующий accept с TCP_NODELAY и строкой адреса "ip:port". */
int net_accept_client(int listen_fd, char *peer_buf, size_t peer_cap);
/* Подключение клиента с повтором до wait_sec секунд и TCP_NODELAY. */
int net_connect_retry(const char *host, int port, int wait_sec,
                      const volatile sig_atomic_t *stop_flag);

/* Низкоуровневая работа с входным буфером (используется и сервером, и клиентами). */
NetReadStatus net_inbuf_read_once(NetInBuf *in, int fd);
/* Возвращает 1 (строка извлечена), 0 (ждём байты), -1 (превышен PROTO_MAX_LINE). */
int net_inbuf_pop_line(NetInBuf *in, char *out, size_t out_cap);

/* Неблокирующая очередь отправки (используется сервером). */
bool net_outbuf_init(NetOutBuf *ob, size_t cap);
void net_outbuf_free(NetOutBuf *ob);
bool net_outbuf_push(NetOutBuf *ob, const char *data, size_t n, int64_t now_ms);
/* Возвращает 0 (очередь пуста), 1 (остались данные), -1 (фатальная ошибка записи). */
int net_outbuf_flush(NetOutBuf *ob, int fd, int64_t now_ms);

/* Клиентские помощники: отправка строки и чтение строки с таймаутом через poll(). */
bool net_send_line(int fd, const char *fmt, ...);
NetReadStatus net_recv_line_timeout(int fd, NetInBuf *in, char *line,
                                    size_t cap, int timeout_ms);

#endif
