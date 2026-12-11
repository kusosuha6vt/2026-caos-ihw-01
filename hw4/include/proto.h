#ifndef GALLERY_PROTO_H
#define GALLERY_PROTO_H

#include <stddef.h>

enum {
    PROTO_MAX_LINE = 1024,          /* макс. длина одного строкового сообщения с \n */
    NET_INBUF_CAP = 2048,           /* размер входного буфера одного TCP-соединения */
    NET_OUTBUF_CAP = 65536,         /* размер неблокирующей очереди отправки клиента */
    PROTO_MAX_OBSERVERS = 32,       /* макс. одновременных наблюдателей */
    PROTO_HANDSHAKE_MS = 10000,     /* таймаут ожидания HELLO после accept (мс) */
    PROTO_STALL_MS = 3000,          /* таймаут застрявшего вывода медленного клиента (мс) */
    PROTO_SHUTDOWN_FLUSH_MS = 800   /* макс. время досылки SHUTDOWN при остановке сервера */
};

/* Авторитетные состояния жизненного цикла посетителя на сервере (переживают reconnect). */
typedef enum VisitorState {
    VST_NEW = 0,
    VST_WAITING_ENTRANCE = 1,
    VST_PERMITTED = 2,
    VST_INSIDE = 3,
    VST_WAITING_PAINTING = 4,
    VST_VIEWING = 5,
    VST_LEFT = 6
} VisitorState;

/* Кодирует и декодирует массив чисел в CSV-строку вида "0,2,1,0". */
void proto_format_csv(char *dst, size_t cap, const int *arr, int n);
int proto_parse_csv(const char *csv, int *arr, int max_n);

#endif
