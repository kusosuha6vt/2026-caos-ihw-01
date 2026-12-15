#include "logger.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

int64_t monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000);
}

bool install_signal_handler(int sig, void (*handler)(int)) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; /* Без SA_RESTART для немедленного прерывания sem_wait/read/nanosleep. */
    return sigaction(sig, &sa, NULL) == 0;
}

bool fd_write_all(int fd, const void *buf, size_t len) {
    const char *p = (const char *)buf;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        p += (size_t)n;
        len -= (size_t)n;
    }
    return true;
}

bool fd_read_exact(int fd, void *buf, size_t len, bool interruptible) {
    char *p = (char *)buf;
    while (len > 0) {
        ssize_t n = read(fd, p, len);
        if (n < 0) {
            if (errno == EINTR && !interruptible) continue;
            return false;
        }
        if (n == 0) return false;
        p += (size_t)n;
        len -= (size_t)n;
    }
    return true;
}

void fd_printf(int fd, const char *fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0) {
        size_t len = (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1;
        (void)fd_write_all(fd, buf, len);
    }
}

bool logger_init(GalleryLogger *log, const char *log_path, bool quiet,
                 bool truncate_log, int64_t start_ms) {
    *log = (GalleryLogger){
        .log_fd = -1, .quiet = quiet,
        .start_ms = (start_ms > 0) ? start_ms : monotonic_ms()
    };
    if (log_path && log_path[0] != '\0') {
        int flags = O_WRONLY | O_CREAT | O_APPEND | (truncate_log ? O_TRUNC : 0);
        log->log_fd = open(log_path, flags, 0644);
        if (log->log_fd < 0) {
            fd_printf(STDERR_FILENO, "Ошибка открытия лога '%s': %s\n", log_path, strerror(errno));
            return false;
        }
    }
    return true;
}

void logger_close(GalleryLogger *log) {
    if (log->log_fd >= 0) {
        close(log->log_fd);
        log->log_fd = -1;
    }
}

void logger_event(const GalleryLogger *log, const char *tag, const char *fmt, ...) {
    int64_t t = monotonic_ms() - log->start_ms;
    if (t < 0) t = 0;

    char msg[512], line[768];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    int n = snprintf(line, sizeof(line), "[%02ld:%02ld.%03ld] [%s] %s\n",
                     (long)(t / 60000), (long)((t / 1000) % 60), (long)(t % 1000), tag, msg);
    if (n <= 0) return;
    size_t len = (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1;
    if (!log->quiet) (void)fd_write_all(STDOUT_FILENO, line, len);
    if (log->log_fd >= 0) (void)fd_write_all(log->log_fd, line, len);
}

void logger_print_summary(const GalleryLogger *log, const GalleryConfig *cfg,
                          const GalleryStats *st, const char *mode_name,
                          const char *stop_reason) {
    int peak_p = 0;
    for (int i = 0; i < cfg->num_paintings; ++i) {
        if (st->peak_painting_viewers[i] > peak_p) peak_p = st->peak_painting_viewers[i];
    }
    int violations = st->invariant_violations +
                     (st->peak_in_gallery > cfg->gallery_capacity) +
                     (peak_p > cfg->painting_capacity) +
                     (st->total_interrupted == 0 &&
                      st->total_views != st->total_completed * cfg->num_paintings);

    char buf[1536];
    int n = snprintf(buf, sizeof(buf),
                     "\n=== Итоги работы картинной галереи (%s) ===\n"
                     "Причина завершения:           %s\n"
                     "Параметры:                    вместимость=%d, картин=%d, мест у картины=%d\n"
                     "Стратегия / при занятости:    %s / %s\n"
                     "Прибыло посетителей:          %d\n"
                     "Допущено в галерею:           %d\n"
                     "Осмотрели все картины:        %d\n"
                     "Не вошли (вход закрыт):       %d\n"
                     "Прерваны сигналом:            %d\n"
                     "Всего осмотров картин:        %d (ожидалось для завершивших: %d)\n"
                     "Ожиданий у входа:             %d\n"
                     "Ожиданий у картин:            %d\n"
                     "Переключений на др. картину:  %d\n"
                     "Пик посетителей в галерее:    %d / %d\n"
                     "Пик зрителей у одной картины: %d / %d\n"
                     "Проверка инвариантов:         %s\n",
                     mode_name, stop_reason,
                     cfg->gallery_capacity, cfg->num_paintings, cfg->painting_capacity,
                     strategy_name(cfg->strategy), busy_policy_name(cfg->when_full),
                     st->total_arrived, st->total_admitted, st->total_completed,
                     st->total_rejected, st->total_interrupted,
                     st->total_views, st->total_completed * cfg->num_paintings,
                     st->entrance_waits, st->painting_waits, st->painting_switches,
                     st->peak_in_gallery, cfg->gallery_capacity,
                     peak_p, cfg->painting_capacity,
                     violations == 0 ? "ALL INVARIANTS OK" : "INVARIANT VIOLATION");
    if (n > 0) {
        size_t len = (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1;
        (void)fd_write_all(STDOUT_FILENO, buf, len);
        if (log->log_fd >= 0) (void)fd_write_all(log->log_fd, buf, len);
    }
}
