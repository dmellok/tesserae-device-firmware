#include "native_it8951_ink.h"

#include <stddef.h>

static inline void include_changed_span(native_ink_area_t *bounds, int left, int right, int y)
{
    if (left < bounds->x1) bounds->x1 = left;
    if (right > bounds->x2) bounds->x2 = right;
    if (y < bounds->y1) bounds->y1 = y;
    if (y > bounds->y2) bounds->y2 = y;
}

/* Nearest multiple of 17, identical to tn_ink_level(luma, 16).
 * Keep the hot loop inline, with no position-dependent table. */
static inline uint8_t level(uint8_t luma)
{
    return (uint8_t)((luma + 8) / 17);
}

static inline bool pair_has_gray(uint8_t inks)
{
    return inks != 0x00 && inks != 0xff && inks != 0x0f && inks != 0xf0;
}

native_it8951_update_t native_it8951_pack(const native_it8951_frame_t *frame,
                                         native_ink_area_t redraw)
{
    native_it8951_update_t result = {.changed = {frame->width, frame->height, -1, -1}};
    const int stride = frame->width / 2;
    if (frame->turn == 0) {
        /* The controller takes horizontally aligned windows. Pack two pixels
         * per byte and make the pixels next to the redraw available too. */
        redraw.x1 &= ~3;
        redraw.x2 |= 3;
        for (int y = redraw.y1; y <= redraw.y2; y++) {
            const uint8_t *row = frame->luma + (size_t)y * frame->width;
            uint8_t *gray = frame->gray + (size_t)y * stride + redraw.x1 / 2;
            uint8_t *mono = frame->mono ? frame->mono + (size_t)y * stride + redraw.x1 / 2 : NULL;
            for (int x = redraw.x1; x <= redraw.x2; x += 2, gray++) {
                const uint8_t now = (uint8_t)(level(row[x]) << 4 | level(row[x + 1]));
                const uint8_t was = *gray;
                const uint8_t diff = was ^ now;
                if (diff) {
                    const int left = x + ((diff & 0xf0) == 0);
                    const int right = x + ((diff & 0x0f) != 0);
                    include_changed_span(&result.changed, left, right, y);
                }
                *gray = now;
                if (mono) *mono++ = (uint8_t)((row[x] >= 128 ? 0xf0 : 0) | (row[x + 1] >= 128 ? 0x0f : 0));
                result.has_gray |= pair_has_gray(now) || pair_has_gray(was);
            }
        }
        return result;
    }

    for (int y = redraw.y1; y <= redraw.y2; y++) {
        const uint8_t *row = frame->luma + (size_t)y * frame->height;
        for (int x = redraw.x1; x <= redraw.x2; x++) {
            int fx, fy;
            native_ink_to_frame(frame->width, frame->height, frame->turn, x, y, &fx, &fy);
            const size_t offset = (size_t)fy * stride + fx / 2;
            const int shift = (fx & 1) ? 0 : 4;
            const uint8_t was = (uint8_t)((frame->gray[offset] >> shift) & 15);
            const uint8_t now = level(row[x]);
            frame->gray[offset] = (uint8_t)((frame->gray[offset] & ~(15 << shift)) | (now << shift));
            if (frame->mono) {
                frame->mono[offset] = (uint8_t)((frame->mono[offset] & ~(15 << shift)) |
                                               ((row[x] >= 128 ? 15 : 0) << shift));
            }
            if (was != now) include_changed_span(&result.changed, fx, fx, fy);
            result.has_gray |= (now != 0 && now != 15) || (was != 0 && was != 15);
        }
    }
    return result;
}
