#ifndef GALLERY_NET_H
#define GALLERY_NET_H

#include "proto.h"

#include <netinet/in.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum UdpStatus {
    UDP_OK = 0,    /* получен ответ REP или входящее сообщение PUSH/OBS */
    UDP_AGAIN = 1, /* истёк локальный таймаут ожидания (например, время осмотра картины) */
    UDP_INTR = 2,  /* ожидание прервано сигналом остановки (SIGINT/SIGTERM) */
    UDP_LOST = 3,  /* потеряна связь с сервером (исчерпаны ретраи / истёк TTL PONG) */
    UDP_ERR = 4    /* фатальная ошибка сокета */
} UdpStatus;

/* Элемент надёжной серверной очереди асинхронных уведомлений PUSH -> ACK. */
typedef struct PushItem {
    uint32_t seq;
    int64_t last_sent_ms;
    char msg[PROTO_MAX_PACKET];
} PushItem;

/* Поклиентская stop-and-wait очередь отправки PUSH-сообщений с ретрансляцией. */
typedef struct PushQueue {
    PushItem *items;
    int len, cap;
    uint32_t next_seq;
} PushQueue;

typedef struct UdpInboxItem {
    char text[PROTO_MAX_PACKET];
} UdpInboxItem;

/* Клиентский контекст надёжного обмена поверх одного неблокирующего UDP-сокета. */
typedef struct UdpClient {
    int fd;
    struct sockaddr_in server_addr;
    uint32_t sess;
    uint32_t next_req_seq;
    uint32_t last_push_seq;
    uint32_t last_obs_seq;
    int ttl_ms;
    int64_t last_rx_ms;
    int64_t last_ping_ms;
    const volatile sig_atomic_t *stop_flag;
    UdpInboxItem *inbox;
    int inbox_len, inbox_cap;
} UdpClient;

/* Настройка эмулятора потерь UDP-пакетов (--drop-pct или GALLERY_UDP_DROP_PCT). */
void udp_init_fault_sim(int drop_pct, uint32_t seed);
uint64_t udp_dropped_packets(void);

/* Открытие неблокирующих IPv4 UDP-сокетов и работа с адресами sockaddr_in. */
int udp_bind_server(const char *host, int port);
int udp_open_client(const char *host, int port, struct sockaddr_in *server_out);
bool udp_same_addr(const struct sockaddr_in *a, const struct sockaddr_in *b);
void udp_format_addr(const struct sockaddr_in *a, char *buf, size_t cap);

/* Отправка и приём одной самодостаточной текстовой датаграммы через sendto/recvfrom. */
bool udp_send_packet(int fd, const struct sockaddr_in *to, const char *fmt, ...);
/* Возвращает 1 (пакет принят), 0 (нет пакетов / отброшен), -1 (EINTR или ошибка сокета). */
int udp_recv_packet(int fd, char *buf, size_t cap, struct sockaddr_in *from);

/* Надёжная серверная очередь PUSH -> ACK. */
void pushq_free(PushQueue *q);
void pushq_reset(PushQueue *q, bool reset_seq);
bool pushq_enqueue(PushQueue *q, int fd, const struct sockaddr_in *peer,
                   uint32_t sess, int64_t now_ms, const char *fmt, ...);
bool pushq_on_ack(PushQueue *q, int fd, const struct sockaddr_in *peer,
                  uint32_t sess, uint32_t ack_seq, int64_t now_ms);
void pushq_tick(PushQueue *q, int fd, const struct sockaddr_in *peer,
                uint32_t sess, int64_t now_ms, uint64_t *retry_counter);

/* Клиентские операции: инициализация, REQ/REP с ретраями, приём PUSH/OBS + PING/PONG, BYE. */
bool udp_client_init(UdpClient *c, const char *host, int port, int ttl_ms,
                     const volatile sig_atomic_t *stop_flag);
void udp_client_bye(UdpClient *c);
void udp_client_close(UdpClient *c);
UdpStatus udp_client_request(UdpClient *c, int timeout_ms, char *rep_out,
                             size_t rep_cap, const char *fmt, ...);
UdpStatus udp_client_recv(UdpClient *c, char *msg_out, size_t msg_cap, int timeout_ms);

#endif
