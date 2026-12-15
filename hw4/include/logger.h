#ifndef GALLERY_LOGGER_H
#define GALLERY_LOGGER_H

#include "config.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Агрегированная статистика и счётчик нарушений инвариантов. */
typedef struct GalleryStats {
    int total_arrived, total_admitted, total_completed, total_rejected, total_interrupted;
    int total_views, entrance_waits, painting_waits, painting_switches;
    int peak_in_gallery, invariant_violations;
    int peak_painting_viewers[GALLERY_MAX_PAINTINGS];
} GalleryStats;

/* Контекст журналирования поверх файловых дескрипторов POSIX (open/write/close). */
typedef struct GalleryLogger {
    int log_fd;       /* дескриптор лог-файла или -1 */
    bool quiet;       /* если true, события не дублируются в stdout */
    int64_t start_ms; /* монотонная отметка старта (мс) */
} GalleryLogger;

int64_t monotonic_ms(void);
/* Устанавливает обработчик сигнала через sigaction без SA_RESTART. */
bool install_signal_handler(int sig, void (*handler)(int));
/* Надёжная запись ровно len байт по файловому дескриптору. */
bool fd_write_all(int fd, const void *buf, size_t len);
void fd_printf(int fd, const char *fmt, ...);

bool logger_init(GalleryLogger *log, const char *log_path, bool quiet,
                 bool truncate_log, int64_t start_ms);
void logger_close(GalleryLogger *log);
void logger_write_raw(const GalleryLogger *log, const char *text, bool force_stdout);
void logger_event(const GalleryLogger *log, const char *tag, const char *fmt, ...);
int logger_format_summary(char *buf, size_t cap, const GalleryConfig *cfg,
                          const GalleryStats *st, const char *mode_name,
                          const char *stop_reason);

#endif
