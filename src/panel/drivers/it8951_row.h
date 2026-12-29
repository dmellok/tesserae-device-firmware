#pragma once
#include <stdint.h>

/* ED103TC2 mirrors pixels horizontally. Reverse the pixel order, never polarity. */
static inline void it8951_mirror_row(const uint8_t *row, uint8_t *out, int bytes)
{
    for (int i = 0; i < bytes; i++) {
        const uint8_t b = row[bytes - 1 - i];
        out[i] = (uint8_t)((b >> 4) | (b << 4));
    }
}
