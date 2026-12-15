#ifndef GALLERY_CONFIG_H
#define GALLERY_CONFIG_H

#include <stdbool.h>
#include <stdint.h>

enum {
    GALLERY_MAX_PAINTINGS = 32,
    GALLERY_MAX_CAPACITY = 500,
    GALLERY_MAX_PAINT_CAP = 100,
    GALLERY_MAX_VISITORS = 10000,
    GALLERY_HOST_MAX = 128,
    GALLERY_PATH_MAX = 256
};

/* Стратегия выбора следующей неосмотренной картины. */
typedef enum PaintingStrategy {
    STRATEGY_RANDOM = 0,
    STRATEGY_SEQUENTIAL = 1,
    STRATEGY_LEAST_CROWDED = 2
} PaintingStrategy;

/* Поведение при занятой картине: временно переключиться или ждать. */
typedef enum BusyPolicy { BUSY_SWITCH = 0, BUSY_WAIT = 1 } BusyPolicy;

/* Общие параметры модели и UDP-подключения (конфиг + CLI). */
typedef struct GalleryConfig {
    int gallery_capacity;  /* макс. посетителей одновременно в галерее */
    int num_paintings;     /* число экспонируемых картин */
    int painting_capacity; /* макс. зрителей одновременно у одной картины */
    int total_visitors;    /* план посетителей на сервере; 0 = бесконечно */
    int arrival_min_ms, arrival_max_ms; /* интервал прибытия (мс) */
    int view_min_ms, view_max_ms;       /* длительность осмотра картины (мс) */
    PaintingStrategy strategy;          /* стратегия выбора картины */
    BusyPolicy when_full;               /* switch или wait при занятости */
    uint32_t seed;                      /* начальное зерно ГПСЧ xorshift32 */
    int delay_ms;                       /* доп. задержка для наглядности (мс) */
    char host[GALLERY_HOST_MAX];        /* IPv4/hostname сервера */
    int port;                           /* UDP-порт [1..65535] */
    int wait_sec;                       /* ожидание старта сервера клиентом (с) */
    int ttl_ms;                         /* таймаут неактивности UDP-сессии (мс) */
    int drop_pct;                       /* эмуляция потерь UDP-датаграмм [0..90]% */
    int visitor_id;                     /* явный номер посетителя (--id) */
    int count;                          /* число процессов в gallery_visitor */
    int id_from;                        /* стартовый id в пакетном режиме */
    bool no_board;                      /* отключить сводку в gallery_observer */
    bool quiet, show_help;              /* тихий режим / справка */
    char log_path[GALLERY_PATH_MAX];    /* путь к лог-файлу (опционально) */
} GalleryConfig;

void config_set_defaults(GalleryConfig *cfg);
bool config_parse_args(GalleryConfig *cfg, int argc, char **argv);
const char *strategy_name(PaintingStrategy s);
const char *busy_policy_name(BusyPolicy p);
void config_print_help(const char *prog_name);

#endif
