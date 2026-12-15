#include "config.h"
#include "logger.h"
#include "model.h"
#include "net.h"

#include <arpa/inet.h>
#include <assert.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int recv_wait(int fd, char *buf, size_t cap, struct sockaddr_in *from, int timeout_ms) {
    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    int rc = poll(&pfd, 1, timeout_ms);
    if (rc <= 0) return 0;
    return udp_recv_packet(fd, buf, cap, from);
}

static int bind_ephemeral_udp(int *port_out) {
    int fd = udp_bind_server("127.0.0.1", 0);
    assert(fd >= 0);
    struct sockaddr_in sin;
    socklen_t slen = sizeof(sin);
    assert(getsockname(fd, (struct sockaddr *)&sin, &slen) == 0);
    *port_out = (int)ntohs(sin.sin_port);
    assert(*port_out > 0);
    return fd;
}

/* Проверка PushQueue: ретрансляция при потере пакета, подавление дубликатов PUSH и FIFO-порядок. */
static void test_udp_pushq_and_dedup(void) {
    int port = 0;
    int srv_fd = bind_ephemeral_udp(&port);

    UdpClient cli;
    assert(udp_client_init(&cli, "127.0.0.1", port, 1500, NULL));

    /* Узнаём эфемерный адрес клиента на стороне сервера. */
    assert(udp_send_packet(cli.fd, &cli.server_addr, "PING %08x", cli.sess));
    char pkt[PROTO_MAX_PACKET + 1];
    struct sockaddr_in cli_peer;
    assert(recv_wait(srv_fd, pkt, sizeof(pkt), &cli_peer, 200) == 1);

    PushQueue pq = {0};
    /* Принудительно роняем первые отправки (100% -> 90%), проверяя ретрансляцию. */
    udp_init_fault_sim(90, 12345u);
    assert(pushq_enqueue(&pq, srv_fd, &cli_peer, cli.sess, 100, "SYNC 2 10 0"));
    assert(pushq_enqueue(&pq, srv_fd, &cli_peer, cli.sess, 100, "QUEUE 4,5"));
    assert(pushq_enqueue(&pq, srv_fd, &cli_peer, cli.sess, 100, "ADMIT"));

    /* Выключаем потери и эмулируем ретрансляцию + дубликат PUSH до обработки ACK. */
    udp_init_fault_sim(0, 1u);
    uint64_t retries = 0;
    pushq_tick(&pq, srv_fd, &cli_peer, cli.sess, 250, &retries);
    assert(retries >= 1);
    /* Повторный тик до чтения ACK создаёт намеренный дубликат PUSH #1 в сокете клиента. */
    pushq_tick(&pq, srv_fd, &cli_peer, cli.sess, 400, &retries);

    char msg[PROTO_MAX_PACKET];
    assert(udp_client_recv(&cli, msg, sizeof(msg), 300) == UDP_OK);
    assert(strcmp(msg, "SYNC 2 10 0") == 0);

    /* Клиент отправил ACK на PUSH #1 (и на его дубликат); продвигаем очередь сервера по ACK. */
    while (pq.len > 0) {
        struct sockaddr_in from;
        while (recv_wait(srv_fd, pkt, sizeof(pkt), &from, 50) == 1) {
            unsigned int asess = 0, aseq = 0;
            if (sscanf(pkt, "ACK %x %u", &asess, &aseq) == 2 && asess == cli.sess) {
                (void)pushq_on_ack(&pq, srv_fd, &cli_peer, cli.sess, aseq, 500);
            }
        }
        if (pq.len == 2) {
            assert(udp_client_recv(&cli, msg, sizeof(msg), 300) == UDP_OK);
            assert(strcmp(msg, "QUEUE 4,5") == 0);
        } else if (pq.len == 1) {
            assert(udp_client_recv(&cli, msg, sizeof(msg), 300) == UDP_OK);
            assert(strcmp(msg, "ADMIT") == 0);
        }
    }
    assert(pq.len == 0);

    pushq_free(&pq);
    udp_client_close(&cli);
    close(srv_fd);
}

/* Проверка фильтрации слишком длинных датаграмм (> PROTO_MAX_PACKET) и чужих session_id. */
static void test_oversized_and_stale_datagrams(void) {
    int port = 0;
    int srv_fd = bind_ephemeral_udp(&port);

    UdpClient cli;
    assert(udp_client_init(&cli, "127.0.0.1", port, 1000, NULL));

    /* Слишком большая датаграмма должна быть безопасно отброшена udp_recv_packet. */
    char huge[PROTO_MAX_PACKET + 64];
    memset(huge, 'X', sizeof(huge));
    assert(sendto(cli.fd, huge, sizeof(huge), 0,
                  (const struct sockaddr *)&cli.server_addr, sizeof(cli.server_addr)) > 0);

    char buf[PROTO_MAX_PACKET + 1];
    struct sockaddr_in from;
    assert(recv_wait(srv_fd, buf, sizeof(buf), &from, 50) == 0);

    /* Сообщение PUSH с чужим session_id должно игнорироваться клиентом. */
    assert(udp_send_packet(cli.fd, &cli.server_addr, "PING %08x", cli.sess));
    assert(recv_wait(srv_fd, buf, sizeof(buf), &from, 200) == 1);
    uint32_t wrong_sess = cli.sess ^ 0xDEADBEEFu;
    assert(udp_send_packet(srv_fd, &from, "PUSH %08x 1 PERMIT", wrong_sess));
    assert(udp_send_packet(srv_fd, &from, "OBS %08x 1 EVENT 10 ARRIVE ok", cli.sess));

    char msg[PROTO_MAX_PACKET];
    assert(udp_client_recv(&cli, msg, sizeof(msg), 200) == UDP_OK);
    assert(strcmp(msg, "EVENT 10 ARRIVE ok") == 0);

    udp_client_close(&cli);
    close(srv_fd);
}

/* Проверка CSV-кодирования, выбора следующей картины и IntQueue. */
static void test_csv_and_model(void) {
    int src[4] = {0, 3, 1, 2}, dst[4] = {0};
    char csv[64];
    proto_format_csv(csv, sizeof(csv), src, 4);
    assert(strcmp(csv, "0,3,1,2") == 0);
    assert(proto_parse_csv(csv, dst, 4) == 4);
    assert(dst[0] == 0 && dst[1] == 3 && dst[2] == 1 && dst[3] == 2);
    assert(proto_parse_csv("-", dst, 4) == 0);

    GalleryConfig cfg;
    config_set_defaults(&cfg);
    cfg.num_paintings = 4;
    cfg.painting_capacity = 2;
    cfg.strategy = STRATEGY_LEAST_CROWDED;
    int viewers[4] = {2, 2, 0, 1};
    uint32_t rng = 123u;
    assert(model_pick_painting(&cfg, 0u, -1, false, viewers, &rng) == 2);
    assert(model_pick_painting(&cfg, (1u << 2), -1, true, viewers, &rng) == 3);
    assert(model_pick_painting(&cfg, (1u << 2) | (1u << 3), -1, true, viewers, &rng) == -1);
    assert(model_pick_painting(&cfg, 0xFu, -1, false, viewers, &rng) == -1);

    IntQueue q = {0};
    assert(iq_push(&q, 10) && iq_push(&q, 20) && iq_push(&q, 10) && q.len == 2);
    iq_remove(&q, 10);
    assert(q.len == 1 && iq_pop(&q) == 20 && iq_pop(&q) == -1);
    iq_free(&q);
}

int main(void) {
    test_udp_pushq_and_dedup();
    test_oversized_and_stale_datagrams();
    test_csv_and_model();
    fd_printf(STDOUT_FILENO, "proto_test: OK (UDP PushQueue retry/dedup, packet bounds, CSV, model)\n");
    return 0;
}
