#ifndef GALLERY_PROTO_H
#define GALLERY_PROTO_H

#include <stddef.h>

enum {
    PROTO_MAX_PACKET = 1440,        /* макс. размер одной UDP-датаграммы (< Ethernet MTU) */
    PROTO_MAX_OBSERVERS = 32,       /* макс. число одновременных UDP-наблюдателей */
    PROTO_RETRY_MS = 100,           /* интервал ретрансляции REQ и PUSH без ответа (мс) */
    PROTO_DEFAULT_TTL_MS = 2000,    /* таймаут неактивности UDP-сессии по умолчанию (мс) */
    PROTO_SHUTDOWN_FLUSH_MS = 800   /* общий дедлайн досылки SUMMARY/SHUTDOWN до ACK (мс) */
};

/* Авторитетные состояния жизненного цикла посетителя на сервере (переживают смену UDP-сессии). */
typedef enum VisitorState {
    VST_NEW = 0,
    VST_WAITING_ENTRANCE = 1,
    VST_PERMITTED = 2,
    VST_INSIDE = 3,
    VST_WAITING_PAINTING = 4,
    VST_VIEWING = 5,
    VST_LEFT = 6
} VisitorState;

/* Кодирует и декодирует массив целых чисел в компактную CSV-строку вида "0,2,1,0". */
void proto_format_csv(char *dst, size_t cap, const int *arr, int n);
int proto_parse_csv(const char *csv, int *arr, int max_n);

#endif
