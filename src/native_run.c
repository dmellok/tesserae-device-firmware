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
#include "native_run.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "app_config.h"
#include "buzzer.h"
#include "driver/gpio.h"
#include "epd_driver.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "native_net.h"
#include "native_scene.h"
#include "panel/drivers/ssd1677_gray.h"
#include "tn.h"
#include "touch_gt911.h"

#if !defined(BOARD_HAS_TOUCH) || EPD_BUF_BYTES != (EPD_WIDTH * EPD_HEIGHT) / 4
#error "NATIVE_UI needs a board with touch and a 2bpp grey frame (the reTerminal Sticky)"
#endif

#ifndef NATIVE_UI_ROTATE
#define NATIVE_UI_ROTATE 90
#endif
#if NATIVE_UI_ROTATE == 0
#define UI_W EPD_WIDTH
#define UI_H EPD_HEIGHT
#else
#define UI_W EPD_HEIGHT
#define UI_H EPD_WIDTH
#endif

#define SETTLE_MS 4000      /* greys owed and still for this long: one whole refresh */
#define CLEAN_AFTER 60      /* this many partials in a row: one whole refresh */
#define GREY_RUN 4          /* this many pixels of one grey side by side are an area */
#define GREY_AREA 300       /* this many changed pixels of grey area are owed a refresh */
#define TOUCH_HOLD_MS 70    /* a finger counts as down this long after its last report */
#define DEMO_FIRST_MS 12000 /* the built-in values first move this long after boot, */
#ifndef DEMO_EVERY_MS
#define DEMO_EVERY_MS 60000 /* and then this often, to show an update */
#endif

static const char *TAG = "native";

static uint8_t *s_luma;   /* UI_W x UI_H, what LVGL draws */
static uint8_t *s_frame;  /* EPD_BUF_BYTES, what the panel takes */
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
static bool s_greys_owed;      /* a partial cut an area of grey to black and white */
static int64_t s_last_print_ms;

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }
static uint32_t tick(void) { return (uint32_t)now_ms(); }

/* A pixel of the UI to its place in the panel's frame. */
static inline void to_frame(int x, int y, int *fx, int *fy)
{
#if NATIVE_UI_ROTATE == 0
    *fx = x; *fy = y;
#elif NATIVE_UI_ROTATE == 90
    *fx = EPD_WIDTH - 1 - y; *fy = x;
#else
    *fx = y; *fy = EPD_HEIGHT - 1 - x;
#endif
}

/* And a touch, which the driver reports in the frame, to the UI. */
static inline void to_ui(int fx, int fy, int *x, int *y)
{
#if NATIVE_UI_ROTATE == 0
    *x = fx; *y = fy;
#elif NATIVE_UI_ROTATE == 90
    *x = fy; *y = EPD_WIDTH - 1 - fx;
#else
    *x = EPD_HEIGHT - 1 - fy; *y = fx;
#endif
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

/* The changed rectangle, as inks, into the panel's frame: 2 bits a pixel, four
 * pixels a byte with the first highest, 0 black to 3 white. */
static void ink_rect(int x1, int y1, int x2, int y2)
{
    long grey = 0;
    for (int y = y1; y <= y2; y++) {
        const uint8_t *row = s_luma + (size_t)y * UI_W;
        /* How many pixels in a row had this grey, before and now: a run is an
         * area, and its changed pixels are counted once it is long enough. */
        int run_new = 0, run_old = 0, changed_new = 0, changed_old = 0;
        uint8_t last_new = 0xff, last_old = 0xff;
        for (int x = x1; x <= x2; x++) {
            int fx, fy;
            to_frame(x, y, &fx, &fy);
            uint8_t *byte = s_frame + (size_t)fy * (EPD_WIDTH / 4) + fx / 4;
            int shift = 6 - 2 * (fx & 3);
            const uint8_t was = (uint8_t)((*byte >> shift) & 3), now = s_inks == 4 ? tn_ink_level(row[x], 4) : (uint8_t)(row[x] >= 128 ? 3 : 0);
            *byte = (uint8_t)((*byte & ~(3 << shift)) | (now << shift));

            const bool differs = was != now;
            if (now == last_new) { run_new++; changed_new += differs; } else { run_new = 1; changed_new = differs; last_new = now; }
            if (was == last_old) { run_old++; changed_old += differs; } else { run_old = 1; changed_old = differs; last_old = was; }
            if ((now == 1 || now == 2) && run_new >= GREY_RUN) { grey += changed_new; changed_new = 0; }
            if ((was == 1 || was == 2) && run_old >= GREY_RUN) { grey += changed_old; changed_old = 0; }
        }
    }
    s_grey_changed = grey;
}

static void print_whole(const char *why)
{
    int64_t t0 = now_ms();
    epd_display(s_frame);
    s_partials = 0;
    s_greys_owed = false;
    ESP_LOGI(TAG, "whole refresh (%s) in %lld ms", why, now_ms() - t0);
}

static void print(void)
{
    int x1 = s_x1, y1 = s_y1, x2 = s_x2, y2 = s_y2;
    s_dirty = s_round_done = false;
    int64_t t0 = now_ms();
    ink_rect(x1, y1, x2, y2);
    int64_t inked = now_ms() - t0;

    long area = (long)(x2 - x1 + 1) * (y2 - y1 + 1);
    bool large = area * 2 > (long)UI_W * UI_H;
    if (s_first || large || !epd_supports_partial() || !epd_partial_is_rect_safe(EPD_RF_DU)) {
        print_whole(s_first ? "first picture" : large ? "most of the glass changed" : "no partial now");
        s_first = false;
    } else {
        /* The rectangle in the frame: the two corners, turned. */
        int ax, ay, bx, by;
        to_frame(x1, y1, &ax, &ay);
        to_frame(x2, y2, &bx, &by);
        int fx = ax < bx ? ax : bx, fy = ay < by ? ay : by;
        int fw = (ax < bx ? bx - ax : ax - bx) + 1, fh = (ay < by ? by - ay : ay - by) + 1;
        t0 = now_ms();
        epd_display_partial_mode(s_frame, fx, fy, fw, fh, EPD_RF_DU);
        s_partials++;
#if !(defined(SSD1677_FAST_PARTIAL) && SSD1677_FAST_PARTIAL)
        /* The fast partial makes greys itself; the panel's own cuts them. */
        if (s_grey_changed >= GREY_AREA) s_greys_owed = true;
#endif
        ESP_LOGI(TAG, "partial %dx%d at %d,%d: ink %lld ms, panel %lld ms, %ld px of grey area changed%s", fw, fh, fx,
                 fy, inked, now_ms() - t0, s_grey_changed, s_greys_owed ? " (whole refresh owed)" : "");
    }
    s_last_print_ms = now_ms();
}

static void pointer(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    static int x, y;
    static int64_t last_down_ms = -1000;
    int fx = 0, fy = 0;
    bool pressed = false;
    /* The driver answers "not pressed" both for a lifted finger and for a poll
     * between two of the controller's reports, so a finger stays down for a
     * moment after its last report. */
    if (touch_read_frame(&fx, &fy, &pressed) == ESP_OK && pressed) {
        to_ui(fx, fy, &x, &y);
        last_down_ms = now_ms();
    }
    data->point.x = x;
    data->point.y = y;
    data->state = now_ms() - last_down_ms < TOUCH_HOLD_MS ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

static void on_action(const char *id, const char *value, void *ctx)
{
    (void)ctx;
    ESP_LOGI(TAG, "action %s %s", id, value);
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
        if (msg.kind == NATIVE_MSG_SCENE) {
            char err[96];
            int64_t t0 = now_ms();
            if (tn_load(s_tn, msg.a, err, sizeof err)) ESP_LOGI(TAG, "scene from the server built in %lld ms", now_ms() - t0);
            else ESP_LOGW(TAG, "scene from the server refused: %s", err);
        } else if (msg.kind == NATIVE_MSG_VALUE) {
            if (!tn_set(s_tn, msg.a, msg.b)) ESP_LOGW(TAG, "value %s is not JSON", msg.a);
        }
        free(msg.a);
        free(msg.b);
    }
}

#if defined(BOARD_BTN_LEFT_PIN) && defined(BOARD_BTN_RIGHT_PIN)
/* The two page keys, low while pressed. */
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
    if (left && !was_left) tn_show_page(s_tn, tn_page(s_tn) - 1, true);
    if (right && !was_right) tn_show_page(s_tn, tn_page(s_tn) + 1, true);
    was_left = left;
    was_right = right;
}
#else
static void keys_init(void) {}
static void keys_poll(void) {}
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

void native_run(void)
{
    ESP_LOGW(TAG, "NATIVE_UI: %dx%d, turned %d", UI_W, UI_H, NATIVE_UI_ROTATE);
    s_luma = heap_caps_malloc((size_t)UI_W * UI_H, TESSERAE_FB_CAPS);
    s_frame = heap_caps_malloc(EPD_BUF_BYTES, TESSERAE_FB_CAPS);
    if (!s_luma || !s_frame) {
        ESP_LOGE(TAG, "no memory for the picture");
        while (1) vTaskDelay(pdMS_TO_TICKS(1000));
    }
    memset(s_luma, 0xFF, (size_t)UI_W * UI_H);
    memset(s_frame, 0xFF, EPD_BUF_BYTES);

    ESP_ERROR_CHECK(epd_port_init());
    epd_init();
    bool touch = touch_init() == ESP_OK;
    if (!touch) ESP_LOGW(TAG, "no touch controller: the scene shows, taps do nothing");
    keys_init();

    lv_init();
    lv_tick_set_cb(tick);
    lv_display_t *display = lv_display_create(UI_W, UI_H);
    lv_display_set_color_format(display, LV_COLOR_FORMAT_L8);
    lv_display_set_buffers(display, s_luma, NULL, (uint32_t)UI_W * UI_H, LV_DISPLAY_RENDER_MODE_DIRECT);
    lv_display_set_flush_cb(display, flush);
    if (touch) {
        lv_indev_t *indev = lv_indev_create();
        lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
        lv_indev_set_read_cb(indev, pointer);
    }

    tn_host_t host = {.action = on_action};
    if (ssd1677_gray_is_ssd2677()) {
        s_inks = 2;
        ESP_LOGW(TAG, "SSD2677: black and white, so its partial refresh can be used");
    }
    s_tn = tn_create(display, s_inks == 4 ? TN_GLASS_INK4 : TN_GLASS_INK2, &host);
    char err[96];
    int64_t t0 = now_ms();
    /* With a server, its scene; without one, the built-in demo. */
    const bool online = native_net_configured();
    if (!s_tn || !tn_load(s_tn, online ? WAITING_SCENE_JSON : NATIVE_SCENE_JSON, err, sizeof err)) {
        ESP_LOGE(TAG, "scene: %s", s_tn ? err : "no memory");
        while (1) vTaskDelay(pdMS_TO_TICKS(1000));
    }
    ESP_LOGI(TAG, "scene built in %lld ms; heap free %u, largest internal block %u", now_ms() - t0,
             (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));

    QueueHandle_t from_net = xQueueCreate(32, sizeof(native_msg_t));
    if (online && from_net) native_net_start(from_net);
    else ESP_LOGW(TAG, "no server or token: the built-in scene stays");

    for (;;) {
        if (from_net) take_messages(from_net);
        int64_t d0 = now_ms();
        uint32_t wait = lv_timer_handler();
        if (s_dirty && s_round_done) {
            ESP_LOGI(TAG, "drawn in %lld ms", now_ms() - d0);
            print();
        } else if (s_greys_owed && now_ms() - s_last_print_ms > SETTLE_MS) {
            print_whole("greys owed, and the glass came to rest");
            s_last_print_ms = now_ms();
        } else if (s_partials >= CLEAN_AFTER && now_ms() - s_last_print_ms > SETTLE_MS) {
            print_whole("many partials");
            s_last_print_ms = now_ms();
        }
        keys_poll();
#ifdef NATIVE_UI_DEMO
        demo_values();
#endif
        if (wait > 20) wait = 20;
        vTaskDelay(pdMS_TO_TICKS(wait ? wait : 1));
    }
}
