/* A lit glass (BOARD_LIT_GLASS): a colour panel with a backlight and a touch
 * layer, as the native UI's lit loop (native_run_lit.c) sees it. A board's
 * panel driver and touch reader give these four; the loop knows nothing of
 * the controller or the bus behind them, so the next lit board brings its own
 * and the loop stays as it is.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "app_config.h"

#ifdef BOARD_LIT_GLASS
/* Bring the panel up, dark. False if it could not be. Once a boot. */
bool lit_glass_init(void);
/* Paint a rectangle, corners included, from RGB565 pixels with the high byte
 * first (the order a serial panel takes them in), or in the chip's own order
 * on a board that sets LIT_GLASS_NATIVE_ORDER (a panel on parallel lines,
 * whose frame is the chip's memory). Returns when they are sent. For a serial
 * panel `px` must be memory the bus can send from (MALLOC_CAP_DMA). */
void lit_glass_blit(int x1, int y1, int x2, int y2, const uint8_t *px);
/* On a board that sets LIT_GLASS_ROWS: rows of pixels straight into the
 * frame the panel shows, `w` of them a row and `rows` rows, the first at x, y;
 * from one row's first pixel to the next's is `stride` pixels. One pass, and
 * `px` is left as it was. A camera's frames come this way. */
void lit_glass_rows(int x, int y, int w, int rows, const uint16_t *px, int stride);
/* On a board that sets LIT_GLASS_SCALED (a chip with a pixel accelerator):
 * rows `from` to `from + rows - 1` of a picture `w` pixels wide, scaled by
 * sixteenths/16, straight into the frame the panel shows with their top left
 * at x, y. False when it could not be. And a block of the glass made black. */
bool lit_glass_scaled(int x, int y, const uint16_t *px, int w, int from, int rows, int sixteenths);
bool lit_glass_black(int x, int y, int w, int h);
/* The backlight, 0 to 100. */
void lit_glass_brightness(int percent);
/* Where a finger is, in the glass's pixels. False when there is none. */
bool lit_glass_touch(int *x, int *y);
/* Waits, up to `max_ms`, for the panel to have read out a whole frame: a
 * change written from the top down straight after that stays ahead of the
 * reading, and the glass never shows half of it (a board that defines
 * LIT_TEAR_FREE has it). */
void lit_glass_wait_frame(int max_ms);
/* Waits until the page's columns x1[i] to x2[i] can be copied, in about
 * copy_us, with the panel reading none of them meanwhile. A glass that does
 * not know where its reading is waits for the end of a frame. */
void lit_glass_wait_clear(const int *x1, const int *x2, int n, int64_t copy_us);
/* How many frames the panel has read out since it started: two frames written
 * between the same two readings were one picture on the glass. 0 on a board
 * that cannot say. */
uint32_t lit_glass_refreshes(void);
/* The pixels of the rectangle at x, y, `w` by `h` (as the picture is drawn,
 * before any turn of the glass) move `dx` across and `dy` down within it, in
 * the frame the panel shows. False where the glass cannot. */
bool lit_glass_move(int x, int y, int w, int h, int dx, int dy);
/* On a board that sets LIT_GLASS_SLIDE: a page's slide moved by the panel
 * itself (the renderer's host.slide_begin and the rest, which these are).
 * begin: `coming`, RGB565 the size of the glass, `stride` pixels a row, is
 * the page that slides in, from the right when `forward`; the glass shows
 * the page that leaves. False when it cannot. step: the glass shows columns
 * `at` to `at` + width - 1 of the two side by side, left then right. end:
 * the glass keeps the page that came, and what is drawn after goes onto it. */
bool lit_glass_slide_begin(const uint16_t *coming, int stride, bool forward);
void lit_glass_slide_step(int at);
void lit_glass_slide_end(void);
/* Called from the loop: once the glass has been quiet a while after a slide,
 * the page is moved to where the next slide the same way wants it. */
void lit_glass_tidy(void);
#endif
