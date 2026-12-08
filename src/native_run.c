/* Native-UI bring-up: see native_run.h.
 *
 * The parts, top to bottom:
 *   tesserae-native   a scene (native_scene.h) drawn by LVGL into 8-bit luma
 *   print()           the part LVGL changed, cut to four greys and turned into
 *                     the panel's frame, then a partial or a whole refresh
 *   epd_driver        the board's own panel driver, unchanged
 *
 * When the panel refreshes
 *   - The first picture, and any change of more than half the glass, is a whole
 *     refresh in four greys.
 *   - A smaller change is a partial refresh of its rectangle. On this panel a
 *     partial refresh is black and white, so a grey inside the rectangle comes
 *     out as the nearer of the two until the next whole refresh.
 *   - A whole refresh flashes the glass, so one follows partials only where it
 *     is owed: when an AREA of grey changed (a gauge's track, not the soft edge
 *     of a letter, which reads the same cut to black and white), once the glass
 *     has been still for SETTLE_MS; or after CLEAN_AFTER partials, to clear
 *     what they leave behind. A clock that changes its minute owes none.
 */
#include "app_config.h"
#ifndef BOARD_LIT_GLASS   /* a lit glass has its own loop: native_run_lit.c */
#include "native_run.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "app_config.h"
#include "buzzer.h"
#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_rom_crc.h"
#include "esp_sleep.h"
#include "epd_driver.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "native_net.h"
#include "native_scene.h"
#include "native_store.h"
#ifdef PANEL_DRIVER_SSD1677_GRAY
#include "panel/drivers/ssd1677_gray.h"
#endif
#ifdef PANEL_DRIVER_IT8951_GRAY
#include "panel/drivers/it8951_gray.h"
#endif
#include "tn.h"
#include "rest_config.h"
#include "touch_gt911.h"
#include "touch_wakestub.h"
#include "sy6974.h"

/* The frame the panel takes: two bits a pixel (the reTerminal Sticky) or four
 * (the reTerminal E1003). Either way the UI prints the renderer's four inks. */
#if !defined(BOARD_HAS_TOUCH)
#error "NATIVE_UI needs a board with touch"
#elif EPD_BUF_BYTES == (EPD_WIDTH * EPD_HEIGHT) / 4
#define FRAME_BITS 2
#elif EPD_BUF_BYTES == (EPD_WIDTH * EPD_HEIGHT) / 2
#define FRAME_BITS 4
#else
#error "NATIVE_UI needs a grey frame of 2 or 4 bits a pixel"
#endif

#ifndef NATIVE_UI_ROTATE
#define NATIVE_UI_ROTATE 90
#endif
/* Which way the page lies is the scene's to say ("orientation": "portrait"
 * stands it up). NATIVE_UI_ROTATE is the turn of a page lying down; one that
 * stands is the panel's own frame, unturned. */
#if EPD_WIDTH > EPD_HEIGHT
/* A panel whose own frame lies down: a page that stands is the one turned. */
#define TURN_LYING 0
#define TURN_STANDING 90
static int s_ui_w = EPD_WIDTH, s_ui_h = EPD_HEIGHT;
#else
#define TURN_LYING (NATIVE_UI_ROTATE ? NATIVE_UI_ROTATE : 90)
#define TURN_STANDING 0
static int s_ui_w = EPD_HEIGHT, s_ui_h = EPD_WIDTH;
#endif
static int s_turn = TURN_LYING;
#define UI_W s_ui_w
#define UI_H s_ui_h

#define SETTLE_MS 4000      /* greys owed and still for this long: one whole refresh */
#define CLEAN_AFTER 60      /* this many partials in a row: one whole refresh */
#define GREY_RUN 4          /* this many pixels of one grey side by side are an area */
#define GREY_AREA 300       /* this many changed pixels of grey area are owed a refresh */
#define TOUCH_HOLD_MS 40    /* a finger counts as down this long after its last report */
#define TAP_PRINT_HOLD_MS 250 /* nothing is printed for this long after a finger lands: see the loop */
#define DEMO_FIRST_MS 12000 /* the built-in values first move this long after boot, */
#ifndef DEMO_EVERY_MS
#define DEMO_EVERY_MS 60000 /* and then this often, to show an update */
#endif

static const char *TAG = "native";

static uint8_t *s_luma;   /* UI_W x UI_H, what LVGL draws */
static uint8_t *s_frame;  /* EPD_BUF_BYTES, what the panel takes */
/* Quick waveform first, greys after. OFF: tried on an E1003 (2026-12-03) and
 * the driver's own note held, its A2 ghosts too heavily on this glass to use.
 * Pages came out one on top of another and the glass went dark. Every partial
 * now goes out in the grey waveform the driver names as its interactive one,
 * and a page turn is a whole refresh, which is clean. The code stays for a
 * panel whose quick waveform is fit to use. */
#define IT8951_QUICK_FIRST 0
#ifdef PANEL_DRIVER_IT8951_GRAY
/* The same picture in black and white alone. This controller's quick waveform
 * takes only those two, and its grey one is slow: so a change that has greys
 * in it is first printed from here, at once, and its greys follow when the
 * glass has come to rest. A tap is answered in the quick one's time. */
static uint8_t *s_bw;
#define GREYS_AFTER_MS 700
#endif
#ifdef PANEL_DRIVER_IT8951_GRAY
/* This glass has a waveform that is quick and one that is clean, and no one
 * that is both (seen on an E1003, 2026-12-03: its quick greys leave a box
 * round what they printed, and ghosts). So what a finger is waiting for goes
 * out quickly and is printed again, cleanly, once the glass is at rest; and
 * what no one is waiting for is printed cleanly the once. */
static bool s_tidy_owed;
/* "glass" on the scene, for trying this panel's waveforms without a flash:
 * "quick" (the default: quick greys, then clean), "quick-only" (quick greys
 * and nothing after), "quickest" (A2, then clean), "quickest-only" (A2, and
 * clean only where greys were cut), "clean" (the clean waveform always). */
enum { GLASS_QUICK = 0, GLASS_QUICK_ONLY, GLASS_QUICKEST, GLASS_QUICKEST_ONLY, GLASS_CLEAN };
static int s_glass = GLASS_QUICK;
static int s_owed_x1, s_owed_y1, s_owed_x2, s_owed_y2;   /* in the frame: what is owed the clean waveform */
#define TIDY_AFTER_MS 900     /* at rest this long, and no finger: the clean print */
#define WAITED_FOR_MS 2500    /* a change this soon after a finger is one someone is waiting for */
#endif
static tn_t *s_tn;
/* The inks the glass prints with: four greys, or black and white alone on a
 * unit whose partial refresh cannot keep a grey (the SSD2677). */
static int s_inks = 4;

/* What LVGL changed since the last print, in its own coordinates. */
static bool s_dirty, s_round_done;
static int s_x1, s_y1, s_x2, s_y2;

static bool s_first = true;
static int s_partials;         /* since the last whole refresh */
static long s_grey_changed;    /* pixels of grey area the last ink_rect changed */
static bool s_rect_grey;       /* the last ink_rect had a grey in it, before or now */
static bool s_greys_owed;      /* a partial cut an area of grey to black and white */
static bool s_clean_owed;      /* a page was turned without a whole refresh: one is owed at rest */
#define CLEAN_AT_REST_MS 20000
static int64_t s_last_print_ms;
/* The finger: when it was last reported down, and when this touch began. */
static int64_t s_last_down_ms = -1000, s_down_since_ms = -1000;

/* ---- what is kept over a deep sleep (RTC memory) ---------------------------
 * The glass keeps its picture and the chip forgets everything. So the values,
 * the page and a checksum of the frame on the glass are put away here; a wake
 * rebuilds the screen from them and, if the frame comes out the same, takes
 * the glass as painted. A cold start finds the magic gone and starts afresh. */
#define KEPT_MAGIC 0x4E415456u /* "NATV" */
static RTC_DATA_ATTR uint32_t s_kept_magic;
static RTC_DATA_ATTR uint32_t s_kept_frame_crc;
static RTC_DATA_ATTR int32_t s_kept_page;
static RTC_DATA_ATTR int32_t s_kept_clock_offset_s;
static RTC_DATA_ATTR int64_t s_kept_local_time;   /* what the clock on the glass was drawn from */
static RTC_DATA_ATTR uint16_t s_kept_values_len;
static RTC_DATA_ATTR char s_kept_values[2400];

static bool s_woke;             /* this start is a wake from our own sleep */
static bool s_time_held;        /* the clock stands at the time of the sleep, until the glass is taken up */
static uint32_t s_scene_crc;    /* of the scene on the glass */
static int64_t s_touched_ms;    /* the last finger, key or wake by one */
static bool s_user;             /* someone has touched it since the start */
static int64_t s_tap_until_ms;  /* a wake's tap, held down until then */
static int s_tap_x, s_tap_y;

#define LINGER_DEFAULT_S 20     /* awake this long after a touch when the server names no time */
#define SETTLE_WAIT_MS 25000    /* a wake with no server waits this long before sleeping anyway */

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }
static uint32_t tick(void) { return (uint32_t)now_ms(); }

/* A pixel of the UI to its place in the panel's frame. */
static inline void to_frame(int x, int y, int *fx, int *fy)
{
    if (s_turn == 0) { *fx = x; *fy = y; }
    else if (s_turn == 90) { *fx = EPD_WIDTH - 1 - y; *fy = x; }
    else { *fx = y; *fy = EPD_HEIGHT - 1 - x; }
}

/* And a touch, which the driver reports in the frame, to the UI. */
static inline void to_ui(int fx, int fy, int *x, int *y)
{
    if (s_turn == 0) { *x = fx; *y = fy; }
    else if (s_turn == 90) { *x = fy; *y = EPD_WIDTH - 1 - fx; }
    else { *x = EPD_HEIGHT - 1 - fy; *y = fx; }
}

static lv_display_t *s_display;

/* True when a scene asks to stand upright. Read off the text, before the
 * renderer has it: the glass must be the right way round to build on. */
static bool scene_upright(const char *json)
{
    const char *at = json ? strstr(json, "\"orientation\"") : NULL;
    if (!at) return false;
    at += strlen("\"orientation\"");
    while (*at == ' ' || *at == ':' || *at == '\n' || *at == '\t') at++;
    return strncmp(at, "\"portrait\"", 10) == 0;
}

#ifdef PANEL_DRIVER_IT8951_GRAY
/* Read off the text like the orientation, before the renderer has it. */
static void glass_for(const char *json)
{
    static const char *NAMES[] = {"\"quick\"", "\"quick-only\"", "\"quickest\"", "\"quickest-only\"", "\"clean\""};
    const char *at = json ? strstr(json, "\"glass\"") : NULL;
    int glass = GLASS_QUICK;
    if (at) {
        at += strlen("\"glass\"");
        while (*at == ' ' || *at == ':' || *at == '\n' || *at == '\t') at++;
        for (int i = 0; i < 5; i++) if (strncmp(at, NAMES[i], strlen(NAMES[i])) == 0) glass = i;
    }
    if (glass != s_glass) ESP_LOGI(TAG, "glass: %s", NAMES[glass]);
    s_glass = glass;
}
#else
static void glass_for(const char *json) { (void)json; }
#endif

/* Turn the glass for a scene. True when that changed anything. */
static bool turn_for(const char *json)
{
    glass_for(json);
    const int turn = scene_upright(json) ? TURN_STANDING : TURN_LYING;
    if (turn == s_turn && s_ui_w) return false;
    s_turn = turn;
    s_ui_w = turn == 0 ? EPD_WIDTH : EPD_HEIGHT;
    s_ui_h = turn == 0 ? EPD_HEIGHT : EPD_WIDTH;
    if (s_display) {
        memset(s_luma, 0xFF, (size_t)UI_W * UI_H);
        lv_display_set_resolution(s_display, UI_W, UI_H);
        lv_display_set_buffers(s_display, s_luma, NULL, (uint32_t)UI_W * UI_H, LV_DISPLAY_RENDER_MODE_DIRECT);
    }
    ESP_LOGI(TAG, "the page %s: %dx%d", turn == TURN_STANDING ? "stands" : "lies down", UI_W, UI_H);
    return true;
}

/* Pictures the renderer has asked the server for and not yet had. A page is
 * not printed for the first time while one is on its way: after a sleep the
 * glass still shows it, and the page without it would not be taken as the same. */
static int s_pictures_out;
#define PICTURES_WAIT_MS 9000

static void on_image_wanted(const char *key, int32_t w, int32_t h, void *ctx)
{
    (void)ctx;
#if FRAME_BITS == 4
    const int greys = 16;   /* the panel prints sixteen: a picture is asked for in all of them */
#else
    const int greys = s_inks;
#endif
    if (native_net_image(key, (int)w, (int)h, greys)) s_pictures_out++;
}

static void flush(lv_display_t *display, const lv_area_t *area, uint8_t *px)
{
    (void)px;
    if (!s_dirty) {
        s_x1 = area->x1; s_y1 = area->y1; s_x2 = area->x2; s_y2 = area->y2;
        s_dirty = true;
    } else {
        if (area->x1 < s_x1) s_x1 = area->x1;
        if (area->y1 < s_y1) s_y1 = area->y1;
        if (area->x2 > s_x2) s_x2 = area->x2;
        if (area->y2 > s_y2) s_y2 = area->y2;
    }
    if (lv_display_flush_is_last(display)) s_round_done = true;
    lv_display_flush_ready(display);
}

#ifdef PANEL_DRIVER_IT8951_GRAY
static inline void include_changed_span(lv_area_t *bounds, int left, int right, int y)
{
    if (left < bounds->x1) bounds->x1 = left;
    if (right > bounds->x2) bounds->x2 = right;
    if (y < bounds->y1) bounds->y1 = y;
    if (y > bounds->y2) bounds->y2 = y;
}
#endif

/* Update the packed panel frame from LVGL's redraw. On the IT8951, return only
 * the bounds of pixels whose sixteen-level ink actually changed. */
static lv_area_t ink_rect(int x1, int y1, int x2, int y2)
{
    long grey = 0;
    bool any_grey = false;
#ifdef PANEL_DRIVER_IT8951_GRAY
    lv_area_t changed = {.x1 = UI_W, .y1 = UI_H, .x2 = -1, .y2 = -1};
#else
    const lv_area_t changed = {.x1 = x1, .y1 = y1, .x2 = x2, .y2 = y2};
#endif
#if FRAME_BITS == 4 && defined(PANEL_DRIVER_IT8951_GRAY)
    if (s_turn == 0) {
        /* The page lies as the frame does: whole bytes, two pixels at a time,
         * with none of the turning. A page turn is the whole glass, and this
         * is most of what it waits for. */
        static const uint8_t BAYER[4][4] = {{0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}};
        /* The grey a luma comes out as under each of the pattern's sixteen
         * thresholds, worked out once: a page is 2.6 million of these. */
        static uint8_t level[16][256];
        static bool made;
        if (!made) {
            for (int t = 0; t < 16; t++)
                for (int l = 0; l < 256; l++) {
                    const int v = l * 15;
                    level[t][l] = (uint8_t)(v / 255 + ((v % 255) * 16 > (t * 2 + 1) * 255 / 2));
                }
            made = true;
        }
        x1 &= ~3;
        x2 |= 3;
        for (int y = y1; y <= y2; y++) {
            const uint8_t *row = s_luma + (size_t)y * UI_W;
            uint8_t *fb = s_frame + (size_t)y * (EPD_WIDTH / 2) + x1 / 2;
            uint8_t *bw = s_bw + (size_t)y * (EPD_WIDTH / 2) + x1 / 2;
            const uint8_t *th = BAYER[y & 3];
            const uint8_t *l0 = level[th[0]], *l1 = level[th[1]], *l2 = level[th[2]], *l3 = level[th[3]];
            for (int x = x1; x <= x2; x += 2, fb++) {
                /* x1 is a multiple of four, so a pair is columns 0 and 1 of the pattern, or 2 and 3 */
                const uint8_t now = (x & 2) ? (uint8_t)(l2[row[x]] << 4 | l3[row[x + 1]]) : (uint8_t)(l0[row[x]] << 4 | l1[row[x + 1]]);
                const uint8_t was = *fb;
                const uint8_t diff = was ^ now;
                if (diff) {
                    const int left = x + ((diff & 0xF0) == 0);
                    const int right = x + ((diff & 0x0F) != 0);
                    include_changed_span(&changed, left, right, y);
                }
                *fb = now;
                *bw = (uint8_t)((row[x] >= 128 ? 0xF0 : 0) | (row[x + 1] >= 128 ? 0x0F : 0));
                /* A grey, before or now: a nibble that is neither 0 nor 15. */
                any_grey |= (now != 0x00 && now != 0xFF && now != 0x0F && now != 0xF0) || (was != 0x00 && was != 0xFF && was != 0x0F && was != 0xF0);
                bw++;
            }
        }
        s_grey_changed = 0;
        s_rect_grey = any_grey;
        return changed;
    }
#endif
    for (int y = y1; y <= y2; y++) {
        const uint8_t *row = s_luma + (size_t)y * UI_W;
        /* How many pixels in a row had this grey, before and now: a run is an
         * area, and its changed pixels are counted once it is long enough. */
        int run_new = 0, run_old = 0, changed_new = 0, changed_old = 0;
        uint8_t last_new = 0xff, last_old = 0xff;
        for (int x = x1; x <= x2; x++) {
            int fx, fy;
            to_frame(x, y, &fx, &fy);
#if FRAME_BITS == 2
            const uint8_t now = s_inks == 4 ? tn_ink_level(row[x], 4) : (uint8_t)(row[x] >= 128 ? 3 : 0);
            uint8_t *byte = s_frame + (size_t)fy * (EPD_WIDTH / 4) + fx / 4;
            int shift = 6 - 2 * (fx & 3);
            const uint8_t was = (uint8_t)((*byte >> shift) & 3);
            *byte = (uint8_t)((*byte & ~(3 << shift)) | (now << shift));
#else
            /* All sixteen of the panel's greys, dithered between: a soft
             * shadow stays soft. For the count of grey areas below, a pixel
             * is the nearest of the four inks. */
            uint8_t *byte = s_frame + (size_t)fy * (EPD_WIDTH / 2) + fx / 2;
            int shift = (fx & 1) ? 0 : 4;
            const uint8_t was16 = (uint8_t)((*byte >> shift) & 15), now16 = tn_ink_dither(row[x], 16, x, y);
            *byte = (uint8_t)((*byte & ~(15 << shift)) | (now16 << shift));
#ifdef PANEL_DRIVER_IT8951_GRAY
            if (was16 != now16) include_changed_span(&changed, x, x, y);
            uint8_t *bw = s_bw + (size_t)fy * (EPD_WIDTH / 2) + fx / 2;
            *bw = (uint8_t)((*bw & ~(15 << shift)) | ((row[x] >= 128 ? 15 : 0) << shift));
#endif
            const uint8_t was = (uint8_t)(was16 / 5), now = (uint8_t)(now16 / 5);
            any_grey |= (now16 != 0 && now16 != 15) || (was16 != 0 && was16 != 15);
#endif
#if FRAME_BITS == 2
            any_grey |= now == 1 || now == 2 || was == 1 || was == 2;
#endif

            const bool differs = was != now;
            if (now == last_new) { run_new++; changed_new += differs; } else { run_new = 1; changed_new = differs; last_new = now; }
            if (was == last_old) { run_old++; changed_old += differs; } else { run_old = 1; changed_old = differs; last_old = was; }
            if ((now == 1 || now == 2) && run_new >= GREY_RUN) { grey += changed_new; changed_new = 0; }
            if ((was == 1 || was == 2) && run_old >= GREY_RUN) { grey += changed_old; changed_old = 0; }
        }
    }
    s_grey_changed = grey;
    s_rect_grey = any_grey;
    return changed;
}

static void print_whole(const char *why)
{
    int64_t t0 = now_ms();
    epd_display(s_frame);
    s_partials = 0;
    s_greys_owed = false;
    s_clean_owed = false;
#ifdef PANEL_DRIVER_IT8951_GRAY
    s_tidy_owed = false;
#endif
    ESP_LOGI(TAG, "whole refresh (%s) in %lld ms", why, now_ms() - t0);
}

static void print(void)
{
    int x1 = s_x1, y1 = s_y1, x2 = s_x2, y2 = s_y2;
    s_dirty = s_round_done = false;
    int64_t t0 = now_ms();
    const lv_area_t changed = ink_rect(x1, y1, x2, y2);
    int64_t inked = now_ms() - t0;

    if (s_first && s_woke && esp_rom_crc32_le(0, s_frame, EPD_BUF_BYTES) == s_kept_frame_crc) {
        /* The glass shows exactly this, from before the sleep. */
#ifdef PANEL_DRIVER_SSD1677_GRAY
        ssd1677_gray_adopt(s_frame);
#endif
        s_first = false;
        s_time_held = false;
        ESP_LOGI(TAG, "the glass already shows this page: nothing printed");
        s_last_print_ms = now_ms();
        return;
    }
    s_time_held = false;

    long area = (long)(x2 - x1 + 1) * (y2 - y1 + 1);
    bool large = area * 2 > (long)UI_W * UI_H;
#ifdef PANEL_DRIVER_IT8951_GRAY
    /* A whole refresh is five seconds on this glass (measured), which is no
     * way to turn a page. A turn goes out in the grey waveform like any other
     * change, in a second and a half, and the glass is owed a whole refresh
     * for when it has been left alone a while. */
    large = false;   /* a page turn is printed like any other change: see s_tidy_owed */
#endif
    if (s_first || large || !epd_supports_partial() || !epd_partial_is_rect_safe(EPD_RF_DU)) {
        print_whole(s_first ? "first picture" : large ? "most of the glass changed" : "no partial now");
        s_first = false;
    } else {
        if (changed.x1 > changed.x2) return;
        /* The rectangle in the frame: the two corners, turned. */
        int ax, ay, bx, by;
        to_frame(changed.x1, changed.y1, &ax, &ay);
        to_frame(changed.x2, changed.y2, &bx, &by);
        int fx = ax < bx ? ax : bx, fy = ay < by ? ay : by;
        int fw = (ax < bx ? bx - ax : ax - bx) + 1, fh = (ay < by ? by - ay : ay - by) + 1;
        t0 = now_ms();
#ifdef PANEL_DRIVER_IT8951_GRAY
        s_grey_changed = 0;
        {
            /* How a change is printed is the scene's to say ("glass", see
             * glass_for): what a finger waits for goes out by a quick
             * waveform and may be printed again cleanly at rest; the rest
             * goes out cleanly the once. */
            const bool waited = now_ms() - s_last_down_ms < WAITED_FOR_MS;
            bool tidy = false;
            if (!waited || s_glass == GLASS_CLEAN) {
                epd_display_partial_mode(s_frame, fx, fy, fw, fh, EPD_RF_GC16);
            } else if (s_glass == GLASS_QUICKEST || s_glass == GLASS_QUICKEST_ONLY) {
                epd_display_partial_mode(s_rect_grey ? s_bw : s_frame, fx, fy, fw, fh, EPD_RF_A2);
                tidy = s_glass == GLASS_QUICKEST || s_rect_grey;   /* greys cut to black and white are always owed */
            } else {
                epd_display_partial_mode(s_frame, fx, fy, fw, fh, EPD_RF_GRAY);
                tidy = s_glass == GLASS_QUICK;
            }
            if (tidy) {
                if (!s_tidy_owed) { s_owed_x1 = fx; s_owed_y1 = fy; s_owed_x2 = fx + fw - 1; s_owed_y2 = fy + fh - 1; }
                else {
                    if (fx < s_owed_x1) s_owed_x1 = fx;
                    if (fy < s_owed_y1) s_owed_y1 = fy;
                    if (fx + fw - 1 > s_owed_x2) s_owed_x2 = fx + fw - 1;
                    if (fy + fh - 1 > s_owed_y2) s_owed_y2 = fy + fh - 1;
                }
                s_tidy_owed = true;
            }
        }
#else
        epd_display_partial_mode(s_frame, fx, fy, fw, fh, EPD_RF_DU);
#endif
        s_partials++;
        /* The fast partial makes greys itself; the panel's own cuts them. */
#ifdef PANEL_DRIVER_SSD1677_GRAY
        const bool partial_greys = ssd1677_gray_partial_greys();
#else
        const bool partial_greys = false;
#endif
        if (!partial_greys && s_grey_changed >= GREY_AREA) s_greys_owed = true;
        ESP_LOGI(TAG, "partial %dx%d at %d,%d: ink %lld ms, panel %lld ms, %ld px of grey area changed%s", fw, fh, fx,
                 fy, inked, now_ms() - t0, s_grey_changed, s_greys_owed ? " (greys owed)" : "");
    }
    s_last_print_ms = now_ms();
}


static void pointer(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    static int x, y;
    int fx = 0, fy = 0;
    bool pressed = false;
    /* The driver answers "not pressed" both for a lifted finger and for a poll
     * between two of the controller's reports, so a finger stays down for a
     * moment after its last report. */
    if (now_ms() < s_tap_until_ms) {
        /* The tap that woke the device, which lifted long before LVGL was up. */
        x = s_tap_x; y = s_tap_y;
        s_last_down_ms = now_ms() - TOUCH_HOLD_MS + 1;
    } else if (touch_read_frame(&fx, &fy, &pressed) == ESP_OK && pressed) {
        to_ui(fx, fy, &x, &y);
        if (now_ms() - s_last_down_ms >= TOUCH_HOLD_MS) s_down_since_ms = now_ms();   /* a new touch */
        s_last_down_ms = now_ms();
        s_touched_ms = s_last_down_ms;
        s_user = true;
    }
    data->point.x = x;
    data->point.y = y;
    data->state = now_ms() - s_last_down_ms < TOUCH_HOLD_MS ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

static void on_action(const char *id, const char *value, void *ctx)
{
    (void)ctx;
    ESP_LOGI(TAG, "action %s", id);   /* not its value: that may be a door code */
    buzzer_feedback();
    native_net_action(id, value);
}

/* What stands on the glass until the server's scene arrives. */
static const char WAITING_SCENE_JSON[] =
    "{\"scene\":0,\"pages\":[{\"root\":{\"type\":\"col\",\"children\":["
    "{\"type\":\"card\",\"grow\":1,\"children\":["
    "{\"type\":\"text\",\"style\":\"title\",\"text\":\"Tesserae\"},"
    "{\"type\":\"text\",\"muted\":true,\"text\":\"Connecting to the server\"}]}]}}]}";

/* What the connection brought, taken on the UI task: the renderer is called
 * from here alone. */
static void take_messages(QueueHandle_t queue)
{
    native_msg_t msg;
    while (xQueueReceive(queue, &msg, 0) == pdTRUE) {
        if (msg.kind == NATIVE_MSG_CLOCK) {
            if (msg.n != s_kept_clock_offset_s) ESP_LOGI(TAG, "local time is UTC%+d min", (int)(msg.n / 60));
            s_kept_clock_offset_s = msg.n;
        } else if (msg.kind == NATIVE_MSG_IMAGE) {
            if (s_pictures_out > 0) s_pictures_out--;
            const int w = msg.n >> 16, h = msg.n & 0xFFFF;
            if (msg.b && !tn_set_image(s_tn, msg.a, w, h, (const uint8_t *)msg.b))
                ESP_LOGW(TAG, "picture %s %dx%d was not taken", msg.a, w, h);
        } else if (msg.kind == NATIVE_MSG_SCENE) {
            char err[96];
            int64_t t0 = now_ms();
            s_pictures_out = 0;   /* the old page's pictures are no longer waited for */
            turn_for(msg.a);
            if (tn_load(s_tn, msg.a, err, sizeof err)) {
                s_scene_crc = native_store_crc(msg.a, strlen(msg.a));
                ESP_LOGI(TAG, "scene from the server built in %lld ms", now_ms() - t0);
            } else {
                ESP_LOGW(TAG, "scene from the server refused: %s", err);
            }
        } else if (msg.kind == NATIVE_MSG_VALUE) {
            if (!tn_set(s_tn, msg.a, msg.b)) ESP_LOGW(TAG, "value %s is not JSON", msg.a);
        }
        free(msg.a);
        free(msg.b);
    }
}

#if defined(BOARD_BTN_LEFT_PIN) && defined(BOARD_BTN_RIGHT_PIN)
/* The two page keys, low while pressed. What a press does is the scene's to
 * say ("keys"); one it does not name turns the page. */
static void keys_init(void)
{
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << BOARD_BTN_LEFT_PIN) | (1ULL << BOARD_BTN_RIGHT_PIN),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&io);
}

static void keys_poll(void)
{
    static bool was_left, was_right;
    bool left = gpio_get_level(BOARD_BTN_LEFT_PIN) == 0, right = gpio_get_level(BOARD_BTN_RIGHT_PIN) == 0;
    if (left && !was_left) tn_key(s_tn, "left");
    if (right && !was_right) tn_key(s_tn, "right");
    if (left || right) { s_touched_ms = now_ms(); s_user = true; }
    was_left = left;
    was_right = right;
}
#else
static void keys_init(void) {}
static void keys_poll(void) {}
#endif

#ifdef BOARD_BTN_REFRESH_PIN
#ifndef BOARD_BUTTON_PRESSED_LEVEL
#define BOARD_BUTTON_PRESSED_LEVEL 0
#endif
/* The Refresh key. Held: Bluetooth maintenance, as on a device that shows
 * frames (and, held on through the restart, the factory reset). Without this
 * a device kept awake had no way there but its reset button. Let go before
 * that: whatever the scene gives the key ("keys": "refresh"). */
static void refresh_key_init(void)
{
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << BOARD_BTN_REFRESH_PIN,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = BOARD_BUTTON_PRESSED_LEVEL ? GPIO_PULLUP_DISABLE : GPIO_PULLUP_ENABLE,
        .pull_down_en = BOARD_BUTTON_PRESSED_LEVEL ? GPIO_PULLDOWN_ENABLE : GPIO_PULLDOWN_DISABLE,
    };
    gpio_config(&io);
}

static void refresh_key_poll(void)
{
    static int64_t down_ms;
    if (gpio_get_level(BOARD_BTN_REFRESH_PIN) != BOARD_BUTTON_PRESSED_LEVEL) {
        /* Shorter than 30 ms is a contact settling, not a press. */
        if (down_ms && now_ms() - down_ms >= 30) tn_key(s_tn, "refresh");
        down_ms = 0;
        return;
    }
    if (!down_ms) down_ms = now_ms();
    s_touched_ms = now_ms();   /* a hand is on the device: no sleep under it */
    s_user = true;
    if (now_ms() - down_ms >= BLE_MAINTENANCE_HOLD_S * 1000) native_enter_maintenance();
}
#else
static void refresh_key_init(void) {}
static void refresh_key_poll(void) {}
#endif

#ifdef NATIVE_UI_DEMO
/* Opt-in (-DNATIVE_UI_DEMO). Without a server the values move by themselves now and then, so a bound
 * value's update and its partial refresh can be seen: the temperature, and a
 * moment later the humidity, so two partial refreshes follow one another. */
static void demo_values(void)
{
    static int64_t next = DEMO_FIRST_MS;
    static int step;
    static bool second;
    if (now_ms() < next) return;
    static const char *TEMPS[] = {"21.6", "21.9", "22.3", "21.8", "21.4"};
    static const char *HUMID[] = {"47", "49", "52", "48", "46"};
    if (!second) {
        step = (step + 1) % 5;
        tn_set(s_tn, "living_temp", TEMPS[step]);
        next = now_ms() + 1500;
    } else {
        tn_set(s_tn, "humidity", HUMID[step]);
        next = now_ms() + DEMO_EVERY_MS;
    }
    second = !second;
}
#endif

/* The time of day for the clock: the system clock, which every answer from
 * the server sets, moved by the offset its heartbeat gives. Before the first
 * answer of a cold start there is no time to show. */
static bool local_time(struct tm *out, void *ctx)
{
    (void)ctx;
    time_t t = time(NULL);
    if (s_time_held && s_kept_local_time) {
        /* A wake first draws the page as the glass has it, clock and all, so
         * that it can be taken as painted; the clock then moves on by itself
         * and only its own part is printed. */
        t = (time_t)s_kept_local_time;
        return gmtime_r(&t, out) != NULL;
    }
    if (t < 1600000000) return false;
    t += s_kept_clock_offset_s;
    return gmtime_r(&t, out) != NULL;
}

/* The tap that woke the device, in the UI's coordinates. The wake stub may have
 * caught the point a millisecond after the wake; a finger still down is read
 * live. False for a wake that was not a tap, or a tap too short to place. */
static bool wake_tap(int *x, int *y)
{
    const bool by_touch = touch_woke_by_gesture() ||
                          (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_EXT1 &&
                           (esp_sleep_get_ext1_wakeup_status() & TOUCH_INT_WAKE_MASK));
    if (!by_touch) return false;
    int rx = 0, ry = 0, fx = 0, fy = 0;
    const bool stub = touch_wakestub_take(&rx, &ry);
    touch_stroke_t st = {.valid = false};
    touch_capture_stroke(&st, TOUCH_FIRST_POINT_MS, 300);
    if (st.valid) { fx = st.x0; fy = st.y0; }
    else if (stub) touch_translate_raw(rx, ry, &fx, &fy);
    else return true;   /* a touch woke it, but where is not known: awake, no tap */
    to_ui(fx, fy, x, y);
    s_tap_x = *x; s_tap_y = *y;
    return true;
}

/* Put away what the next wake needs, and sleep. */
static void go_to_sleep(const char *why)
{
    char *values = tn_values_json(s_tn);
    const size_t len = values ? strlen(values) : 0;
    s_kept_values_len = 0;
    if (len > 0 && len < sizeof s_kept_values) {
        memcpy(s_kept_values, values, len + 1);
        s_kept_values_len = (uint16_t)len;
    } else if (len) {
        ESP_LOGW(TAG, "%u bytes of values are too many to keep: the wake will ask the server first", (unsigned)len);
    }
    free(values);
    s_kept_page = tn_page(s_tn);
    const time_t t = time(NULL);
    s_kept_local_time = t < 1600000000 ? 0 : (int64_t)t + s_kept_clock_offset_s;
    s_kept_frame_crc = esp_rom_crc32_le(0, s_frame, EPD_BUF_BYTES);
    s_kept_magic = s_first ? 0 : KEPT_MAGIC;   /* nothing on the glass yet: nothing to pick up from */
    ESP_LOGI(TAG, "sleeping (%s)", why);
    native_deep_sleep();
}

/* True while something is on the USB port, on a board whose charger says so.
 * A panel on its charger has no reason to sleep, and one that does is slow to
 * a finger: a deep sleep's wake is a whole start, seconds of it on a large
 * panel. Asked of the charger every few seconds, on the UI task with the touch
 * controller whose bus it shares. */
static bool on_external_power(void)
{
    static int64_t asked_ms = -100000;
    static bool powered;
    if (now_ms() - asked_ms > 5000) {
        sy6974_status_t st;
        const bool was = powered;
        powered = sy6974_read(&st) && st.vbus_present;
        if (powered != was) {
            native_net_set_external_power(powered);
            ESP_LOGI(TAG, "%s", powered ? "on external power: staying awake" : "on battery power");
        }
        asked_ms = now_ms();
    }
    return powered;
}

void native_run(int woke_key)
{
    s_woke = s_kept_magic == KEPT_MAGIC && esp_sleep_get_wakeup_cause() != ESP_SLEEP_WAKEUP_UNDEFINED;
    if (!s_woke) { s_kept_magic = 0; s_kept_values_len = 0; }
    s_time_held = s_woke;
    /* The scene kept in flash says which way the page lies. */
    char *kept = native_store_load(&s_scene_crc);
    turn_for(kept);
    ESP_LOGW(TAG, "NATIVE_UI: %dx%d, turned %d, %s", UI_W, UI_H, s_turn, s_woke ? "a wake" : "a cold start");
    s_luma = heap_caps_malloc((size_t)UI_W * UI_H, TESSERAE_FB_CAPS);
    s_frame = heap_caps_malloc(EPD_BUF_BYTES, TESSERAE_FB_CAPS);
    if (!s_luma || !s_frame) {
        ESP_LOGE(TAG, "no memory for the picture");
        while (1) vTaskDelay(pdMS_TO_TICKS(1000));
    }
    memset(s_luma, 0xFF, (size_t)UI_W * UI_H);
    memset(s_frame, 0xFF, EPD_BUF_BYTES);
#ifdef PANEL_DRIVER_IT8951_GRAY
    s_bw = heap_caps_malloc(EPD_BUF_BYTES, TESSERAE_FB_CAPS);
    if (!s_bw) {
        ESP_LOGE(TAG, "no memory for the picture");
        while (1) vTaskDelay(pdMS_TO_TICKS(1000));
    }
    memset(s_bw, 0xFF, EPD_BUF_BYTES);
#endif

    /* From here on the panel is the UI's: its short partials and its bus rate
     * on the Sticky, its waveform temperature and data clock on the E1003. */
#ifdef PANEL_DRIVER_SSD1677_GRAY
    ssd1677_gray_ui_mode(true);
#endif
#ifdef PANEL_DRIVER_IT8951_GRAY
    it8951_gray_ui_mode(true);
#endif
    ESP_ERROR_CHECK(epd_port_init());
    epd_init();
    bool touch = touch_init() == ESP_OK;
    if (!touch) ESP_LOGW(TAG, "no touch controller: the scene shows, taps do nothing");
    int tap_x = 0, tap_y = 0;
    const bool tapped_awake = s_woke && touch && wake_tap(&tap_x, &tap_y);
    keys_init();
    refresh_key_init();

    lv_init();
    lv_tick_set_cb(tick);
    lv_display_t *display = s_display = lv_display_create(UI_W, UI_H);
    lv_display_set_color_format(display, LV_COLOR_FORMAT_L8);
    lv_display_set_buffers(display, s_luma, NULL, (uint32_t)UI_W * UI_H, LV_DISPLAY_RENDER_MODE_DIRECT);
    lv_display_set_flush_cb(display, flush);
    if (touch) {
        lv_indev_t *indev = lv_indev_create();
        lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
        lv_indev_set_read_cb(indev, pointer);
    }

    tn_host_t host = {.action = on_action, .local_time = local_time, .image_wanted = on_image_wanted};
#ifdef PANEL_DRIVER_SSD1677_GRAY
    if (ssd1677_gray_is_ssd2677()) {
        s_inks = 2;
        ESP_LOGW(TAG, "SSD2677: black and white, so its partial refresh can be used");
    }
#endif
    s_tn = tn_create(display, s_inks == 4 ? TN_GLASS_INK4 : TN_GLASS_INK2, &host);
    char err[96];
    int64_t t0 = now_ms();
    /* The scene: the one kept in flash; failing that, with a server, a line
     * that says it is on its way, and without one the built-in demo. The
     * values of before the sleep go in first, so the page comes out as the
     * glass has it. */
    const bool online = native_net_configured();
    if (s_tn && s_woke && s_kept_values_len) tn_set_values_json(s_tn, s_kept_values);
    bool loaded = s_tn && kept && tn_load(s_tn, kept, err, sizeof err);
    if (kept && !loaded) { ESP_LOGW(TAG, "the kept scene was refused: %s", err); s_scene_crc = 0; }
    free(kept);
    if (!loaded) { s_scene_crc = 0; s_woke = false; }
    if (!s_tn || (!loaded && !tn_load(s_tn, online ? WAITING_SCENE_JSON : NATIVE_SCENE_JSON, err, sizeof err))) {
        ESP_LOGE(TAG, "scene: %s", s_tn ? err : "no memory");
        while (1) vTaskDelay(pdMS_TO_TICKS(1000));
    }
    if (s_woke && s_kept_page > 0) tn_show_page(s_tn, s_kept_page, false);
    ESP_LOGI(TAG, "scene built in %lld ms (%s); heap free %u, largest internal block %u", now_ms() - t0,
             loaded ? "kept in flash" : "built in", (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));

    QueueHandle_t from_net = xQueueCreate(32, sizeof(native_msg_t));
    if (online && from_net) native_net_start(from_net, s_scene_crc);
    else ESP_LOGW(TAG, "no server or token: the built-in scene stays");

    const int64_t started_ms = now_ms();
    bool woke_handled = false;
    for (;;) {
        if (from_net) take_messages(from_net);
        int64_t d0 = now_ms();
        uint32_t wait = lv_timer_handler();
        if (s_first && s_pictures_out > 0 && online && now_ms() - started_ms < PICTURES_WAIT_MS) {
            /* The first picture of the page waits for its pictures. */
        } else if (s_dirty && s_round_done && now_ms() - s_last_down_ms < TOUCH_HOLD_MS &&
                   now_ms() - s_down_since_ms < TAP_PRINT_HOLD_MS) {
            /* A finger has just landed. What it changed so far is only the look
             * of a key held down, and printing that would keep the glass busy
             * for the half second in which the tap's result arrives: a tap would
             * print twice. So the print waits for the finger to lift, or for a
             * touch long enough to be a hold or a drag. */
        } else if (s_dirty && s_round_done) {
            ESP_LOGI(TAG, "drawn in %lld ms", now_ms() - d0);
            print();
#if defined(PANEL_DRIVER_IT8951_GRAY) && IT8951_QUICK_FIRST
        } else if (s_greys_owed && now_ms() - s_last_print_ms > GREYS_AFTER_MS && now_ms() - s_last_down_ms > GREYS_AFTER_MS) {
            /* The glass is at rest and no finger is on it: the greys of what
             * was printed quickly, in the waveform that keeps them. */
            int64_t g0 = now_ms();
            epd_display_partial_mode(s_frame, s_owed_x1, s_owed_y1, s_owed_x2 - s_owed_x1 + 1, s_owed_y2 - s_owed_y1 + 1, EPD_RF_GRAY);
            s_greys_owed = false;
            ESP_LOGI(TAG, "greys of %dx%d in %lld ms", s_owed_x2 - s_owed_x1 + 1, s_owed_y2 - s_owed_y1 + 1, now_ms() - g0);
            s_last_print_ms = now_ms();
#else
        } else if (s_greys_owed && now_ms() - s_last_print_ms > SETTLE_MS) {
            print_whole("greys owed, and the glass came to rest");
            s_last_print_ms = now_ms();
#endif
#ifdef PANEL_DRIVER_IT8951_GRAY
        } else if (s_tidy_owed && now_ms() - s_last_print_ms > TIDY_AFTER_MS && now_ms() - s_last_down_ms > TIDY_AFTER_MS) {
            int64_t g0 = now_ms();
            epd_display_partial_mode(s_frame, s_owed_x1, s_owed_y1, s_owed_x2 - s_owed_x1 + 1, s_owed_y2 - s_owed_y1 + 1, EPD_RF_GC16);
            s_tidy_owed = false;
            ESP_LOGI(TAG, "printed again cleanly, %dx%d, in %lld ms", s_owed_x2 - s_owed_x1 + 1, s_owed_y2 - s_owed_y1 + 1, now_ms() - g0);
            s_last_print_ms = now_ms();
#endif
        } else if (s_partials >= CLEAN_AFTER && now_ms() - s_last_print_ms > SETTLE_MS) {
            print_whole("many partials");
            s_last_print_ms = now_ms();
        }
        if (!woke_handled && !s_first) {
            /* What woke the device acts once the page stands: a tap lands where
             * it fell, a page key turns the page. */
            woke_handled = true;
            if (tapped_awake || woke_key) { s_touched_ms = now_ms(); s_user = true; }
            if (tapped_awake && (tap_x || tap_y)) s_tap_until_ms = now_ms() + 90;
            if (woke_key) tn_key(s_tn, woke_key < 0 ? "left" : "right");
        }
        keys_poll();
        refresh_key_poll();
#ifdef NATIVE_UI_DEMO
        demo_values();
#endif

        /* Sleep, unless the server keeps this device awake (config always_on):
         * once the server has been heard in full, or after waiting long enough
         * for one that does not answer; and after a touch, not before the time
         * the server gives a finger to come back (touch_linger_s). */
        const rest_config_t *c = rest_config_get();
        const bool powered = on_external_power();
#ifdef PANEL_DRIVER_IT8951_GRAY
        const bool owed = s_greys_owed || s_tidy_owed;
#else
        const bool owed = s_greys_owed;
#endif
        if (!c->always_on && !s_first && !s_dirty && !owed && now_ms() - s_last_print_ms > 1200 && !powered) {
            const int64_t linger_ms = 1000LL * (c->touch_linger_s > 0 ? c->touch_linger_s : LINGER_DEFAULT_S);
            const bool heard = online ? native_net_settled() : true;
            const bool waited = now_ms() - started_ms > SETTLE_WAIT_MS;
            const bool idle = !s_user || now_ms() - s_touched_ms > linger_ms;
            if (idle && (heard || waited)) go_to_sleep(heard ? "the server has been heard" : "no answer from the server");
        }
        if (wait > 20) wait = 20;
        vTaskDelay(pdMS_TO_TICKS(wait ? wait : 1));
    }
}

#endif /* !BOARD_LIT_GLASS */
