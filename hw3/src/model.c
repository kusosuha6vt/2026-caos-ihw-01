#include "model.h"

#include <errno.h>
#include <time.h>

uint32_t rng_next(uint32_t *state) {
    uint32_t x = *state ? *state : 0x9E3779B9u;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

int rng_range(uint32_t *state, int min_val, int max_val) {
    if (max_val <= min_val) return min_val;
    return min_val + (int)(rng_next(state) % (uint32_t)(max_val - min_val + 1));
}

bool sleep_ms_interruptible(int ms) {
    if (ms <= 0) return true;
    struct timespec req = {ms / 1000, (long)(ms % 1000) * 1000000L};
    return nanosleep(&req, NULL) == 0 || errno != EINTR;
}

/* Подбирает индекс следующей неосмотренной картины с учётом стратегии и загруженности. */
int model_pick_painting(const GalleryConfig *cfg, uint32_t visited_mask,
                        int exclude_id, bool only_free,
                        const int *viewers, uint32_t *rng_state) {
    int cand[GALLERY_MAX_PAINTINGS];
    int count = 0;

    for (int i = 0; i < cfg->num_paintings; ++i) {
        if (i == exclude_id || (visited_mask & (1u << i))) continue;
        if (only_free && (!viewers || viewers[i] >= cfg->painting_capacity)) continue;
        cand[count++] = i;
    }
    if (count == 0) return -1;
    if (cfg->strategy == STRATEGY_SEQUENTIAL) return cand[0];

    if (cfg->strategy == STRATEGY_LEAST_CROWDED && viewers != NULL) {
        int best_load = viewers[cand[0]], best[GALLERY_MAX_PAINTINGS], best_n = 0;
        for (int i = 0; i < count; ++i) {
            int load = viewers[cand[i]];
            if (load < best_load) { best_load = load; best_n = 0; }
            if (load == best_load) best[best_n++] = cand[i];
        }
        return best[rng_next(rng_state) % (uint32_t)best_n];
    }
    return cand[rng_next(rng_state) % (uint32_t)count];
}
