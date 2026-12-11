#ifndef GALLERY_MODEL_H
#define GALLERY_MODEL_H

#include "config.h"

#include <stdbool.h>
#include <stdint.h>

/* Детерминированный ГПСЧ xorshift32 и пауза через nanosleep. */
uint32_t rng_next(uint32_t *state);
int rng_range(uint32_t *state, int min_val, int max_val);
bool sleep_ms_interruptible(int ms);

/* Выбор следующей неосмотренной картины по стратегии (only_free = искать свободную альтернативу). */
int model_pick_painting(const GalleryConfig *cfg, uint32_t visited_mask,
                        int exclude_id, bool only_free,
                        const int *viewers, uint32_t *rng_state);

#endif
