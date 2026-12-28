#ifndef NATIVE_IT8951_INK_H
#define NATIVE_IT8951_INK_H

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    int x1, y1, x2, y2;
} native_ink_area_t;

typedef struct {
    const uint8_t *luma;
    uint8_t *gray;
    uint8_t *mono;   /* NULL unless the scene needs a black-and-white A2 preview. */
    int width, height;
    int turn;
} native_it8951_frame_t;

typedef struct {
    native_ink_area_t changed;
    bool has_gray;
} native_it8951_update_t;

/* Draw a canvas rectangle into the packed 4bpp panel buffers. The returned
 * rectangle is in panel coordinates and has x2 < x1 when no ink changed. */
native_it8951_update_t native_it8951_pack(const native_it8951_frame_t *frame,
                                         native_ink_area_t redraw);

static inline void native_ink_to_frame(int width, int height, int turn,
                                       int x, int y, int *fx, int *fy)
{
    if (turn == 0) { *fx = x; *fy = y; }
    else if (turn == 90) { *fx = width - 1 - y; *fy = x; }
    else { *fx = y; *fy = height - 1 - x; }
}

#endif
