#include "config.h"
#include "logger.h"
#include "model.h"
#include "net.h"

#include <assert.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* Проверка фрагментации TCP по 1-3 байта и склейки нескольких строк в один пакет. */
static void test_tcp_framing(void) {
    int sp[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sp) == 0);
    assert(net_set_nonblock(sp[0]) && net_set_nonblock(sp[1]));

    const char *msg1 = "HELLO VISITOR 7\n";
    for (size_t i = 0; msg1[i]; i += 2) {
        size_t chunk = msg1[i + 1] ? 2 : 1;
        assert(write(sp[0], msg1 + i, chunk) == (ssize_t)chunk);
    }
    const char *glued = "ARRIVE\r\nENTER\nCHOOSE 2 1\n";
    assert(write(sp[0], glued, strlen(glued)) == (ssize_t)strlen(glued));

    NetInBuf in = {0};
    char line[PROTO_MAX_LINE];
    while (net_inbuf_read_once(&in, sp[1]) == NET_READ_OK) {}

    assert(net_inbuf_pop_line(&in, line, sizeof(line)) == 1 && strcmp(line, "HELLO VISITOR 7") == 0);
    assert(net_inbuf_pop_line(&in, line, sizeof(line)) == 1 && strcmp(line, "ARRIVE") == 0);
    assert(net_inbuf_pop_line(&in, line, sizeof(line)) == 1 && strcmp(line, "ENTER") == 0);
    assert(net_inbuf_pop_line(&in, line, sizeof(line)) == 1 && strcmp(line, "CHOOSE 2 1") == 0);
    assert(net_inbuf_pop_line(&in, line, sizeof(line)) == 0);

    /* Проверка отклонения слишком длинной строки без \n (> PROTO_MAX_LINE). */
    char huge[PROTO_MAX_LINE + 16];
    memset(huge, 'A', sizeof(huge));
    assert(write(sp[0], huge, sizeof(huge)) == (ssize_t)sizeof(huge));
    while (net_inbuf_read_once(&in, sp[1]) == NET_READ_OK) {}
    assert(net_inbuf_pop_line(&in, line, sizeof(line)) == -1);

    close(sp[0]);
    close(sp[1]);
}

/* Проверка кольцевого неблокирующего буфера отправки (wraparound и backpressure). */
static void test_outbuf_ring(void) {
    int sp[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sp) == 0);
    assert(net_set_nonblock(sp[0]) && net_set_nonblock(sp[1]));

    NetOutBuf ob;
    assert(net_outbuf_init(&ob, 32));
    assert(net_outbuf_push(&ob, "0123456789abcdef0123", 20, 100));
    assert(!net_outbuf_push(&ob, "0123456789abcdef", 16, 100)); /* backpressure: 20+16 > 32 */
    assert(net_outbuf_flush(&ob, sp[0], 105) == 0);
    assert(ob.len == 0 && ob.stall_since_ms == 0);

    /* Запись с переходом через границу кольцевого буфера (head=20, len=24, cap=32). */
    assert(net_outbuf_push(&ob, "ABCDEFGHIJKLMNOPQRSTUVWX", 24, 110));
    assert(net_outbuf_flush(&ob, sp[0], 115) == 0);

    char got[64] = {0};
    ssize_t n = read(sp[1], got, sizeof(got) - 1);
    assert(n == 44 && strcmp(got, "0123456789abcdef0123ABCDEFGHIJKLMNOPQRSTUVWX") == 0);

    net_outbuf_free(&ob);
    close(sp[0]);
    close(sp[1]);
}

/* Проверка CSV-кодирования и стратегий выбора следующей картины. */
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
    net_ignore_sigpipe();
    test_tcp_framing();
    test_outbuf_ring();
    test_csv_and_model();
    fd_printf(STDOUT_FILENO, "proto_test: OK (TCP framing, ring outbuf, CSV, model)\n");
    return 0;
}
