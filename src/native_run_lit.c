/* The native UI on a lit glass (BOARD_LIT_GLASS). See native_run.h.
 *
 * The paper loop (native_run.c) draws a whole page of luma and prints what
 * changed in inks. A lit glass is the other kind of thing: colour, sixty
 * pictures a second, no picture without power. So this loop draws in RGB565
 * a band at a time, sends each band as it is drawn, never sleeps, and lets
 * the scene dim the backlight. The scene, its values and its actions come and
 * go by the same connection (native_net.h), and the scene is kept in flash
 * the same way (native_store.h).
 *
 * Pictures come from the server in RGB565, the size they are drawn at. Each is
 * held twice while it is handed over, so a board without PSRAM takes only
 * what its free RAM has room for.
 *
 * Not here yet: a glass that turns to stand upright.
 */
#include "app_config.h"

#ifdef BOARD_LIT_GLASS

#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cJSON.h"
#include "diag_run.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lit_glass.h"
#include "native_net.h"
#include "native_run.h"
#include "native_scene.h"
#include "native_store.h"
#include "scene_trim.h"
#include "tn.h"

static const char *TAG = "native";

#define UI_W EPD_WIDTH
#define UI_H EPD_HEIGHT
#ifdef LIT_BAND_ROWS
#define BAND_ROWS LIT_BAND_ROWS
#else
#define BAND_ROWS 20   /* drawn and sent this many rows at a time: a band is RAM the scene cannot have */
#endif
#define TOUCH_HOLD_MS 60 /* a finger counts as down this long after its last reading */

static tn_t *s_tn;

/* A camera's frames are taken no faster than leaves the renderer a quarter
 * of its time. A server that gives 15 a second to a board that needs 69 ms
 * to put one on the glass had the renderer's core busy without a break: the
 * idle task starved (the watchdog said so every five seconds), touches
 * waited, and everything the frame passes through was at its limit. So one
 * frame is asked for no sooner than a frame's cost and a third after the
 * last was asked for, which the board sets for itself as that cost changes.
 * Counted from the asking, not from the frame being done, so the next is
 * still on its way while this one is put on the glass. */
static int64_t s_ask_after_ms, s_asked_ms;
static struct { char key[40]; int w, h; bool waiting; } s_held_ask;
static char s_paced_key[40];   /* the camera whose asks wait on s_ask_after_ms */
static bool s_scene_stands;   /* a scene of the server's is on the glass */
#if CONFIG_SPIRAM
static int64_t s_dark_since_ms;   /* the light was put out for a write, and the renderer has not yet set it */
#endif
static int32_t s_clock_offset_s;
static int s_let_go;   /* camera frames let go unseen during gestures, counted up for ever */

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }

/* The most light the glass is given, in percent of what the page asks for,
 * set over the serial line ({"tesserae":"setup","cmd":"light","level":20}):
 * for measuring a glass with a camera, which a bright glass blinds. Kept in
 * memory only: a restart gives the glass its full light again. */
static atomic_int s_light_cap = 100;
static int s_light_wanted = 100, s_light_capped = -1;

static void glass_light(int percent)
{
    s_light_wanted = percent;
    s_light_capped = atomic_load(&s_light_cap);
    lit_glass_brightness(percent * s_light_capped / 100);
}

void serial_light_cap(int percent)
{
    atomic_store(&s_light_cap, percent < 1 ? 1 : percent > 100 ? 100 : percent);
}

/* A cap that changed since the light was last set, applied (the main loop). */
static void light_cap_tick(void)
{
    if (atomic_load(&s_light_cap) != s_light_capped) glass_light(s_light_wanted);
}
static uint32_t tick(void) { return (uint32_t)now_ms(); }

/* What the glass has cost lately, for the line the loop says every ten
 * seconds while pictures are coming: repaints, the time they took, and how
 * much of it was putting the pixels on the panel. */
static struct { int repaints, pictures; int64_t repaint_ms, flush_ms, worst_ms, picture_us, rows_us, decode_us; } s_cost;
/* Pictures taken, by key: with several cameras on a page, what each got. */
static struct { char key[24]; int n; } s_cost_keys[6];

static void cost_key(const char *key)
{
    for (int i = 0; i < 6; i++)
        if (!s_cost_keys[i].key[0] || strncmp(s_cost_keys[i].key, key, sizeof s_cost_keys[i].key - 1) == 0) {
            snprintf(s_cost_keys[i].key, sizeof s_cost_keys[i].key, "%s", key);
            s_cost_keys[i].n++;
            return;
        }
}

/* Which way the glass is mounted. The scene a screen is handed says
 * ("_turn": 0, 90, 180 or 270, a quarter turn clockwise each; the server
 * sets it for the screen, not for a page), and the page is then laid out
 * for the glass as it hangs: LVGL swaps the sides and turns the touches, and
 * what it draws is turned here on its way to the panel, which goes on being
 * addressed as it is made. */
static lv_display_t *s_display;
static uint8_t *s_turned;        /* a band of the picture, turned */
static size_t s_turned_bytes;

static void glass_turned(int x1, int y1, int x2, int y2, const uint8_t *px, int stride_px, bool rows)
{
    const lv_display_rotation_t turn = s_display ? lv_display_get_rotation(s_display) : LV_DISPLAY_ROTATION_0;
    const int w = x2 - x1 + 1, h = y2 - y1 + 1;
    if (turn == LV_DISPLAY_ROTATION_0) {
#ifdef LIT_GLASS_ROWS
#if defined(LCD_ROTATE_180) && LCD_ROTATE_180
        /* A glass mounted the other way up: lit_glass_blit turns the pixels
         * end for end where they lie, and these are LVGL's own buffer, which
         * holds the page as shown. A page copied out of it afterwards (a kept
         * page's picture, a slide's) came out upside down. The rows are
         * turned on their way to the glass instead. */
        (void)rows;
        lit_glass_rows(x1, y1, w, h, (const uint16_t *)(uintptr_t)px, stride_px);
        return;
#else
        if (rows || stride_px != w) { lit_glass_rows(x1, y1, w, h, (const uint16_t *)(uintptr_t)px, stride_px); return; }
#endif
#endif
        lit_glass_blit(x1, y1, x2, y2, px);
        return;
    }
    const size_t need = (size_t)w * h * 2;
    if (need > s_turned_bytes) {
        free(s_turned);
        s_turned = heap_caps_malloc(need, TESSERAE_FB_CAPS);
        s_turned_bytes = s_turned ? need : 0;
        if (!s_turned) return;
    }
    const bool side = turn == LV_DISPLAY_ROTATION_90 || turn == LV_DISPLAY_ROTATION_270;
    lv_draw_sw_rotate(px, s_turned, w, h, stride_px * 2, (side ? h : w) * 2, turn, LV_COLOR_FORMAT_RGB565);
    lv_area_t to = {x1, y1, x2, y2};
    lv_display_rotate_area(s_display, &to);
    lit_glass_blit(to.x1, to.y1, to.x2, to.y2, s_turned);
    (void)rows;
}

/* The scene's word for how the glass hangs, taken before the scene is
 * built, since its layout goes by the sides of the glass. */
static void take_turn(const char *scene_json)
{
    if (!s_display || !scene_json) return;
    int degrees = 0;
    const char *at = strstr(scene_json, "\"_turn\"");
    if (at && (at = strchr(at + 7, ':')) != NULL) degrees = atoi(at + 1);
    const lv_display_rotation_t turn = degrees == 90 ? LV_DISPLAY_ROTATION_90 : degrees == 180 ? LV_DISPLAY_ROTATION_180
                                       : degrees == 270 ? LV_DISPLAY_ROTATION_270 : LV_DISPLAY_ROTATION_0;
    if (turn == lv_display_get_rotation(s_display)) return;
    ESP_LOGI(TAG, "the glass is turned %d degrees", degrees);
    lv_display_set_rotation(s_display, turn);
}

/* Part of the picture onto the glass: `px` is its top left corner, `stride`
 * pixels a row. Where a playing camera has the glass, it is left out. */
static void put_area(const lv_area_t *area, uint8_t *px, int stride)
{
#ifdef LIT_GLASS_ROWS
    /* A camera that plays is written to its part of the glass as its frames
     * come (glass_rows, below). What the renderer draws there is what lies
     * under it, and is left out. */
    int32_t cam[4];
    if (s_tn && tn_glass_rect(s_tn, cam)) {
        const int cx1 = cam[0], cy1 = cam[1], cx2 = cam[0] + cam[2] - 1, cy2 = cam[1] + cam[3] - 1;
        if (area->x1 <= cx2 && area->x2 >= cx1 && area->y1 <= cy2 && area->y2 >= cy1) {
            /* At most four blocks around it, each sent whole: a row at a time,
             * a whole page under a camera was hundreds of small sends, and on
             * a glass that is turned (the D1001) each was a turn and a cache
             * flush of its own, 300 ms and more a repaint. */
#define AT(x, y) (px + ((size_t)((y) - area->y1) * stride + (size_t)((x) - area->x1)) * 2)
            const int my1 = LV_MAX(area->y1, cy1), my2 = LV_MIN(area->y2, cy2);
            if (area->y1 < cy1) glass_turned(area->x1, area->y1, area->x2, cy1 - 1, AT(area->x1, area->y1), stride, false);
            if (area->x1 < cx1) glass_turned(area->x1, my1, cx1 - 1, my2, AT(area->x1, my1), stride, false);
            if (area->x2 > cx2) glass_turned(cx2 + 1, my1, area->x2, my2, AT(cx2 + 1, my1), stride, false);
            if (area->y2 > cy2) glass_turned(area->x1, cy2 + 1, area->x2, area->y2, AT(area->x1, cy2 + 1), stride, false);
#undef AT
            return;
        }
    }
#endif
    glass_turned(area->x1, area->y1, area->x2, area->y2, px, stride, false);
}

/* Switches for measuring what each way of drawing is worth, set from the
 * server as values ("_lab_direct", "_lab_wait": true or false; the camera's
 * hush is the renderer's, "_lab_hush"). Each gesture says what it cost
 * (gesture_tick, below). */
static struct { bool direct, wait, move; } s_lab = {
#ifdef LIT_TEAR_FREE
    .direct = true, .wait = true,
#endif
    .move = true,
};
static int64_t s_flush_us, s_wait_us;   /* counted up for ever: the gesture line takes differences */
static int64_t s_moved_us;   /* ...and of the flushing, scroll steps moved in the band (glass_moved) */
static int64_t s_changed_px;            /* the same, of pixels changed (direct mode) */

/* The page is drawn whole into a picture of its own (LVGL's direct mode:
 * each change is drawn where it lies, and the rest stays as it was), and
 * what changed goes onto the glass only when LVGL has drawn all of it: the
 * moment the panel has read out a frame, top down. The copy runs ahead of the
 * panel's reading, so the glass never shows half of one step and half of the
 * next (text that rolls, a list that scrolls, a page that slides). */
#define CHANGED_MAX 16
#define TEAR_FREE_SHARE 4   /* a change of up to a quarter of the glass waits for the panel */
static lv_area_t s_changed[CHANGED_MAX];
static int s_changed_n;

/* Scroll steps whose pixels moved in the band (glass_moved), to be moved on
 * the glass too, in order, before what LVGL drew after them goes on. */
#define MOVES_MAX 4
static struct { lv_area_t a; int32_t dx, dy; } s_moves[MOVES_MAX];
static int s_moves_n;
/* Waits until the changed columns can go onto the glass without the panel
 * reading them meanwhile. A glass that cannot tell where its reading is waits
 * for the end of a frame. */
__attribute__((weak)) void lit_glass_wait_clear(const int *x1, const int *x2, int n, int64_t copy_us)
{
    (void)x1; (void)x2; (void)n; (void)copy_us;
    lit_glass_wait_frame(17);
}
__attribute__((weak)) bool lit_glass_move(int x, int y, int w, int h, int dx, int dy)
{
    (void)x; (void)y; (void)w; (void)h; (void)dx; (void)dy;
    return false;
}

/* One more area for the glass when LVGL has drawn all it is drawing. */
static bool area_in(const lv_area_t *a, const lv_area_t *in)
{
    return a->x1 >= in->x1 && a->y1 >= in->y1 && a->x2 <= in->x2 && a->y2 <= in->y2;
}

static void changed_add(const lv_area_t *area)
{
    for (int i = 0; i < s_changed_n; i++) {
        if (area_in(area, &s_changed[i])) return;
        if (area_in(&s_changed[i], area)) { s_changed[i] = *area; return; }
    }
    if (s_changed_n < CHANGED_MAX) s_changed[s_changed_n++] = *area;
    else {   /* the last takes in any more */
        lv_area_t *last = &s_changed[CHANGED_MAX - 1];
        last->x1 = LV_MIN(last->x1, area->x1); last->y1 = LV_MIN(last->y1, area->y1);
        last->x2 = LV_MAX(last->x2, area->x2); last->y2 = LV_MAX(last->y2, area->y2);
    }
}

static int by_top(const void *a, const void *b)
{
    return ((const lv_area_t *)a)->y1 - ((const lv_area_t *)b)->y1;
}

static void flush(lv_display_t *display, const lv_area_t *area, uint8_t *px)
{
    if (!s_lab.direct) {
        const int64_t t0 = esp_timer_get_time();
#ifndef LIT_GLASS_NATIVE_ORDER   /* a serial panel takes the high byte first */
        lv_draw_sw_rgb565_swap(px, (uint32_t)lv_area_get_width(area) * lv_area_get_height(area));
#endif
        put_area(area, px, lv_area_get_width(area));
        s_changed_px += (int64_t)lv_area_get_width(area) * lv_area_get_height(area);
        const int64_t took = esp_timer_get_time() - t0;
        s_flush_us += took;
        s_cost.flush_ms += (took + 500) / 1000;
        lv_display_flush_ready(display);
        return;
    }
    changed_add(area);
    if (!lv_display_flush_is_last(display)) {
        lv_display_flush_ready(display);
        return;
    }
    /* Only a change small enough to be copied ahead of the panel's reading is
     * held for it: text that rolls, a value, a knob. A large one (a scroll, a
     * page) could not be, and waiting for the panel then only made each step
     * slip a frame: a scroll ran at half its pace (the D1001, 8 Dec 2026). */
    const int stride = (int)lv_display_get_horizontal_resolution(display);
    int64_t changed_px = 0;
    for (int i = 0; i < s_changed_n; i++) changed_px += (int64_t)lv_area_get_width(&s_changed[i]) * lv_area_get_height(&s_changed[i]);
    s_changed_px += changed_px;
    for (int i = 0; i < s_moves_n; i++) changed_px += (int64_t)lv_area_get_size(&s_moves[i].a);   /* moved, too large to wait for */
#ifdef LIT_TEAR_FREE
    if (s_lab.wait && changed_px * TEAR_FREE_SHARE <= (int64_t)stride * lv_display_get_vertical_resolution(display)) {
        const int64_t w0 = esp_timer_get_time();
        int x1[CHANGED_MAX], x2[CHANGED_MAX];
        for (int i = 0; i < s_changed_n; i++) { x1[i] = s_changed[i].x1; x2[i] = s_changed[i].x2; }
        lit_glass_wait_clear(x1, x2, s_changed_n, 400 + changed_px / 12);   /* about 12 pixels a microsecond onto the glass, and a little to start */
        s_wait_us += esp_timer_get_time() - w0;
    }
#endif
    const int64_t flush_t0 = esp_timer_get_time();
    for (int i = 0; i < s_moves_n; i++) {
        const lv_area_t *m = &s_moves[i].a;
        if (!lit_glass_move(m->x1, m->y1, lv_area_get_width(m), lv_area_get_height(m), s_moves[i].dx, s_moves[i].dy)) changed_add(m);
    }
    s_moves_n = 0;
    qsort(s_changed, (size_t)s_changed_n, sizeof s_changed[0], by_top);
    for (int i = 0; i < s_changed_n; i++)
        put_area(&s_changed[i], px + ((size_t)s_changed[i].y1 * stride + s_changed[i].x1) * 2, stride);
    s_changed_n = 0;
    const int64_t took = esp_timer_get_time() - flush_t0;
    s_flush_us += took;
    s_cost.flush_ms += (took + 500) / 1000;
    lv_display_flush_ready(display);
}

#ifdef LIT_TEAR_FREE
/* A step of a scroll (the renderer's host.glass_moved): the pixels of a
 * rectangle of the page move within it, here in the band, and go onto the
 * glass with what LVGL draws next, which is only what came into view. */
static bool glass_moved(int32_t x, int32_t y, int32_t w, int32_t h, int32_t dx, int32_t dy, void *ctx)
{
    (void)ctx;
    if (!s_lab.direct || !s_lab.move) return false;
    /* A small one is drawn again as quickly as moved, and without a tear. */
    if ((int64_t)w * h * TEAR_FREE_SHARE <= (int64_t)UI_W * UI_H) return false;
    lv_draw_buf_t *buf = lv_display_get_buf_active(s_display);
    if (!buf || !buf->data || w < 1 || h < 1) return false;
    const int64_t t0 = esp_timer_get_time();
    const size_t stride = buf->header.stride, row = (size_t)w * 2;
    uint8_t *at = buf->data + (size_t)y * stride + (size_t)x * 2;
    if (dy > 0) for (int32_t r = h - 1; r >= dy; r--) memcpy(at + r * stride, at + (r - dy) * stride, row);
    else if (dy < 0) for (int32_t r = 0; r < h + dy; r++) memcpy(at + r * stride, at + (r - dy) * stride, row);
    else if (dx > 0) for (int32_t r = 0; r < h; r++) memmove(at + r * stride + (size_t)dx * 2, at + r * stride, row - (size_t)dx * 2);
    else for (int32_t r = 0; r < h; r++) memmove(at + r * stride, at + r * stride - (ptrdiff_t)dx * 2, row + (ptrdiff_t)dx * 2);
    const lv_area_t moved = {x, y, x + w - 1, y + h - 1};
    /* The glass moves the same at the next flush, if it can; else the
     * rectangle is copied onto it whole. A step with others before it not
     * yet on the glass is copied whole too. */
    if (s_moves_n < MOVES_MAX && !s_changed_n) {
        s_moves[s_moves_n].a = moved;
        s_moves[s_moves_n].dx = dx;
        s_moves[s_moves_n].dy = dy;
        s_moves_n++;
    } else changed_add(&moved);
    const int64_t took = esp_timer_get_time() - t0;
    s_flush_us += took;
    s_moved_us += took;
    return true;
}
#endif

/* Direct mode needs the band to be the whole glass in the panel's own order. */
static void lab_mode(lv_display_t *display, bool direct)
{
#if defined(LIT_GLASS_NATIVE_ORDER)
    if (BAND_ROWS < UI_H) direct = false;
#else
    direct = false;
#endif
    if (direct == s_lab.direct) return;
    s_lab.direct = direct;
    s_changed_n = 0;
    s_moves_n = 0;
    lv_display_set_render_mode(display, direct ? LV_DISPLAY_RENDER_MODE_DIRECT : LV_DISPLAY_RENDER_MODE_PARTIAL);
    if (s_tn) tn_page_kept(s_tn, direct);
    lv_obj_invalidate(lv_display_get_screen_active(display));
}

#ifdef LIT_GLASS_ROWS
static void straight_step(int64_t t0, int64_t took, int64_t px);
static void glass_rows(int32_t x, int32_t y, int32_t w, int32_t rows, const uint16_t *px, int32_t stride, void *ctx)
{
    (void)ctx;
    const int64_t t0 = esp_timer_get_time();
    glass_turned(x, y, x + w - 1, y + rows - 1, (const uint8_t *)px, stride, true);
    const int64_t took = esp_timer_get_time() - t0;
    s_cost.rows_us += took;
    straight_step(t0, took, (int64_t)w * rows);
}
#endif

#if CONFIG_HEAP_TASK_TRACKING
#include "esp_heap_task_info.h"
/* Who holds the chip's own memory, by task: a build with heap task tracking
 * on says it beside the heap line. */
static void own_memory_by_task(void)
{
    heap_all_tasks_stat_t all = {0};
    if (heap_caps_alloc_all_task_stat_arrays(&all) != ESP_OK) return;
    if (heap_caps_get_all_task_stat(&all) == ESP_OK)
        for (size_t t = 0; t < all.task_count; t++) {
            const task_stat_t *task = &all.stat_arr[t];
            size_t held = 0, blocks = 0, small = 0, small_blocks = 0;
            for (size_t i = 0; i < task->heap_count; i++) {
                const heap_stat_t *heap = &task->heap_stat[i];
                if (!(heap->caps & MALLOC_CAP_INTERNAL)) continue;
                held += heap->current_usage;
                blocks += heap->alloc_count;
                for (size_t b = 0; b < heap->alloc_count && heap->alloc_stat; b++)
                    if (heap->alloc_stat[b].size <= 2048) { small += heap->alloc_stat[b].size; small_blocks++; }
            }
            if (held) ESP_LOGI(TAG, "the chip's own, %s%s: %u bytes in %u blocks; %u of them in %u blocks of 2 KB or less",
                               task->name, task->is_alive ? "" : " (gone)", (unsigned)held, (unsigned)blocks,
                               (unsigned)small, (unsigned)small_blocks);
        }
    heap_caps_free_all_task_stat_arrays(&all);
}
#define OWN_MEMORY_SAID_EARLY_MS 40000   /* a tracking build says it 20 s in */
#else
static void own_memory_by_task(void) {}
#define OWN_MEMORY_SAID_EARLY_MS 0
#endif

#ifdef LIT_GLASS_SLIDE
static bool slide_begin(const uint16_t *coming, int32_t stride, bool forward, void *ctx)
{
    (void)ctx;
    return lit_glass_slide_begin(coming, (int)stride, forward);
}
static void slide_step(int32_t at, void *ctx) { (void)ctx; lit_glass_slide_step((int)at); }
static void slide_end(void *ctx) { (void)ctx; lit_glass_slide_end(); }
#endif

#if defined(LIT_GLASS_ROWS) && CONFIG_SPIRAM
#define LIT_JPEG_BANDS 1
#include "esp_jpeg_dec.h"
#include "soc/soc_caps.h"

/* A camera that has the glass (the renderer's words: its frames go to the
 * panel past the drawing everything else has) is decoded here, a strip of
 * rows at a time into the chip's own memory, and each strip goes to the
 * panel as it is made. A frame decoded whole lies in PSRAM, which the panel
 * is reading its picture out of sixty times a second: writing 460 KB there
 * and reading it back was most of what a frame cost. Espressif's decoder
 * (esp_new_jpeg), which wants its output on a 16-byte boundary. */
static struct { char key[40]; uint8_t *jpeg; size_t len; } s_last_frame;   /* the camera's last frame, as it came */

/* True when the frame went to the glass a strip at a time. */
/* A JPEG's sides, from its frame header; false when there is none. */
static bool jpeg_sides(const uint8_t *jpeg, size_t len, int *w, int *h)
{
    for (size_t i = 2; i + 9 < len;) {
        if (jpeg[i] != 0xFF) return false;
        const uint8_t m = jpeg[i + 1];
        if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) {
            *h = jpeg[i + 5] << 8 | jpeg[i + 6];
            *w = jpeg[i + 7] << 8 | jpeg[i + 8];
            return true;
        }
        i += 2 + (size_t)(jpeg[i + 2] << 8 | jpeg[i + 3]);
    }
    return false;
}

static bool jpeg_bands(const char *key, uint8_t *jpeg, size_t len)
{
    /* Only the camera that has the glass is put there, and only a frame
     * whose sides divide by eight is decoded in strips: the decoder turns
     * any other down, and says so, every frame. */
    const char *glass = tn_glass_key(s_tn);
    int sw = 0, sh = 0;
    if (!glass || strcmp(glass, key) != 0 || !jpeg_sides(jpeg, len, &sw, &sh) || sw % 8 || sh % 8) return false;
    static jpeg_dec_handle_t dec;
    static uint8_t *out;
    static int out_len;
    if (!dec) {
        jpeg_dec_config_t config = DEFAULT_JPEG_DEC_CONFIG();
        config.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;
        config.block_enable = true;
        if (jpeg_dec_open(&config, &dec) != JPEG_ERR_OK) { dec = NULL; return false; }
    }
    jpeg_dec_io_t io = {.inbuf = jpeg, .inbuf_len = (int)len};
    jpeg_dec_header_info_t info = {0};
    int need = 0, count = 0;
    if (jpeg_dec_parse_header(dec, &io, &info) != JPEG_ERR_OK || jpeg_dec_get_outbuf_len(dec, &need) != JPEG_ERR_OK ||
        jpeg_dec_get_process_count(dec, &count) != JPEG_ERR_OK || need <= 0 || count <= 0)
        return false;
    if (need > out_len) {
        free(out);
        out = heap_caps_aligned_alloc(16, (size_t)need, MALLOC_CAP_INTERNAL);
        if (!out) out = heap_caps_aligned_alloc(16, (size_t)need, MALLOC_CAP_SPIRAM);
        out_len = out ? need : 0;
        if (!out) return false;
    }
    if (!tn_glass_frame(s_tn, key, info.width, info.height)) return false;
    io.outbuf = out;
    for (int i = 0, y = 0; i < count; i++) {
        const int64_t t0 = esp_timer_get_time();
        if (jpeg_dec_process(dec, &io) != JPEG_ERR_OK) break;
        s_cost.decode_us += esp_timer_get_time() - t0;
        const int rows = io.out_size / (info.width * 2);
        tn_glass_lay(s_tn, y, rows, (uint16_t *)out);
        y += rows;
    }
    return true;
}

/* A JPEG decoded whole, for the renderer to draw as any picture. The decoder
 * is opened for the one frame: this is the seldom way. */
static uint8_t *jpeg_whole(uint8_t *jpeg, size_t len, int *w, int *h)
{
    jpeg_dec_handle_t dec = NULL;
    jpeg_dec_config_t config = DEFAULT_JPEG_DEC_CONFIG();
    config.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;
    if (jpeg_dec_open(&config, &dec) != JPEG_ERR_OK) return NULL;
    jpeg_dec_io_t io = {.inbuf = jpeg, .inbuf_len = (int)len};
    jpeg_dec_header_info_t info = {0};
    int need = 0;
    uint8_t *px = NULL;
    if (jpeg_dec_parse_header(dec, &io, &info) == JPEG_ERR_OK && jpeg_dec_get_outbuf_len(dec, &need) == JPEG_ERR_OK &&
        need == info.width * info.height * 2 && (px = heap_caps_aligned_alloc(16, (size_t)need, MALLOC_CAP_SPIRAM)) != NULL) {
        io.outbuf = px;
        if (jpeg_dec_process(dec, &io) != JPEG_ERR_OK) { free(px); px = NULL; }
    }
    jpeg_dec_close(dec);
    *w = info.width;
    *h = info.height;
    return px;
}

#if SOC_JPEG_DECODE_SUPPORTED
#include "driver/jpeg_decode.h"

/* A chip with a JPEG decoder of its own (the ESP32-P4) decodes a frame there:
 * a whole one in the time the decoder above takes over a strip, and of any
 * size, where the strips want sides that divide by eight. Its picture comes
 * out with its sides made up to the decoder's blocks; the rows are closed up
 * to the picture's own width here. NULL when the chip would not have it (a
 * progressive JPEG, no memory), and the decoder above is asked. The caller
 * frees what it is given. */
static uint8_t *jpeg_chip(const uint8_t *jpeg, size_t len, int *w, int *h)
{
    static jpeg_decoder_handle_t dec;
    static bool none;
    if (none) return NULL;
    if (!dec) {
        const jpeg_decode_engine_cfg_t engine = {.timeout_ms = 500};
        if (jpeg_new_decoder_engine(&engine, &dec) != ESP_OK) { dec = NULL; none = true; return NULL; }
    }
    jpeg_decode_picture_info_t info = {0};
    if (jpeg_decoder_get_info(jpeg, (uint32_t)len, &info) != ESP_OK || !info.width || !info.height) return NULL;
    const bool wide = info.sample_method == JPEG_DOWN_SAMPLING_YUV422 || info.sample_method == JPEG_DOWN_SAMPLING_YUV420;
    const uint32_t stride = wide ? (info.width + 15) & ~15u : (info.width + 7) & ~7u;
    /* As jpeg_alloc_decoder_mem has it (its start and its size on the cache's
     * lines), but not cleared first: the decoder writes all of it, and
     * clearing a megabyte of PSRAM a frame cost milliseconds. */
#ifdef CONFIG_CACHE_L2_CACHE_LINE_SIZE
    const size_t line = CONFIG_CACHE_L2_CACHE_LINE_SIZE;
#else
    const size_t line = 128;
#endif
    const size_t got = ((size_t)((info.width + 15) & ~15u) * ((info.height + 15) & ~15u) * 2 + line - 1) / line * line;
    uint8_t *px = heap_caps_aligned_alloc(line, got, MALLOC_CAP_SPIRAM);
    if (!px) return NULL;
    const jpeg_decode_cfg_t cfg = {.output_format = JPEG_DECODE_OUT_FORMAT_RGB565,
                                   .rgb_order = JPEG_DEC_RGB_ELEMENT_ORDER_BGR,
                                   .conv_std = JPEG_YUV_RGB_CONV_STD_BT601};
    uint32_t out = 0;
    if (jpeg_decoder_process(dec, &cfg, jpeg, (uint32_t)len, px, (uint32_t)got, &out) != ESP_OK ||
        out < (uint32_t)stride * info.height * 2) {
        free(px);
        return NULL;
    }
    if (stride != info.width)
        for (uint32_t y = 1; y < info.height; y++)
            memmove(px + (size_t)y * info.width * 2, px + (size_t)y * stride * 2, (size_t)info.width * 2);
    *w = (int)info.width;
    *h = (int)info.height;
    return px;
}
#else
static uint8_t *jpeg_chip(const uint8_t *jpeg, size_t len, int *w, int *h)
{
    (void)jpeg; (void)len; (void)w; (void)h;
    return NULL;
}
#endif

/* The size each picture was last asked for, by its key: a chip that can
 * scale a picture says so when it asks (native_net.c, "fit=1"), and the
 * server may then send a smaller one, which is a fraction of the bytes and
 * comes that much sooner. It is brought up to its place here. */
/* The sizes each key was asked for, every one: a key shown at two sizes (a
 * cover in a tile and on a larger card) has two places, and a picture is
 * fitted to its own (place_of). One size a key kept the last asked, and the
 * small picture, arriving after the large was asked, was scaled up and taken
 * as the large one (the reTerminal D1001, 11 Dec 2026). */
#define ASKED_MAX 12
static struct { char key[40]; int w, h; } s_asked[ASKED_MAX];

static void asked_note(const char *key, int w, int h)
{
    static int next;
    int at = -1;
    for (int i = 0; i < ASKED_MAX && at < 0; i++)
        if (strcmp(s_asked[i].key, key) == 0 && s_asked[i].w == w && s_asked[i].h == h) return;
    for (int i = 0; i < ASKED_MAX && at < 0; i++)
        if (!s_asked[i].key[0]) at = i;
    if (at < 0) at = next++ % ASKED_MAX;
    snprintf(s_asked[at].key, sizeof s_asked[at].key, "%s", key);
    s_asked[at].w = w;
    s_asked[at].h = h;
}

#if SOC_PPA_SUPPORTED && SOC_JPEG_DECODE_SUPPORTED
#include "driver/ppa.h"
#include "esp_cache.h"

/* A picture that came smaller than its place (a camera's frame, sent at a
 * share of the size asked) is made the size of its place by the chip's pixel
 * accelerator, which scales in sixteenths: the result can fall a few pixels
 * short, and is set in the middle of its place. Its place is the smallest the
 * key was asked at that it fits in. The place's size and the sixteenths, or
 * false when the picture is the size of a place of its key already, or larger
 * than any. */
static bool place_of(const char *key, int w, int h, int *aw_out, int *ah_out, int *sixteenths_out)
{
    int aw = 0, ah = 0;
    if (w < 1 || h < 1) return false;
    for (int i = 0; i < ASKED_MAX; i++) {
        if (strcmp(s_asked[i].key, key) != 0) continue;
        if (s_asked[i].w == w && s_asked[i].h == h) return false;   /* its own size */
        if (s_asked[i].w >= w && s_asked[i].h >= h && (!aw || (int64_t)s_asked[i].w * s_asked[i].h < (int64_t)aw * ah)) {
            aw = s_asked[i].w;
            ah = s_asked[i].h;
        }
    }
    if (aw < 1 || ah < 1) return false;
    int sixteenths = aw * 16 / w;
    if (ah * 16 / h < sixteenths) sixteenths = ah * 16 / h;
    if (sixteenths < 16) sixteenths = 16;
    *aw_out = aw;
    *ah_out = ah;
    *sixteenths_out = sixteenths;
    return true;
}

/* Rows `from` to `from + rows - 1` of `px` (w pixels wide) scaled into
 * `out`, a picture of out_w x out_h, with their top left at ox, oy. */
static bool scale_block(const uint8_t *px, int w, int from, int rows, uint8_t *out, size_t got, int out_w, int out_h,
                        int ox, int oy, int sixteenths)
{
    static ppa_client_handle_t chip;
    static bool none;
    if (none) return false;
    if (!chip) {
        const ppa_client_config_t config = {.oper_type = PPA_OPERATION_SRM, .data_burst_length = PPA_DATA_BURST_LENGTH_64};
        if (ppa_register_client(&config, &chip) != ESP_OK) { chip = NULL; none = true; return false; }
    }
    const ppa_srm_oper_config_t job = {
        .in = {.buffer = px, .pic_w = (uint32_t)w, .pic_h = (uint32_t)(from + rows), .block_w = (uint32_t)w,
               .block_h = (uint32_t)rows, .block_offset_y = (uint32_t)from, .srm_cm = PPA_SRM_COLOR_MODE_RGB565},
        .out = {.buffer = out, .buffer_size = (uint32_t)got, .pic_w = (uint32_t)out_w, .pic_h = (uint32_t)out_h,
                .block_offset_x = (uint32_t)ox, .block_offset_y = (uint32_t)oy, .srm_cm = PPA_SRM_COLOR_MODE_RGB565},
        .rotation_angle = PPA_SRM_ROTATION_ANGLE_0,
        .scale_x = sixteenths / 16.0f,
        .scale_y = sixteenths / 16.0f,
        .mode = PPA_TRANS_MODE_BLOCKING,
    };
    return ppa_do_scale_rotate_mirror(chip, &job) == ESP_OK;
}

/* `px` scaled into the middle of `out`, a picture of aw x ah. */
static bool scale_into(const uint8_t *px, int w, int h, uint8_t *out, size_t got, int aw, int ah, int sixteenths)
{
    const int ow = w * sixteenths / 16, oh = h * sixteenths / 16;
    return scale_block(px, w, 0, h, out, got, aw, ah, (aw - ow) / 2, (ah - oh) / 2, sixteenths);
}

/* A picture the place's size, zeroed and written out to the memory before the
 * accelerator has it: it drops what the cache holds of the rows it writes,
 * and the zeros of the margins beside the picture went with them, leaving
 * whatever was in that memory before as coloured lines. */
static uint8_t *place_made(int aw, int ah, size_t *got)
{
    const jpeg_decode_memory_alloc_cfg_t mem = {.buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER};
    uint8_t *out = jpeg_alloc_decoder_mem((size_t)aw * ah * 2, &mem, got);
    if (out) esp_cache_msync(out, *got, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
    return out;
}

/* A picture made the size of its place, for the renderer to draw as any
 * picture: takes `px` and gives back the picture to use, which may be the
 * same one. A picture a few pixels short of its place was taken for another
 * picture: the camera lost the glass, an exact one was fetched the slow way,
 * the camera had the glass again, and so on round. */
static uint8_t *fit_to_place(const char *key, uint8_t *px, int *w, int *h)
{
    int aw, ah, sixteenths;
    if (!place_of(key, *w, *h, &aw, &ah, &sixteenths)) return px;
    size_t got = 0;
    uint8_t *out = place_made(aw, ah, &got);
    if (!out) return px;
    if (!scale_into(px, *w, *h, out, got, aw, ah, sixteenths)) { free(out); return px; }
    free(px);
    *w = aw;
    *h = ah;
    return out;
}

/* For frames that go to the glass a band at a time, one picture the place's
 * size is kept from frame to frame: made afresh for each (1.8 MB for a camera
 * 1280 x 720 on the D1001) it was 21 ms of a 99 ms frame. Let go when no
 * frame has wanted it for a few seconds (fit_kept_idle). */
static struct { uint8_t *px; size_t got; int w, h; int64_t used_ms; } s_fit;

static uint8_t *kept_place(int aw, int ah)
{
    if (!s_fit.px || s_fit.w != aw || s_fit.h != ah) {
        free(s_fit.px);
        memset(&s_fit, 0, sizeof s_fit);
        if (!(s_fit.px = place_made(aw, ah, &s_fit.got))) return NULL;
        s_fit.w = aw;
        s_fit.h = ah;
    }
    s_fit.used_ms = now_ms();
    return s_fit.px;
}

static const uint8_t *fit_kept(const uint8_t *px, int w, int h, int aw, int ah, int sixteenths)
{
    uint8_t *kept = kept_place(aw, ah);
    return kept && scale_into(px, w, h, kept, s_fit.got, aw, ah, sixteenths) ? kept : NULL;
}

static void fit_kept_idle(void)
{
    if (s_fit.px && now_ms() - s_fit.used_ms > 5000) {
        free(s_fit.px);
        memset(&s_fit, 0, sizeof s_fit);
    }
}

#ifdef LIT_GLASS_SCALED
/* A block of `buf` (a picture pic_w x pic_h) made black, by the accelerator. */
static bool black_block(uint8_t *buf, size_t got, int pic_w, int pic_h, int x, int y, int w, int h)
{
    static ppa_client_handle_t chip;
    if (w < 1 || h < 1) return true;
    if (!chip) {
        const ppa_client_config_t config = {.oper_type = PPA_OPERATION_FILL, .data_burst_length = PPA_DATA_BURST_LENGTH_64};
        if (ppa_register_client(&config, &chip) != ESP_OK) { chip = NULL; return false; }
    }
    const ppa_fill_oper_config_t job = {
        .out = {.buffer = buf, .buffer_size = (uint32_t)got, .pic_w = (uint32_t)pic_w, .pic_h = (uint32_t)pic_h,
                .block_offset_x = (uint32_t)x, .block_offset_y = (uint32_t)y, .fill_cm = PPA_FILL_COLOR_MODE_RGB565},
        .fill_block_w = (uint32_t)w,
        .fill_block_h = (uint32_t)h,
        .fill_color_val = 0,
        .mode = PPA_TRANS_MODE_BLOCKING,
    };
    return ppa_do_fill(chip, &job) == ESP_OK;
}

/* The bands that went straight in with the frame before, and the place
 * they are in: none when the frame before went another way. */
static uint64_t s_straight;
static int32_t s_straight_of[4];

/* A frame put on the glass band by band, a band being 16 rows of the frame
 * as it came and `sixteenths` rows on the glass. Bands with nothing over them
 * go straight into the panel's frame, scaled and turned in one pass of the
 * pixel accelerator, as many together as lie together: scaling the whole
 * frame to its place and turning that read and wrote the place twice more,
 * 68 ms a frame for a 1280 x 720 camera on the D1001, where one pass takes 19.
 * Bands with something over them are scaled into the picture kept for the
 * place, have what lies over them laid on there, and go on from there
 * (tn_glass_lay). The edges of the place beside the picture are black: made
 * so where bands go straight in that did not go so the frame before. */
static bool frame_in_bands(const int32_t cam[4], const uint8_t *px, int w, int h, int aw, int ah, int s)
{
    const int n = (h + 15) / 16;
    if (n > 64) return false;
    const int ow = w * s / 16, oh = h * s / 16, left = (aw - ow) / 2, top = (ah - oh) / 2;
    if (memcmp(cam, s_straight_of, sizeof s_straight_of) != 0) {
        s_straight = 0;
        memcpy(s_straight_of, cam, sizeof s_straight_of);
    }
    /* Band k: rows 16k on of the frame as it came; rows g0 to g1 - 1 of the
     * place, the first band taking the edge above the picture and the last
     * the edge below. */
#define BAND_TOP(k) ((k) == 0 ? 0 : top + (k) * s)
#define BAND_END(k) ((k) >= n - 1 ? ah : top + ((k) + 1) * s)
    uint64_t bare = 0, straight = 0;
    for (int k = 0; k < n; k++)
        if (tn_glass_bare(s_tn, BAND_TOP(k), BAND_END(k) - BAND_TOP(k))) bare |= 1ull << k;
    for (int k = 0; k < n;) {
        int e = k;
        while (e < n && (bare >> e & 1)) e++;
        if (e > k) {
            const int sy = k * 16, rows = (e * 16 < h ? e * 16 : h) - sy, y = cam[1] + top + k * s;
            const uint64_t run = (e >= 64 ? ~0ull : (1ull << e) - 1) & ~((1ull << k) - 1);
            if (lit_glass_scaled(cam[0] + left, y, (const uint16_t *)px, w, sy, rows, s)) {
                if ((s_straight & run) != run) {
                    if (k == 0) lit_glass_black(cam[0], cam[1], aw, top);
                    if (e == n) lit_glass_black(cam[0], cam[1] + top + oh, aw, ah - top - oh);
                    lit_glass_black(cam[0], y, left, rows * s / 16);
                    lit_glass_black(cam[0] + left + ow, y, aw - left - ow, rows * s / 16);
                }
                straight |= run;
                k = e;
                continue;
            }
            bare &= ~run;   /* could not: these go the other way */
        }
        /* Bands with something over them, as many together as lie together,
         * scaled into the picture kept for the place (from its top, as a
         * picture of their own). Their edges are made black before what lies
         * over them is laid on: what was laid there last time would be laid
         * on again. */
        e = k + 1;
        while (e < n && !(bare >> e & 1)) e++;
        const int g0 = BAND_TOP(k), g1 = BAND_END(e - 1), sy = k * 16, rows = (e * 16 < h ? e * 16 : h) - sy;
        const int py = k == 0 ? top : 0, ph = rows * s / 16;
        uint8_t *band = kept_place(aw, ah);
        if (band && scale_block(px, w, sy, rows, band, s_fit.got, aw, g1 - g0, left, py, s)) {
            black_block(band, s_fit.got, aw, g1 - g0, 0, 0, aw, py);
            black_block(band, s_fit.got, aw, g1 - g0, 0, py + ph, aw, g1 - g0 - py - ph);
            black_block(band, s_fit.got, aw, g1 - g0, 0, py, left, ph);
            black_block(band, s_fit.got, aw, g1 - g0, left + ow, py, aw - left - ow, ph);
            tn_glass_lay(s_tn, g0, g1 - g0, (uint16_t *)band);
        }
        k = e;
    }
#undef BAND_TOP
#undef BAND_END
    s_straight = straight;
    return true;
}
#endif

/* A frame the chip decoded, onto the glass when its camera has the glass,
 * made the size of its place on the way. True when it went, and `px` has
 * been freed; false when the camera has not the glass, and `px` is as it was. */
static bool frame_to_glass(const char *key, uint8_t *px, int w, int h)
{
    int aw = w, ah = h, sixteenths = 16;
    const bool fit = place_of(key, w, h, &aw, &ah, &sixteenths);
#ifdef LIT_GLASS_SCALED
    if (!tn_glass_frame(s_tn, key, aw, ah)) {
        s_straight = 0;
        return false;
    }
    int32_t cam[4];
    if (fit && lv_display_get_rotation(s_display) == LV_DISPLAY_ROTATION_0 && tn_glass_rect(s_tn, cam) &&
        cam[2] == aw && cam[3] == ah) {
        const int64_t t0 = esp_timer_get_time();
        const int64_t rows_before = s_cost.rows_us;
        if (frame_in_bands(cam, px, w, h, aw, ah, sixteenths)) {
            s_cost.rows_us = rows_before + (esp_timer_get_time() - t0);
            free(px);
            return true;
        }
    }
    s_straight = 0;
#else
    if (!tn_glass_frame(s_tn, key, aw, ah)) return false;
#endif
    const uint8_t *rows = fit ? fit_kept(px, w, h, aw, ah, sixteenths) : px;
    if (rows) tn_glass_lay(s_tn, 0, ah, (uint16_t *)(uintptr_t)rows);
    free(px);
    return true;
}
#else
static uint8_t *fit_to_place(const char *key, uint8_t *px, int *w, int *h)
{
    (void)key; (void)w; (void)h;
    return px;
}
static void fit_kept_idle(void) {}
static bool frame_to_glass(const char *key, uint8_t *px, int w, int h)
{
    if (!tn_glass_frame(s_tn, key, w, h)) return false;
    tn_glass_lay(s_tn, 0, h, (uint16_t *)px);
    free(px);
    return true;
}
#endif

/* A camera's frame, as it came: onto the glass a strip at a time when the
 * camera has it, and whole to the renderer when it has not. The frame is kept
 * as it came, for the renderer to ask for whole (glass_frame, below). Takes
 * `jpeg`. */
static void take_jpeg(const char *key, uint8_t *jpeg, size_t len)
{
    free(s_last_frame.jpeg);
    s_last_frame.jpeg = jpeg;
    s_last_frame.len = len;
    snprintf(s_last_frame.key, sizeof s_last_frame.key, "%s", key);
    /* A finger is on the glass, or something moves: the frame is kept as it
     * came, not decoded, and the camera shows the one it had. */
    if (tn_frame_unwanted(s_tn, key)) { s_let_go++; return; }
    const int64_t t0 = esp_timer_get_time();
    int w = 0, h = 0;
    uint8_t *px = jpeg_chip(jpeg, len, &w, &h);
    if (px) {
        s_cost.decode_us += esp_timer_get_time() - t0;
        if (!frame_to_glass(key, px, w, h)) {
            px = fit_to_place(key, px, &w, &h);
            if (!tn_take_image(s_tn, key, w, h, px)) {
                ESP_LOGW(TAG, "picture %s was not taken", key);
                return;
            }
        }
    } else if (jpeg_bands(key, jpeg, len)) {
        /* Put on the glass a strip at a time by this core: the next is
         * asked for no sooner than this one's cost and a third. */
        snprintf(s_paced_key, sizeof s_paced_key, "%s", key);
        s_ask_after_ms = s_asked_ms + (esp_timer_get_time() - t0) * 4 / 3000;
    } else {
        px = jpeg_whole(jpeg, len, &w, &h);
        if (!px || !tn_take_image(s_tn, key, w, h, px)) { ESP_LOGW(TAG, "picture %s was not taken", key); return; }
    }
    s_cost.pictures++;
    s_cost.picture_us += esp_timer_get_time() - t0;
    cost_key(key);
}

/* The renderer is about to draw the camera like everything else, and wants
 * the frame the glass is showing as a picture. */
static void glass_frame(const char *key, void *ctx)
{
    (void)ctx;
    if (!s_last_frame.jpeg || strcmp(s_last_frame.key, key) != 0) return;
    int w = 0, h = 0;
    uint8_t *px = jpeg_chip(s_last_frame.jpeg, s_last_frame.len, &w, &h);
    if (px) px = fit_to_place(key, px, &w, &h);
    else px = jpeg_whole(s_last_frame.jpeg, s_last_frame.len, &w, &h);
    if (px) tn_take_image(s_tn, key, w, h, px);
}
#endif

/* Touches played to the glass, for filming a page with no hand in the
 * picture. The server sends them (event "touch", from the control panel
 * editor, which lets it only for an hour at a time): each is a finger that
 * goes down `at` ms after the list came, stays `ms`, and moves in a straight
 * line from x, y to x2, y2 meanwhile, so one shape is a tap, a hold and a
 * swipe. While one is down it is what the renderer reads; between them, and
 * when the list has run out, the glass's own touch layer is. A new list
 * takes the old one's place, and an empty one stops it. */
#define DEMO_TOUCHES 48
static struct { int32_t at, ms; int16_t x, y, x2, y2; } s_demo[DEMO_TOUCHES];
static int s_demo_n;
static int64_t s_demo_began_ms;

/* Where the last played touch was, on the panel. A played touch is let go
 * there: let go where a finger last was, a slider took that finger's place as
 * its value and a key was let go off itself (9 Dec 2026). */
static int s_let_go_x, s_let_go_y;
static bool s_played_last;

static bool demo_touch(int *x, int *y)
{
    if (!s_demo_n) return false;
    const int64_t t = now_ms() - s_demo_began_ms;
    bool more = false;
    for (int i = 0; i < s_demo_n; i++) {
        if (t < s_demo[i].at + s_demo[i].ms) more = true;
        if (t < s_demo[i].at || t >= s_demo[i].at + s_demo[i].ms) continue;
        const int64_t done = t - s_demo[i].at, of = s_demo[i].ms > 0 ? s_demo[i].ms : 1;
        *x = s_demo[i].x + (int)((s_demo[i].x2 - s_demo[i].x) * done / of);
        *y = s_demo[i].y + (int)((s_demo[i].y2 - s_demo[i].y) * done / of);
        return true;
    }
    if (!more) s_demo_n = 0;
    return false;
}

static void demo_take(const char *json)
{
    cJSON *doc = cJSON_Parse(json);
    const cJSON *list = cJSON_GetObjectItemCaseSensitive(doc, "touches"), *one;
    int n = 0;
    cJSON_ArrayForEach(one, list) {
        if (n == DEMO_TOUCHES) break;
        const cJSON *at = cJSON_GetObjectItemCaseSensitive(one, "at"), *ms = cJSON_GetObjectItemCaseSensitive(one, "ms");
        const cJSON *x = cJSON_GetObjectItemCaseSensitive(one, "x"), *y = cJSON_GetObjectItemCaseSensitive(one, "y");
        const cJSON *x2 = cJSON_GetObjectItemCaseSensitive(one, "x2"), *y2 = cJSON_GetObjectItemCaseSensitive(one, "y2");
        if (!cJSON_IsNumber(at) || !cJSON_IsNumber(ms) || !cJSON_IsNumber(x) || !cJSON_IsNumber(y)) continue;
        s_demo[n].at = at->valueint < 0 ? 0 : at->valueint;
        s_demo[n].ms = ms->valueint < 30 ? 30 : ms->valueint > 10000 ? 10000 : ms->valueint;
        s_demo[n].x = (int16_t)x->valueint;
        s_demo[n].y = (int16_t)y->valueint;
        s_demo[n].x2 = (int16_t)(cJSON_IsNumber(x2) ? x2->valueint : x->valueint);
        s_demo[n].y2 = (int16_t)(cJSON_IsNumber(y2) ? y2->valueint : y->valueint);
        n++;
    }
    s_demo_began_ms = now_ms();
    s_demo_n = n;
    /* Where each lands is shown, unless the list says not to. An empty list
     * (what was playing stopped) leaves the ring as it is: while Demo is on
     * the server keeps it on for a hand's touches too (the value
     * "_touch_mark"), and turns it off with Demo. */
    if (s_tn && n > 0) tn_touch_mark(s_tn, !cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(doc, "mark")));
    ESP_LOGI(TAG, "touches to play: %d", n);
    cJSON_Delete(doc);
}

/* A played touch is a point on the page; LVGL takes every point as the
 * panel's and turns it. So it is turned back first, the other way. */
static void page_to_panel(int *x, int *y)
{
    if (!s_display) return;
    const int ux = *x, uy = *y;
    switch (lv_display_get_rotation(s_display)) {
    case LV_DISPLAY_ROTATION_90:  *x = uy; *y = UI_H - 1 - ux; break;
    case LV_DISPLAY_ROTATION_180: *x = UI_W - 1 - ux; *y = UI_H - 1 - uy; break;
    case LV_DISPLAY_ROTATION_270: *x = UI_W - 1 - uy; *y = ux; break;
    default: break;
    }
}

#ifdef LIT_TOUCH_TASK
/* The touch layer is asked on a task of its own, a hundred times a second,
 * and not by the renderer as it comes round: a heavy page (a camera playing
 * under translucent cards) keeps the renderer away for 160 ms at a time, and a
 * tap that came and went inside that was never seen. What the task saw is
 * kept until the renderer has read it, so the shortest tap is one press. */
static volatile int s_touch_x, s_touch_y;
static volatile int64_t s_touch_seen_ms = -1000;
static volatile bool s_touch_unread;

static void touch_task(void *arg)
{
    (void)arg;
    for (;;) {
        int x, y;
        if (lit_glass_touch(&x, &y)) {
            /* The start of each touch is said: where it lands is the first
             * thing to know of a tap that did nothing. */
            if (now_ms() - s_touch_seen_ms > 250) ESP_LOGD(TAG, "touch at %d,%d", x, y);
            s_touch_x = x;
            s_touch_y = y;
            s_touch_seen_ms = now_ms();
            s_touch_unread = true;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

static void pointer(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    int played_x, played_y;
    if (demo_touch(&played_x, &played_y)) {
        page_to_panel(&played_x, &played_y);
        data->point.x = s_let_go_x = played_x;
        data->point.y = s_let_go_y = played_y;
        data->state = LV_INDEV_STATE_PRESSED;
        s_played_last = true;
        return;
    }
    bool down = now_ms() - s_touch_seen_ms < TOUCH_HOLD_MS;
    if (s_touch_unread) {
        /* Down for this reading at least, however long ago it was let go. */
        s_touch_unread = false;
        down = true;
    }
    if (down) s_played_last = false;
    data->point.x = s_played_last ? s_let_go_x : s_touch_x;
    data->point.y = s_played_last ? s_let_go_y : s_touch_y;
    data->state = down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}
#else
static void pointer(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    int played_x, played_y;
    if (demo_touch(&played_x, &played_y)) {
        page_to_panel(&played_x, &played_y);
        data->point.x = s_let_go_x = played_x;
        data->point.y = s_let_go_y = played_y;
        data->state = LV_INDEV_STATE_PRESSED;
        s_played_last = true;
        return;
    }
    /* A resistive layer lets go for a reading or two under a steady finger;
     * taken as it comes, one press is two taps. */
    static int x, y;
    static int64_t seen_ms = -1000;
    if (lit_glass_touch(&x, &y)) seen_ms = now_ms();
    const bool down = now_ms() - seen_ms < TOUCH_HOLD_MS;
    if (down) s_played_last = false;
    data->point.x = s_played_last ? s_let_go_x : x;
    data->point.y = s_played_last ? s_let_go_y : y;
    data->state = down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}
#endif

static lv_obj_t *s_boot, *s_boot_lines;   /* the start-up screen, while it is up */

/* What a touch landed on, for each press and each click: the thing a tap that
 * did nothing went to. Said only with the log turned up to debug; it found
 * the night's veil taking every touch (7 Dec 2026). */
static void on_pointer_event(lv_event_t *e)
{
    lv_obj_t *o = lv_indev_get_active_obj();
    if (!o) {
        ESP_LOGD(TAG, "%s on nothing", lv_event_get_code(e) == LV_EVENT_CLICKED ? "click" : "press");
        return;
    }
    lv_obj_t *root = o;
    int depth = 0;
    while (lv_obj_get_parent(root)) { root = lv_obj_get_parent(root); depth++; }
    const char *layer = root == lv_layer_sys() ? "sys" : root == lv_layer_top() ? "top" : "page";
    lv_area_t a;
    lv_obj_get_coords(o, &a);
    ESP_LOGD(TAG, "%s on the %s layer, depth %d, child %d of %d, at %d,%d to %d,%d; %d children, fill %d%s; light %d",
             lv_event_get_code(e) == LV_EVENT_CLICKED ? "click" : "press", layer, depth,
             (int)lv_obj_get_index(o), (int)lv_obj_get_child_count(lv_obj_get_parent(o) ? lv_obj_get_parent(o) : o),
             (int)a.x1, (int)a.y1, (int)a.x2, (int)a.y2, (int)lv_obj_get_child_count(o),
             (int)lv_obj_get_style_bg_opa(o, 0), o == s_boot ? ", the start-up screen" : "",
             s_tn ? tn_brightness(s_tn) : -1);
}

/* ---- what a gesture cost --------------------------------------------------
 *
 * From the moment a finger is down, or anything scrolls or the page changes,
 * until GESTURE_ENDS_MS after all of that is over: how many pictures were
 * drawn and how fast, what each cost (LVGL's drawing, the copy onto the glass,
 * any wait for the panel), the first picture after the touch, the longest the
 * loop went without a turn, and the camera frames let go unseen. One line a
 * gesture, with the switches as they were, so two ways can be set side by
 * side on the glass. */
#define GESTURE_ENDS_MS 500
static lv_indev_t *s_indev;
static struct {
    bool on;
    int64_t began_ms, busy_ms, first_ms, render_start_us;
    int repaints, frames_let_go;
    int64_t total_us, flush_us, wait_us, worst_us, gap_us;
    int64_t flush_was_us, wait_was_us;
} s_gesture;

static bool gesture_busy(void)
{
    if (!s_indev || !s_display) return false;
    return lv_indev_get_state(s_indev) == LV_INDEV_STATE_PRESSED || lv_indev_get_scroll_obj(s_indev) ||
           lv_display_get_screen_prev(s_display) != NULL;
}

static void gesture_render(bool start)
{
    if (!s_gesture.on) return;
    if (start) {
        s_gesture.render_start_us = esp_timer_get_time();
        s_gesture.flush_was_us = s_flush_us;
        s_gesture.wait_was_us = s_wait_us;
        return;
    }
    const int64_t took = esp_timer_get_time() - s_gesture.render_start_us;
    s_gesture.repaints++;
    s_gesture.total_us += took;
    s_gesture.flush_us += s_flush_us - s_gesture.flush_was_us;
    s_gesture.wait_us += s_wait_us - s_gesture.wait_was_us;
    if (took > s_gesture.worst_us) s_gesture.worst_us = took;
    if (!s_gesture.first_ms) s_gesture.first_ms = now_ms() - s_gesture.began_ms;
}

static void gesture_tick(int64_t loop_gap_us)
{
    const int64_t now = now_ms();
    const bool busy = gesture_busy();
    if (busy) {
        if (!s_gesture.on) {
            memset(&s_gesture, 0, sizeof s_gesture);
            s_gesture.on = true;
            s_gesture.began_ms = now;
            s_gesture.frames_let_go = s_let_go;
        }
        s_gesture.busy_ms = now;
    }
    if (!s_gesture.on) return;
    if (loop_gap_us > s_gesture.gap_us) s_gesture.gap_us = loop_gap_us;
    if (busy || now - s_gesture.busy_ms < GESTURE_ENDS_MS) return;
    s_gesture.on = false;
    s_gesture.frames_let_go = s_let_go - s_gesture.frames_let_go;
    const int n = s_gesture.repaints ? s_gesture.repaints : 1;
    const int64_t span = s_gesture.busy_ms - s_gesture.began_ms + GESTURE_ENDS_MS;
    ESP_LOGI(TAG, "gesture: %.1f s, %d pictures (%.1f a second); a picture %lld ms: drawing %lld, onto the glass %lld, "
                  "waiting for the panel %lld; worst %lld; first picture %lld ms after the touch; longest stall %lld ms; "
                  "camera frames let go %d [direct %d, wait %d]",
             span / 1000.0, s_gesture.repaints, s_gesture.repaints * 1000.0 / (span ? span : 1),
             s_gesture.total_us / n / 1000, (s_gesture.total_us - s_gesture.flush_us - s_gesture.wait_us) / n / 1000,
             s_gesture.flush_us / n / 1000, s_gesture.wait_us / n / 1000, s_gesture.worst_us / 1000,
             (long long)s_gesture.first_ms, s_gesture.gap_us / 1000, s_gesture.frames_let_go, s_lab.direct, s_lab.wait);
}

/* A value the server set for the switches above. */
static bool lab_value(const char *key, const char *json)
{
    if (strncmp(key, "_lab_", 5) != 0) return false;
    const bool on = json && (strcmp(json, "true") == 0 || strcmp(json, "1") == 0);
    if (strcmp(key, "_lab_direct") == 0) lab_mode(s_display, on);
    else if (strcmp(key, "_lab_wait") == 0) s_lab.wait = on;
    else if (strcmp(key, "_lab_move") == 0) s_lab.move = on;
    else if (strcmp(key, "_lab_hush") == 0) tn_hush(s_tn, on);
    else if (strcmp(key, "_lab_straight") == 0) tn_sheet_straight(s_tn, on);
#ifdef LIT_KEEP_PAGES
    else if (strcmp(key, "_lab_keep") == 0) tn_keep_pages(s_tn, on ? LIT_KEEP_PAGES : 0);
#endif
    ESP_LOGI(TAG, "lab: %s %s", key + 5, on ? "on" : "off");
    return true;
}

/* ---- motion: how evenly the glass moves --------------------------------------
 *
 * A run of repaints each within MOTION_GAP_MS of the last (a finger, a coast,
 * a page that slides, anything that animates) is one motion, and is said in a
 * line when it ends: how many of the panel's readings in it showed a new
 * picture, how many showed the last one again, how many pictures were never
 * shown (two written between the same two readings), and the time between
 * pictures. A glass that moves as it should shows a new picture at every
 * reading. Long runs (a playing camera) are said every MOTION_LONGEST_MS. */
#define MOTION_GAP_MS 100
#define MOTION_LONGEST_MS 4000
#define MOTION_MAX 400
__attribute__((weak)) uint32_t lit_glass_refreshes(void) { return 0; }
static struct {
    int n, lost;
    int64_t first_us, last_us, draw_us, worst_draw_us, wait_us, copy_us, moved_us, px, worst_px;
    int64_t wait_was, copy_was, px_was;
    uint32_t first_ref, last_ref, shown;
    bool finger;
    uint16_t gap_ms[MOTION_MAX];
} s_motion;

static int by_short(const void *a, const void *b) { return (int)*(const uint16_t *)a - (int)*(const uint16_t *)b; }

static bool gesture_busy(void);

static void motion_say(void)
{
    const int gaps = s_motion.n - 1 < MOTION_MAX ? s_motion.n - 1 : MOTION_MAX;
    if (s_motion.n >= 8 && gaps > 0) {
        qsort(s_motion.gap_ms, (size_t)gaps, sizeof s_motion.gap_ms[0], by_short);
        int over20 = 0, over34 = 0;
        for (int i = 0; i < gaps; i++) { over20 += s_motion.gap_ms[i] > 20; over34 += s_motion.gap_ms[i] > 34; }
        const int64_t span_us = s_motion.last_us - s_motion.first_us;
        const uint32_t readings = s_motion.last_ref - s_motion.first_ref;
        ESP_LOGI(TAG, "motion%s: %d pictures in %lld ms (%.1f a second); the panel read %u frames, %u of them new%s, %d pictures never shown; "
                      "between pictures %u ms middle, %u at 95%%, %u worst, %d over 20 ms, %d over 34; drawing %lld ms, worst %lld; "
                      "of it waiting %lld, copying %lld; changed %lld px a picture, most %lld; of the copying, moving in the band %lld",
                 s_motion.finger ? " (finger)" : "", s_motion.n, span_us / 1000, gaps * 1e6 / (span_us ? span_us : 1),
                 (unsigned)readings, (unsigned)s_motion.shown, readings ? "" : " (no count on this board)", s_motion.lost,
                 s_motion.gap_ms[gaps / 2], s_motion.gap_ms[gaps * 95 / 100], s_motion.gap_ms[gaps - 1], over20, over34,
                 s_motion.draw_us / s_motion.n / 1000, s_motion.worst_draw_us / 1000,
                 s_motion.wait_us / s_motion.n / 1000, s_motion.copy_us / s_motion.n / 1000, s_motion.px / s_motion.n, s_motion.worst_px,
                 s_motion.moved_us / s_motion.n / 1000);
    }
    memset(&s_motion, 0, sizeof s_motion);
}

static void motion_frame(int64_t began_us)
{
    const int64_t now = esp_timer_get_time();
    const uint32_t ref = lit_glass_refreshes();
    const int64_t px = s_changed_px - s_motion.px_was, waited = s_wait_us - s_motion.wait_was, copied = s_flush_us - s_motion.copy_was;
    /* A scroll step is moved as LVGL scrolls, before its repaint starts: it
     * is counted from the last picture. */
    static int64_t moved_seen;
    const int64_t moved = s_moved_us - moved_seen;
    moved_seen = s_moved_us;
    if (s_motion.n && now - s_motion.last_us > MOTION_GAP_MS * 1000) motion_say();
    if (!s_motion.n) { s_motion.first_us = now; s_motion.first_ref = ref; }
    else {
        const int i = s_motion.n - 1;
        const int64_t gap = (now - s_motion.last_us) / 1000;
        if (i < MOTION_MAX) s_motion.gap_ms[i] = (uint16_t)(gap > 60000 ? 60000 : gap);
        if (ref == s_motion.last_ref) s_motion.lost++;   /* the one before was never read out */
        else s_motion.shown++;
    }
    s_motion.last_us = now;
    s_motion.last_ref = ref;
    s_motion.n++;
    s_motion.px += px;
    if (px > s_motion.worst_px) s_motion.worst_px = px;
    s_motion.wait_us += waited;
    s_motion.copy_us += copied;
    s_motion.moved_us += moved;
    const int64_t drew = now - began_us;
    s_motion.draw_us += drew;
    if (drew > s_motion.worst_draw_us) s_motion.worst_draw_us = drew;
    if (gesture_busy()) s_motion.finger = true;
    if (now - s_motion.first_us > MOTION_LONGEST_MS * 1000) motion_say();
}

#ifdef LIT_GLASS_ROWS
/* What goes straight onto the glass (glass_rows: a page or the sheet that
 * slides, a playing camera) is no repaint of LVGL's, and the motion line
 * never sees it. Its steps are counted here the same way: the rows written in
 * one turn of the loop are one step (a slide writes the two pages' parts, one
 * after the other), and a run of steps each within MOTION_GAP_MS of the last
 * is said in a line when it ends. */
static uint32_t s_turn;   /* turns of the loop, counted up for ever */
static struct {
    int n;
    uint32_t turn;
    int64_t first_us, last_us, step_us, copy_us, worst_us, px;
    uint32_t first_ref, last_ref, shown;
} s_straight_run;

static void straight_say(void)
{
    if (s_straight_run.n >= 4) {
        const int64_t span_us = s_straight_run.last_us - s_straight_run.first_us;
        const uint32_t readings = s_straight_run.last_ref - s_straight_run.first_ref;
        ESP_LOGI(TAG, "straight: %d steps onto the glass in %lld ms (%.1f a second); the panel read %u frames, %u of them new%s; "
                      "a step copying %lld us, worst %lld; %lld px a step",
                 s_straight_run.n, span_us / 1000, (s_straight_run.n - 1) * 1e6 / (span_us ? span_us : 1),
                 (unsigned)readings, (unsigned)s_straight_run.shown, readings ? "" : " (no count on this board)",
                 s_straight_run.copy_us / s_straight_run.n, s_straight_run.worst_us, s_straight_run.px / s_straight_run.n);
    }
    memset(&s_straight_run, 0, sizeof s_straight_run);
}

static void straight_step(int64_t t0, int64_t took, int64_t px)
{
    if (s_straight_run.n && t0 - s_straight_run.last_us > MOTION_GAP_MS * 1000) straight_say();
    const uint32_t ref = lit_glass_refreshes();
    if (!s_straight_run.n || s_turn != s_straight_run.turn) {   /* a new step */
        s_straight_run.turn = s_turn;
        if (!s_straight_run.n) { s_straight_run.first_us = t0; s_straight_run.first_ref = ref; }
        else if (ref != s_straight_run.last_ref) s_straight_run.shown++;
        s_straight_run.n++;
        s_straight_run.step_us = 0;
        s_straight_run.last_ref = ref;
    }
    s_straight_run.last_us = t0 + took;
    s_straight_run.step_us += took;
    s_straight_run.copy_us += took;
    s_straight_run.px += px;
    if (s_straight_run.step_us > s_straight_run.worst_us) s_straight_run.worst_us = s_straight_run.step_us;
    if (s_straight_run.last_us - s_straight_run.first_us > MOTION_LONGEST_MS * 1000) straight_say();
}
#endif

/* From the loop: a motion that has ended is said now, not at the next one. */
static void motion_idle(void)
{
    if (s_motion.n && esp_timer_get_time() - s_motion.last_us > MOTION_GAP_MS * 1000) motion_say();
#ifdef LIT_GLASS_ROWS
    if (s_straight_run.n && esp_timer_get_time() - s_straight_run.last_us > MOTION_GAP_MS * 1000) straight_say();
#endif
}

/* How long a repaint took, said when it was long enough to be felt: what a
 * page change or a heavy page costs on this board is read off the log. */
static void on_render(lv_event_t *e)
{
    static int64_t began_us;
    if (lv_event_get_code(e) == LV_EVENT_RENDER_START) {
        began_us = esp_timer_get_time();
        s_motion.wait_was = s_wait_us; s_motion.copy_was = s_flush_us; s_motion.px_was = s_changed_px;
    } else {
        motion_frame(began_us);
    }
    gesture_render(lv_event_get_code(e) == LV_EVENT_RENDER_START);
    static int64_t began_ms, flush_was_ms;
    if (lv_event_get_code(e) == LV_EVENT_RENDER_START) {
        began_ms = now_ms();
        flush_was_ms = s_cost.flush_ms;
        return;
    }
    const int64_t took = now_ms() - began_ms;
    s_cost.repaints++;
    s_cost.repaint_ms += took;
    if (took > s_cost.worst_ms) s_cost.worst_ms = took;
    /* Each one is said only when no camera is playing: one that is repaints
     * all the time, and has the ten-second line. */
    if (took >= 120 && !s_cost.pictures)
        ESP_LOGI(TAG, "a repaint took %lld ms (%lld of it to the panel)", took, s_cost.flush_ms - flush_was_ms);
}

/* ---- the start-up screen ---------------------------------------------------
 *
 * A lit glass is on from the moment it has power, so it says what it is doing
 * while it comes up: the Tesserae mark top left, and under it a line for each
 * step, as a computer's start-up does. It lies over the page, which is built
 * beneath it, and goes when the connection is up or has had its time. */

#define BOOT_LONGEST_MS 12000   /* no server in this long: the page, as it was kept */
#define BOOT_STAYS_MS 700       /* the last line is read before it goes */

static int64_t s_boot_began_ms, s_boot_done_ms;
static int s_boot_max_lines;

static lv_obj_t *boot_rect(lv_obj_t *parent, int x, int y, int w, int h, uint32_t colour, int radius)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, lv_color_hex(colour), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(o, radius, 0);
    return o;
}

/* The server mark, as the brand has it: an ink tile, red top right, paper
 * bottom left, each of the two rounded at its outer corner only. */
static void boot_mark(lv_obj_t *parent, int x, int y, int side)
{
    lv_obj_t *tile = boot_rect(parent, x, y, side, side, 0x1C1B19, side * 72 / 256);
    lv_obj_set_style_border_width(tile, 1, 0);
    lv_obj_set_style_border_color(tile, lv_color_hex(0xEDE9DF), 0);
    lv_obj_set_style_border_opa(tile, LV_OPA_30, 0);
    const int a = side * 55 / 256, mid = side / 2, q = mid - a, r = side * 27 / 256;
    /* Rounded all round, then squared off where the brand's is square. */
    boot_rect(tile, mid - 1, a - 1, q, q, 0xD0493C, r);
    boot_rect(tile, mid - 1, a - 1, q / 2, q, 0xD0493C, 0);
    boot_rect(tile, mid - 1, a - 1 + q / 2, q, q - q / 2, 0xD0493C, 0);
    boot_rect(tile, a - 1, mid - 1, q, q, 0xFFFDF8, r);
    boot_rect(tile, a - 1 + q / 2, mid - 1, q - q / 2, q, 0xFFFDF8, 0);
    boot_rect(tile, a - 1, mid - 1, q, q / 2, 0xFFFDF8, 0);
}

static void boot_line(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void boot_line(const char *fmt, ...)
{
    char text[112];
    va_list args;
    va_start(args, fmt);
    vsnprintf(text, sizeof text, fmt, args);
    va_end(args);
    ESP_LOGI(TAG, "start-up: %s", text);
    if (!s_boot_lines) return;
    while ((int)lv_obj_get_child_count(s_boot_lines) >= s_boot_max_lines)
        lv_obj_delete(lv_obj_get_child(s_boot_lines, 0));
    lv_obj_t *line = lv_label_create(s_boot_lines);
    lv_label_set_long_mode(line, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_width(line, lv_pct(100));
    lv_label_set_text(line, text);
}

static void boot_begin(void)
{
    /* The mark a sixth of the glass's short side: 133 px on the D1001, 80 on
     * a 480 px glass. It is drawn of rectangles, so it is sharp at any size. */
    const int short_side = UI_W < UI_H ? UI_W : UI_H;
    const int pad = UI_W >= 400 ? 20 : 12, side = short_side / 6 > 32 ? short_side / 6 : 32;
    s_boot = boot_rect(lv_layer_top(), 0, 0, UI_W, UI_H, 0x0B0B0A, 0);
    lv_obj_add_flag(s_boot, LV_OBJ_FLAG_CLICKABLE);   /* a touch does not reach the page under it */
    boot_mark(s_boot, pad, pad, side);
    lv_obj_t *name = lv_label_create(s_boot);
    lv_label_set_text(name, "Tesserae");
    lv_obj_set_style_text_color(name, lv_color_hex(0xFFFDF8), 0);
    lv_obj_set_style_text_letter_space(name, 1, 0);
    lv_obj_set_pos(name, pad + side + 12, pad + side / 2 - 8);

    const int top = pad + side + pad, line_h = lv_font_get_line_height(LV_FONT_DEFAULT) + 4;
    s_boot_lines = lv_obj_create(s_boot);
    lv_obj_remove_style_all(s_boot_lines);
    lv_obj_remove_flag(s_boot_lines, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(s_boot_lines, pad, top);
    lv_obj_set_size(s_boot_lines, UI_W - 2 * pad, UI_H - top - pad);
    lv_obj_set_flex_flow(s_boot_lines, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_boot_lines, 4, 0);
    lv_obj_set_style_text_color(s_boot_lines, lv_color_hex(0xA8A49A), 0);
    s_boot_max_lines = (UI_H - top - pad) / line_h;
    if (s_boot_max_lines < 3) s_boot_max_lines = 3;
    s_boot_began_ms = now_ms();
    s_boot_done_ms = 0;
}

/* The glass has been turned while the start-up screen is up: it takes the
 * new sides. */
static void boot_fit(void)
{
    if (!s_boot || !s_display) return;
    const int w = lv_display_get_horizontal_resolution(s_display), h = lv_display_get_vertical_resolution(s_display);
    lv_obj_set_size(s_boot, w, h);
    if (s_boot_lines) lv_obj_set_width(s_boot_lines, w - 2 * (UI_W >= 400 ? 20 : 12));
}

/* The screen goes: the page beneath it is whole already. */
static void boot_end(void)
{
    if (!s_boot) return;
    lv_obj_delete(s_boot);
    s_boot = s_boot_lines = NULL;
    if (s_tn) glass_light(tn_brightness(s_tn));
}

static void boot_tick(void)
{
    if (!s_boot) return;
    const int64_t now = now_ms();
    if ((s_boot_done_ms && now - s_boot_done_ms >= BOOT_STAYS_MS) || now - s_boot_began_ms >= BOOT_LONGEST_MS)
        boot_end();
}

/* The sheet's Restart key, tapped twice. The board starts again a moment
 * later, once the frame that says "Restarting" is on the glass. What memory
 * there was is said first: a board that is restarted because it has run
 * short leaves a line that says how short, and a note the server is sent on
 * the first beat after (diag_run.h). */
#define RESTART_AFTER_MS 400
static int64_t s_restart_at_ms;

static void on_restart(void *ctx)
{
    (void)ctx;
    diag_run_note_restart();
    s_restart_at_ms = now_ms() + RESTART_AFTER_MS;
}

static void restart_tick(void)
{
    if (s_restart_at_ms && now_ms() >= s_restart_at_ms) esp_restart();
}

static void on_action(const char *id, const char *value, void *ctx)
{
    (void)ctx;
    ESP_LOGI(TAG, "action %s", id);   /* not its value: that may be a door code */
    native_net_action(id, value);
}

/* A picture the page has a place for: asked of the server at that size, in
 * colour. It is held by the connection while it arrives and copied by the
 * renderer when it is taken, so for a moment it is in memory twice. */
static void on_image_wanted(const char *key, int32_t w, int32_t h, void *ctx)
{
    (void)ctx;
#if !CONFIG_SPIRAM
    /* All of it comes out of the RAM the page lives in: one that would leave
     * less than the page needs to change is not asked for at all. */
    const size_t twice = (size_t)w * h * 2 * 2;
    if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < (size_t)w * h * 2 ||
        esp_get_free_heap_size() < twice + 24 * 1024) {
        ESP_LOGW(TAG, "picture %s %dx%d is more than this board has room for", key, (int)w, (int)h);
        return;
    }
#endif
#ifdef LIT_JPEG_BANDS
    asked_note(key, (int)w, (int)h);
#endif
    /* The camera that is put on the glass a strip at a time is asked for its
     * next frame no sooner than the board has room for it (take_jpeg, below,
     * says when). Every other picture is asked for as it comes: held with it,
     * a second camera on the page waited on the first, and lost its turn when
     * the first asked again. */
    const bool paced = strcmp(key, s_paced_key) == 0;
    if (paced && now_ms() < s_ask_after_ms) {
        snprintf(s_held_ask.key, sizeof s_held_ask.key, "%s", key);
        s_held_ask.w = (int)w;
        s_held_ask.h = (int)h;
        s_held_ask.waiting = true;
        return;
    }
    if (paced || !s_paced_key[0]) {
        s_held_ask.waiting = false;
        s_asked_ms = now_ms();
    }
    if (!native_net_image(key, (int)w, (int)h, 0)) ESP_LOGW(TAG, "picture %s could not be asked for", key);
}

/* The ask that was held back, made when its time has come. */
static void ask_held(void)
{
    if (!s_held_ask.waiting || now_ms() < s_ask_after_ms) return;
    s_held_ask.waiting = false;
    s_asked_ms = now_ms();
    if (!native_net_image(s_held_ask.key, s_held_ask.w, s_held_ask.h, 0))
        ESP_LOGW(TAG, "picture %s could not be asked for", s_held_ask.key);
}

static void on_brightness(int percent, void *ctx)
{
    (void)ctx;
    ESP_LOGD(TAG, "light: %d%%", percent);   /* every step of a fade comes through here */
    if (s_boot) return;   /* the start-up screen is at full light; the page's own comes after */
#if CONFIG_SPIRAM
    s_dark_since_ms = 0;
#endif
    glass_light(percent);
}

/* Local time for the clock on the glass: the chip's clock, which the server
 * sets, moved by the offset its heartbeat gives. */
static bool local_time(struct tm *out, void *ctx)
{
    (void)ctx;
    time_t t = time(NULL);
    if (t < 1600000000) return false;
    t += s_clock_offset_s;
    return gmtime_r(&t, out) != NULL;
}

static const char WAITING_SCENE_JSON[] =
    "{\"scene\":0,\"pages\":[{\"root\":{\"type\":\"col\",\"children\":["
    "{\"type\":\"card\",\"grow\":1,\"children\":["
    "{\"type\":\"text\",\"style\":\"title\",\"text\":\"Tesserae\"},"
    "{\"type\":\"text\",\"muted\":true,\"text\":\"Connecting to the server\"}]}]}}]}";

/* Without PSRAM the scene's tree comes out of the RAM the page needs: what
 * only the server reads is dropped from the text before it is parsed. */
static void lighten(char *scene_json)
{
#if !CONFIG_SPIRAM
    scene_trim_member(scene_json, "sources");
    scene_trim_member(scene_json, "actions");
#else
    (void)scene_json;
#endif
}

#if CONFIG_SPIRAM
/* A new scene is kept in flash here, not by the connection. While flash is
 * written the chip cannot read its external memory, and a panel that is fed
 * its picture from there, sixty times a second, shows it torn or wrapped
 * round for as long as the write takes: over a second for a large scene. So
 * when the scene is another of the screen's panels, which the renderer brings
 * up from dark in any case, the light goes out first and the write is done in
 * the dark. A change to the panel that is up is written as it was. */
static char s_panel_up[24];

static void panel_of(const char *scene_json, char *out, size_t cap)
{
    out[0] = 0;
    const char *at = strstr(scene_json, "\"_panel\"");
    if (!at) return;
    at = strchr(at + 8, ':');
    if (!at) return;
    at++;
    while (*at == ' ') at++;
    if (*at != '"') return;
    at++;
    size_t n = 0;
    while (at[n] && at[n] != '"' && n + 1 < cap) { out[n] = at[n]; n++; }
    out[n] = 0;
}

static void keep_scene(const char *scene_json)
{
    char panel[sizeof s_panel_up];
    panel_of(scene_json, panel, sizeof panel);
    const bool another = s_scene_stands && s_panel_up[0] && panel[0] && strcmp(panel, s_panel_up) != 0;
    if (another && !s_boot) { glass_light(0); s_dark_since_ms = now_ms(); }
    const int64_t t0 = now_ms();
    native_store_save(scene_json, strlen(scene_json));
    ESP_LOGI(TAG, "scene kept in flash in %lld ms%s", now_ms() - t0, another ? ", in the dark" : "");
    snprintf(s_panel_up, sizeof s_panel_up, "%s", panel);
}

/* The renderer brings the light back as the new panel comes up. Should it
 * not, the glass is not left dark. */
static void light_back(void)
{
    if (!s_dark_since_ms || now_ms() - s_dark_since_ms < 3000) return;
    s_dark_since_ms = 0;
    if (s_tn) glass_light(tn_brightness(s_tn));
}
#endif

/* What the connection brought, taken on this task: the renderer is called
 * from here alone. */
#if defined(LIT_GLASS_ROWS) && !CONFIG_FREERTOS_UNICORE
static void glass_up_task(void *arg)
{
    *(volatile int *)arg = lit_glass_init() ? 1 : 0;
    vTaskDelete(NULL);
}
#endif

static void take_messages(QueueHandle_t queue)
{
    native_msg_t msg;
    while (xQueueReceive(queue, &msg, 0) == pdTRUE) {
        if (msg.kind == NATIVE_MSG_CLOCK) {
            if (msg.n != s_clock_offset_s) ESP_LOGI(TAG, "local time is UTC%+d min", (int)(msg.n / 60));
            s_clock_offset_s = msg.n;
        } else if (msg.kind == NATIVE_MSG_NOTE) {
            if (s_boot && msg.a) boot_line("%s", msg.a);
            if (s_boot && msg.n && !s_boot_done_ms) s_boot_done_ms = now_ms();
        } else if (msg.kind == NATIVE_MSG_IMAGE) {
            const int w = msg.n >> 16, h = msg.n & 0xFFFF;
            /* The renderer takes the memory with the picture: a camera's
             * frame is not copied on its way to the glass. */
            const int64_t t0 = esp_timer_get_time();
            if (msg.b && !tn_take_image(s_tn, msg.a, w, h, (uint8_t *)msg.b))
                ESP_LOGW(TAG, "picture %s %dx%d was not taken", msg.a, w, h);
            else if (msg.b) { s_cost.pictures++; s_cost.picture_us += esp_timer_get_time() - t0; cost_key(msg.a); }
            msg.b = NULL;
        } else if (msg.kind == NATIVE_MSG_TOUCH) {
            if (msg.a) demo_take(msg.a);
        } else if (msg.kind == NATIVE_MSG_JPEG) {
#ifdef LIT_JPEG_BANDS
            if (msg.b) take_jpeg(msg.a, (uint8_t *)msg.b, (size_t)msg.n);
            native_net_frame_shown(msg.a);
            msg.b = NULL;
            /* One frame a round: a camera whose frames come quicker than they
             * are put on the glass otherwise kept this loop going for ever, and
             * nothing else (a touch, a timer) had a turn. Seen on the D1001
             * with cards over a camera: 81 s without one. */
            free(msg.a);
            return;
#endif
        } else if (msg.kind == NATIVE_MSG_SCENE) {
            char err[96];
            int64_t t0 = now_ms();
#if !CONFIG_SPIRAM
            /* The renderer holds the old scene while it builds the new one, and
             * two do not fit here. The new one is already kept in flash, so
             * start again and come up with it. */
            if (s_scene_stands && native_store_available()) {
                ESP_LOGW(TAG, "a new scene, and no room for two: restarting into it");
                vTaskDelay(pdMS_TO_TICKS(100));
                esp_restart();
            }
#endif
#if CONFIG_SPIRAM
            keep_scene(msg.a);
#endif
            lighten(msg.a);
            take_turn(msg.a);
            boot_fit();
            native_net_paces(msg.a);   /* before the build, which asks for the pictures */
            if (tn_load(s_tn, msg.a, err, sizeof err))
            {
                s_scene_stands = true;
                ESP_LOGI(TAG, "scene from the server built in %lld ms; heap free %u, least ever %u", now_ms() - t0,
                         (unsigned)esp_get_free_heap_size(), (unsigned)esp_get_minimum_free_heap_size());
            }
            else ESP_LOGW(TAG, "scene from the server refused: %s", err);
        } else if (msg.kind == NATIVE_MSG_VALUE && lab_value(msg.a, msg.b)) {
            /* a switch for measuring, not the scene's */
        } else if (msg.kind == NATIVE_MSG_VALUE) {
            if (!tn_set(s_tn, msg.a, msg.b)) ESP_LOGW(TAG, "value %s is not JSON", msg.a);
        }
        free(msg.a);
        free(msg.b);
    }
}

static void stop(const char *why)
{
    ESP_LOGE(TAG, "%s", why);
    while (1) vTaskDelay(pdMS_TO_TICKS(1000));
}

bool native_run(int woke_key)
{
    (void)woke_key;
    ESP_LOGW(TAG, "NATIVE_UI on a lit glass: %dx%d", UI_W, UI_H);
    /* The panel's interrupt lands on the core that brings the panel up. It
     * is a heavy one (the frame is copied out of PSRAM in it), so on a chip
     * with two cores it is the first, and the renderer has the second. */
#if defined(LIT_GLASS_ROWS) && !CONFIG_FREERTOS_UNICORE
    static volatile int panel_up = -1;
    if (xTaskCreatePinnedToCore(glass_up_task, "lit_glass_up", 6144, (void *)&panel_up, 5, NULL, 0) == pdPASS)
        while (panel_up < 0) vTaskDelay(pdMS_TO_TICKS(5));
    else panel_up = lit_glass_init();
    if (!panel_up) stop("the panel did not come up");
#else
    if (!lit_glass_init()) stop("the panel did not come up");
#endif

    const size_t band_bytes = (size_t)UI_W * BAND_ROWS * 2;
#ifdef LIT_GLASS_NATIVE_ORDER
    /* Copied into the panel's frame, not sent from: any memory will do, and
     * the internal kind is short beside the panel's own buffers. */
    void *band = heap_caps_malloc(band_bytes, MALLOC_CAP_SPIRAM);
#else
    void *band = heap_caps_malloc(band_bytes, MALLOC_CAP_DMA);
#endif
    if (!band) stop("no memory for the picture");

    lv_init();
    lv_tick_set_cb(tick);
    lv_display_t *display = lv_display_create(UI_W, UI_H);
    s_display = display;
    lv_display_set_color_format(display, LV_COLOR_FORMAT_RGB565);
#ifdef LIT_TEAR_FREE
    lv_display_set_buffers(display, band, NULL, band_bytes, LV_DISPLAY_RENDER_MODE_DIRECT);
#else
    lv_display_set_buffers(display, band, NULL, band_bytes, LV_DISPLAY_RENDER_MODE_PARTIAL);
#endif
    lv_display_set_flush_cb(display, flush);
    lv_display_add_event_cb(display, on_render, LV_EVENT_RENDER_START, NULL);
    lv_display_add_event_cb(display, on_render, LV_EVENT_RENDER_READY, NULL);
    lv_indev_t *indev = lv_indev_create();
    s_indev = indev;
    lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(indev, pointer);
    lv_indev_add_event_cb(indev, on_pointer_event, LV_EVENT_PRESSED, NULL);
    lv_indev_add_event_cb(indev, on_pointer_event, LV_EVENT_CLICKED, NULL);
#ifdef LIT_TOUCH_TASK
    if (xTaskCreate(touch_task, "lit_touch", 3072, NULL, 6, NULL) != pdPASS)
        ESP_LOGE(TAG, "no memory for the touch task: touches will not be read");
#endif

    /* The start-up screen first, and the light with it: everything after
     * this is said on the glass as it happens. */
    boot_begin();
    boot_line("firmware %s", FW_VERSION);
    boot_line("%s", TESSERAE_DEVICE_KIND);
    boot_line("glass: %dx%d, lit", UI_W, UI_H);
    lv_timer_handler();
    glass_light(100);

    tn_host_t host = {.action = on_action, .local_time = local_time, .brightness = on_brightness,
                      .image_wanted = on_image_wanted, .restart = on_restart,
#ifdef LIT_GLASS_ROWS
                      .glass_rows = glass_rows,
#endif
#ifdef LIT_JPEG_BANDS
                      .glass_frame = glass_frame,
#endif
#ifdef LIT_GLASS_SLIDE
                      .slide_begin = slide_begin, .slide_step = slide_step, .slide_end = slide_end,
#endif
#ifdef LIT_TEAR_FREE
                      .glass_moved = glass_moved,
#endif
    };
    s_tn = tn_create(display, TN_GLASS_LCD, &host);
    if (!s_tn) stop("no memory for the renderer");
    /* In direct mode the one buffer is the whole page as shown: a picture of
     * the page (the sheet's slide) is a copy of it, not a second drawing. */
    tn_page_kept(s_tn, s_lab.direct);
#ifdef LIT_KEEP_PAGES
    if (s_lab.direct) tn_keep_pages(s_tn, LIT_KEEP_PAGES);
#endif

    /* The scene: the one kept in flash; failing that, with a server, a line
     * that says it is on its way, and without one the built-in demo. */
    uint32_t scene_crc = 0;
    char err[96];
    char *kept = native_store_load(&scene_crc);
    const bool online = native_net_configured();
    int64_t t0 = now_ms();
    if (kept) lighten(kept);
    take_turn(kept);
    boot_fit();
#if CONFIG_SPIRAM
    if (kept) panel_of(kept, s_panel_up, sizeof s_panel_up);
    native_net_scene_kept_by_ui(true);
#endif
    if (kept) native_net_paces(kept);
    bool loaded = kept && tn_load(s_tn, kept, err, sizeof err);
    if (kept && !loaded) ESP_LOGW(TAG, "the kept scene was refused: %s", err);
    free(kept);
    s_scene_stands = loaded;
    if (!loaded) {
        scene_crc = 0;
        if (!tn_load(s_tn, online ? WAITING_SCENE_JSON : NATIVE_SCENE_JSON, err, sizeof err)) stop(err);
    }
    ESP_LOGI(TAG, "scene built in %lld ms (%s); heap free %u, largest block %u", now_ms() - t0,
             loaded ? "kept in flash" : "built in", (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    own_memory_by_task();

    if (loaded) boot_line("scene: kept in flash, built in %lld ms", now_ms() - t0);
    else boot_line(online ? "scene: none kept, asking the server" : "scene: the built-in one");
    boot_line("memory: %u KB free", (unsigned)(esp_get_free_heap_size() / 1024));

    /* The page is drawn whole under the start-up screen, so it is there the
     * moment that goes. */
    t0 = now_ms();
    lv_timer_handler();
    ESP_LOGI(TAG, "first picture drawn in %lld ms", now_ms() - t0);

    QueueHandle_t from_net = xQueueCreate(32, sizeof(native_msg_t));
    if (online && from_net) {
        native_net_notes(true);
        native_net_start(from_net, scene_crc);
    } else {
        ESP_LOGW(TAG, "no server or token: the built-in scene stays");
        boot_line("no server set: showing the page as it is");
        s_boot_done_ms = now_ms() + 1500;   /* long enough to read */
    }

    int64_t said_ms = now_ms() - OWN_MEMORY_SAID_EARLY_MS;
    for (;;) {
        if (from_net) take_messages(from_net);
#ifdef LIT_JPEG_BANDS
        /* While a camera has the glass its frames are wanted as they came. */
        static char as_it_came[40];
        const char *glass = s_tn ? tn_glass_key(s_tn) : NULL;
        if (strcmp(glass ? glass : "", as_it_came) != 0) {
            snprintf(as_it_came, sizeof as_it_came, "%s", glass ? glass : "");
            native_net_jpeg_as_it_came(as_it_came);
        }
        ask_held();
        fit_kept_idle();
#endif
#if CONFIG_SPIRAM
        light_back();
#endif
        boot_tick();
        light_cap_tick();
        restart_tick();
#ifdef LIT_GLASS_SLIDE
        lit_glass_tidy();
#endif
        static int64_t cost_said_ms;
        if (now_ms() - cost_said_ms >= 10000) {
            if (s_cost.pictures >= 5) {
                char by[160] = "";
                int at = 0;
                for (int i = 0; i < 6 && s_cost_keys[i].key[0] && s_cost_keys[1].key[0] && at < (int)sizeof by - 32; i++)
                    at += snprintf(by + at, sizeof by - at, "%s%s %d", i ? ", " : "; by key: ", s_cost_keys[i].key, s_cost_keys[i].n);
                /* "Into the page" is the UI's part alone (a frame handed over,
                 * or decoded onto the glass); the road before it, from the
                 * renderer's ask to the UI, is the network task's. */
                char road[112] = "";
                int fetched = 0, wait = 0, fetch = 0, all = 0;
                if (native_net_road(&fetched, &wait, &fetch, &all))
                    snprintf(road, sizeof road, "; asked to handed over %d ms (%d waiting its turn, %d fetching)", all, wait, fetch);
                ESP_LOGI(TAG, "glass: %d pictures and %d repaints in %lld s; a repaint %lld ms (%lld of it to the panel), worst %lld; a picture into the page in %lld ms%s; %lld ms writing rows, %lld decoding%s",
                         s_cost.pictures, s_cost.repaints, (now_ms() - cost_said_ms) / 1000,
                         s_cost.repaint_ms / (s_cost.repaints ? s_cost.repaints : 1), s_cost.flush_ms / (s_cost.repaints ? s_cost.repaints : 1), s_cost.worst_ms,
                         s_cost.picture_us / s_cost.pictures / 1000, road, s_cost.rows_us / 1000, s_cost.decode_us / 1000, by);
            }
            memset(&s_cost, 0, sizeof s_cost);
            memset(s_cost_keys, 0, sizeof s_cost_keys);
            cost_said_ms = now_ms();
        }
        static int64_t turned_us;
        const int64_t turn_us = esp_timer_get_time();
        gesture_tick(turned_us ? turn_us - turned_us : 0);
#ifdef LIT_GLASS_ROWS
        s_turn++;
#endif
        motion_idle();
        turned_us = turn_us;
        uint32_t wait = lv_timer_handler();
        if (now_ms() - said_ms > 60000) {
            said_ms = now_ms();
            ESP_LOGI(TAG, "heap free %u, least ever %u; the chip's own: %u free, largest block %u",
                     (unsigned)esp_get_free_heap_size(), (unsigned)esp_get_minimum_free_heap_size(),
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
            own_memory_by_task();
        }
        /* A whole tick at least: a wait shorter than one is no wait, and a
         * page with work every round then kept the idle task from running. */
        const TickType_t ticks = pdMS_TO_TICKS(wait > 10 ? 10 : wait);
        /* ...and no longer than until the connection brings something: a
         * camera's frame is put on the glass when it comes, not a tick later. */
        native_msg_t next;
        if (from_net) xQueuePeek(from_net, &next, ticks ? ticks : 1);
        else vTaskDelay(ticks ? ticks : 1);
    }
}

#endif /* BOARD_LIT_GLASS */
