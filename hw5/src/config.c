#include "config.h"
#include "logger.h"
#include "proto.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

void config_set_defaults(GalleryConfig *cfg) {
    *cfg = (GalleryConfig){
        .gallery_capacity = 10, .num_paintings = 5, .painting_capacity = 3,
        .total_visitors = 120, .arrival_min_ms = 20, .arrival_max_ms = 60,
        .view_min_ms = 30, .view_max_ms = 80, .strategy = STRATEGY_RANDOM,
        .when_full = BUSY_SWITCH, .seed = 42u, .delay_ms = 0,
        .host = "127.0.0.1", .port = 5050, .wait_sec = 5,
        .ttl_ms = PROTO_DEFAULT_TTL_MS, .drop_pct = 0,
        .visitor_id = 0, .count = 1, .id_from = 0
    };
}

const char *strategy_name(PaintingStrategy s) {
    static const char *names[] = {"random", "sequential", "least_crowded"};
    return (s >= 0 && s <= STRATEGY_LEAST_CROWDED) ? names[s] : "unknown";
}

const char *busy_policy_name(BusyPolicy p) {
    return (p == BUSY_WAIT) ? "wait" : "switch";
}

static bool parse_int(const char *s, int *out) {
    char *end = NULL;
    errno = 0;
    long v = (s && *s) ? strtol(s, &end, 10) : 0;
    if (!s || !*s || errno != 0 || *end != '\0' || v < INT_MIN || v > INT_MAX) {
        return false;
    }
    *out = (int)v;
    return true;
}

static char *trim(char *s) {
    while (*s && isspace((unsigned char)*s)) ++s;
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1])) s[--n] = '\0';
    return s;
}

static bool valid_host(const char *h) {
    size_t len = h ? strlen(h) : 0;
    if (len == 0 || len >= GALLERY_HOST_MAX) return false;
    for (size_t i = 0; i < len; ++i) {
        unsigned char c = (unsigned char)h[i];
        if (c <= 32 || c >= 127) return false;
    }
    return true;
}

/* Единая функция применения параметра (из конфига и из аргументов CLI). */
static bool apply_kv(GalleryConfig *c, const char *k, const char *v) {
    if (strcmp(k, "gallery_capacity") == 0) return parse_int(v, &c->gallery_capacity);
    if (strcmp(k, "num_paintings") == 0 || strcmp(k, "paintings") == 0) return parse_int(v, &c->num_paintings);
    if (strcmp(k, "painting_capacity") == 0) return parse_int(v, &c->painting_capacity);
    if (strcmp(k, "total_visitors") == 0 || strcmp(k, "visitors") == 0) return parse_int(v, &c->total_visitors);
    if (strcmp(k, "arrival_min_ms") == 0) return parse_int(v, &c->arrival_min_ms);
    if (strcmp(k, "arrival_max_ms") == 0) return parse_int(v, &c->arrival_max_ms);
    if (strcmp(k, "view_min_ms") == 0) return parse_int(v, &c->view_min_ms);
    if (strcmp(k, "view_max_ms") == 0) return parse_int(v, &c->view_max_ms);
    if (strcmp(k, "delay_ms") == 0) return parse_int(v, &c->delay_ms);
    if (strcmp(k, "port") == 0) return parse_int(v, &c->port);
    if (strcmp(k, "wait") == 0) return parse_int(v, &c->wait_sec);
    if (strcmp(k, "ttl_ms") == 0) return parse_int(v, &c->ttl_ms);
    if (strcmp(k, "drop_pct") == 0) return parse_int(v, &c->drop_pct);
    if (strcmp(k, "id") == 0) return parse_int(v, &c->visitor_id) && c->visitor_id > 0;
    if (strcmp(k, "count") == 0) return parse_int(v, &c->count);
    if (strcmp(k, "id_from") == 0) return parse_int(v, &c->id_from) && c->id_from > 0;
    if (strcmp(k, "host") == 0) {
        if (!valid_host(v)) return false;
        snprintf(c->host, sizeof(c->host), "%s", v);
        return true;
    }
    if (strcmp(k, "seed") == 0) {
        char *end = NULL;
        errno = 0;
        unsigned long u = (v && *v && *v != '-') ? strtoul(v, &end, 10) : 0;
        if (!v || !*v || *v == '-' || errno != 0 || *end != '\0' || u > UINT32_MAX) return false;
        c->seed = (uint32_t)u;
        return true;
    }
    if (strcmp(k, "strategy") == 0) {
        if (strcmp(v, "random") == 0) { c->strategy = STRATEGY_RANDOM; return true; }
        if (strcmp(v, "sequential") == 0) { c->strategy = STRATEGY_SEQUENTIAL; return true; }
        if (strcmp(v, "least_crowded") == 0) { c->strategy = STRATEGY_LEAST_CROWDED; return true; }
        return false;
    }
    if (strcmp(k, "when_full") == 0) {
        if (strcmp(v, "switch") == 0) { c->when_full = BUSY_SWITCH; return true; }
        if (strcmp(v, "wait") == 0) { c->when_full = BUSY_WAIT; return true; }
        return false;
    }
    if (strcmp(k, "log") == 0 || strcmp(k, "log_path") == 0) {
        if (!v || !v[0]) return false;
        snprintf(c->log_path, sizeof(c->log_path), "%s", v);
        return true;
    }
    if (strcmp(k, "quiet") == 0) {
        if (strcmp(v, "true") == 0 || strcmp(v, "1") == 0) { c->quiet = true; return true; }
        if (strcmp(v, "false") == 0 || strcmp(v, "0") == 0) { c->quiet = false; return true; }
        return false;
    }
    return false;
}

/* Чтение конфига через файловые дескрипторы POSIX (open/read/close). */
static bool load_config_file(GalleryConfig *cfg, const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        fd_printf(STDERR_FILENO, "Ошибка открытия '%s': %s\n", path, strerror(errno));
        return false;
    }
    char buf[8192];
    size_t total = 0;
    for (;;) {
        ssize_t n = read(fd, buf + total, sizeof(buf) - 1 - total);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) { close(fd); return false; }
        if (n == 0) break;
        total += (size_t)n;
        if (total >= sizeof(buf) - 1) { close(fd); return false; }
    }
    close(fd);
    buf[total] = '\0';

    int line_no = 0;
    for (char *p = buf; *p; ) {
        ++line_no;
        char *nl = strchr(p, '\n');
        if (nl) *nl = '\0';
        char *hash = strchr(p, '#');
        if (hash) *hash = '\0';
        char *line = trim(p);
        if (*line) {
            char *eq = strchr(line, '=');
            if (!eq) {
                fd_printf(STDERR_FILENO, "Ошибка %s:%d: ожидается key = value\n", path, line_no);
                return false;
            }
            *eq = '\0';
            if (!apply_kv(cfg, trim(line), trim(eq + 1))) {
                fd_printf(STDERR_FILENO, "Ошибка %s:%d: неверный параметр\n", path, line_no);
                return false;
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    return true;
}

static const char *flag_to_key(const char *arg) {
    static const struct { const char *sh, *lg, *key; } map[] = {
        {"-H", "--host", "host"},
        {"-P", "--port", "port"},
        {NULL, "--wait", "wait"},
        {NULL, "--ttl-ms", "ttl_ms"},
        {NULL, "--drop-pct", "drop_pct"},
        {"-g", "--gallery-capacity", "gallery_capacity"},
        {"-p", "--paintings", "num_paintings"},
        {"-m", "--painting-capacity", "painting_capacity"},
        {"-n", "--visitors", "total_visitors"},
        {NULL, "--arrival-min", "arrival_min_ms"},
        {NULL, "--arrival-max", "arrival_max_ms"},
        {NULL, "--view-min", "view_min_ms"},
        {NULL, "--view-max", "view_max_ms"},
        {"-s", "--strategy", "strategy"},
        {"-w", "--when-full", "when_full"},
        {NULL, "--seed", "seed"},
        {NULL, "--delay-ms", "delay_ms"},
        {"-l", "--log", "log_path"},
        {NULL, "--id", "id"},
        {NULL, "--count", "count"},
        {NULL, "--id-from", "id_from"}
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); ++i) {
        if ((map[i].sh && strcmp(arg, map[i].sh) == 0) || strcmp(arg, map[i].lg) == 0) {
            return map[i].key;
        }
    }
    return NULL;
}

static bool config_validate(const GalleryConfig *c) {
    bool ok = c->gallery_capacity >= 1 && c->gallery_capacity <= GALLERY_MAX_CAPACITY &&
              c->num_paintings >= 1 && c->num_paintings <= GALLERY_MAX_PAINTINGS &&
              c->painting_capacity >= 1 && c->painting_capacity <= GALLERY_MAX_PAINT_CAP &&
              c->total_visitors >= 0 && c->total_visitors <= GALLERY_MAX_VISITORS &&
              c->arrival_min_ms >= 0 && c->arrival_max_ms >= c->arrival_min_ms &&
              c->view_min_ms >= 0 && c->view_max_ms >= c->view_min_ms &&
              c->delay_ms >= 0 && c->delay_ms <= 5000 &&
              valid_host(c->host) && c->port >= 1 && c->port <= 65535 &&
              c->wait_sec >= 0 && c->wait_sec <= 120 &&
              c->ttl_ms >= 300 && c->ttl_ms <= 60000 &&
              c->drop_pct >= 0 && c->drop_pct <= 90 &&
              c->visitor_id >= 0 && c->visitor_id <= GALLERY_MAX_VISITORS &&
              c->count >= 0 && c->count <= GALLERY_MAX_VISITORS &&
              c->id_from >= 0 && c->id_from <= GALLERY_MAX_VISITORS;
    if (!ok) {
        fd_printf(STDERR_FILENO, "Ошибка: некорректные значения параметров конфигурации\n");
    }
    return ok;
}

bool config_parse_args(GalleryConfig *cfg, int argc, char **argv) {
    config_set_defaults(cfg);
    /* Сначала загружаем конфиг-файл, чтобы аргументы CLI имели приоритет. */
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            cfg->show_help = true;
            return true;
        }
        if (strcmp(argv[i], "-c") == 0 || strcmp(argv[i], "--config") == 0) {
            if (i + 1 >= argc || !load_config_file(cfg, argv[++i])) return false;
        }
    }
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "-c") == 0 || strcmp(argv[i], "--config") == 0) { ++i; continue; }
        if (strcmp(argv[i], "-q") == 0 || strcmp(argv[i], "--quiet") == 0) { cfg->quiet = true; continue; }
        if (strcmp(argv[i], "--no-board") == 0) { cfg->no_board = true; continue; }
        const char *key = flag_to_key(argv[i]);
        if (!key || i + 1 >= argc || !apply_kv(cfg, key, argv[i + 1])) {
            fd_printf(STDERR_FILENO, "Ошибка аргумента: '%s'\n", argv[i]);
            return false;
        }
        ++i;
    }
    return config_validate(cfg);
}

void config_print_help(const char *prog) {
    fd_printf(STDOUT_FILENO,
              "Использование: %s [ОПЦИИ]\n"
              "Сетевые параметры UDP:\n"
              "  -H, --host IP/HOST        адрес сервера (по умолч. 127.0.0.1; 0.0.0.0 для сети)\n"
              "  -P, --port PORT           UDP-порт [1..65535] (по умолч. 5050)\n"
              "      --wait SEC            ожидание запуска сервера клиентом [0..120]\n"
              "      --ttl-ms MS           таймаут живучести UDP-сессии [300..60000] (по умолч. 2000)\n"
              "      --drop-pct PCT        эмуляция потерь UDP-датаграмм [0..90]%%\n"
              "Параметры модели (gallery_server и опционально gallery_visitor):\n"
              "  -c, --config FILE         конфиг (key = value)\n"
              "  -g, --gallery-capacity N  вместимость галереи [1..%d]\n"
              "  -p, --paintings N         число картин [1..%d]\n"
              "  -m, --painting-capacity N макс. зрителей у картины [1..%d]\n"
              "  -n, --visitors N          число посетителей (0 = бесконечно)\n"
              "      --arrival-min/max MS  интервал прибытия (мс)\n"
              "      --view-min/max MS     длительность осмотра картины (мс)\n"
              "  -s, --strategy NAME       random | sequential | least_crowded\n"
              "  -w, --when-full POLICY    switch | wait\n"
              "      --seed N / --delay-ms MS\n"
              "Параметры клиентов:\n"
              "      --id K                явный ID посетителя (для переподключения)\n"
              "      --count N / --id-from K  пакетный запуск N процессов-посетителей (0 = бесконечно)\n"
              "      --no-board            скрыть сводную панель в gallery_observer\n"
              "  -l, --log FILE / -q, --quiet / -h, --help\n"
              "Сигналы сервера: SIGUSR1 (закрыть вход), SIGINT/SIGTERM (остановка + SHUTDOWN клиентам).\n",
              prog, GALLERY_MAX_CAPACITY, GALLERY_MAX_PAINTINGS, GALLERY_MAX_PAINT_CAP);
}
