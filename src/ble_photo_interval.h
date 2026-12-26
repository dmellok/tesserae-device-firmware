#pragma once

#include <stdbool.h>
#include <stdint.h>

/* Owned by the setup loop. One initial attempt after link setup, then
 * at most one retry for controller contention on this same connection. */
typedef struct {
    uint32_t generation;
    unsigned attempts;
    int64_t due_us;
} ble_photo_interval_t;

static inline bool ble_photo_interval_due(ble_photo_interval_t *state, int64_t now_us,
                                          uint32_t generation, uint32_t busy_generation)
{
    if (!generation) return false;
    if (generation != state->generation) {
        *state = (ble_photo_interval_t){ .generation = generation, .due_us = now_us + 1200000 };
    } else if (busy_generation == generation && state->attempts == 1 && !state->due_us) {
        state->due_us = now_us + 750000;
    }
    if (!state->due_us || now_us < state->due_us) return false;
    state->due_us = 0;
    ++state->attempts;
    return true;
}
