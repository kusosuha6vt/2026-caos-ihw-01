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

/* Компактная динамическая FIFO-очередь целых ID (для входа и ожидающих у картин). */
typedef struct IntQueue {
    int *items;
    int len, cap;
} IntQueue;

void iq_free(IntQueue *q);
bool iq_contains(const IntQueue *q, int v);
bool iq_push(IntQueue *q, int v);
int iq_pop(IntQueue *q);
void iq_remove(IntQueue *q, int v);

#endif
