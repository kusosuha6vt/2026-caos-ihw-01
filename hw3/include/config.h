#ifndef GALLERY_CONFIG_H
#define GALLERY_CONFIG_H

#include <stdbool.h>
#include <stdint.h>

enum {
    GALLERY_MAX_PAINTINGS = 32,
    GALLERY_MAX_CAPACITY = 500,
    GALLERY_MAX_PAINT_CAP = 100,
    GALLERY_MAX_VISITORS = 10000,
    GALLERY_SESSION_MAX = 12,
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

/* Параметры рабочего дня галереи (задаются из конфига и/или CLI). */
typedef struct GalleryConfig {
    int gallery_capacity;  /* макс. посетителей одновременно в галерее */
    int num_paintings;     /* число экспонируемых картин */
    int painting_capacity; /* макс. зрителей одновременно у одной картины */
    int total_visitors;    /* число посетителей; 0 = неограниченный режим */
    int arrival_min_ms, arrival_max_ms; /* интервал прибытия посетителей (мс) */
    int view_min_ms, view_max_ms;       /* продолжительность осмотра картины (мс) */
    PaintingStrategy strategy;          /* стратегия выбора следующей картины */
    BusyPolicy when_full;               /* переключение или ожидание при занятости */
    uint32_t seed;                      /* начальное зерно ГПСЧ xorshift32 */
    int delay_ms;                       /* доп. задержка отображения событий (мс) */
    int visitor_id;                     /* явный номер посетителя (--id, опционально) */
    bool quiet, show_help;              /* тихий режим / запрос справки */
    char session[GALLERY_SESSION_MAX + 1]; /* имя сессии для независимых процессов */
    char log_path[GALLERY_PATH_MAX];       /* путь к лог-файлу (опционально) */
} GalleryConfig;

void config_set_defaults(GalleryConfig *cfg);
bool config_parse_args(GalleryConfig *cfg, int argc, char **argv);
bool config_valid_session(const char *session);
const char *strategy_name(PaintingStrategy s);
const char *busy_policy_name(BusyPolicy p);
void config_print_help(const char *prog_name);

#endif
