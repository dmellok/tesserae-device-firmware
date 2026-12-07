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

#include <stdlib.h>
#include <string.h>
#include <time.h>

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
static bool s_scene_stands;   /* a scene of the server's is on the glass */
static int32_t s_clock_offset_s;

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }
static uint32_t tick(void) { return (uint32_t)now_ms(); }

static void flush(lv_display_t *display, const lv_area_t *area, uint8_t *px)
{
#ifndef LIT_GLASS_NATIVE_ORDER   /* a serial panel takes the high byte first */
    lv_draw_sw_rgb565_swap(px, (uint32_t)lv_area_get_width(area) * lv_area_get_height(area));
#endif
    lit_glass_blit(area->x1, area->y1, area->x2, area->y2, px);
    lv_display_flush_ready(display);
}

static void pointer(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    /* A resistive layer lets go for a reading or two under a steady finger;
     * taken as it comes, one press is two taps. */
    static int x, y;
    static int64_t seen_ms = -1000;
    if (lit_glass_touch(&x, &y)) seen_ms = now_ms();
    const bool down = now_ms() - seen_ms < TOUCH_HOLD_MS;
    data->point.x = x;
    data->point.y = y;
    data->state = down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

/* How long a repaint took, said when it was long enough to be felt: what a
 * page change or a heavy page costs on this board is read off the log. */
static void on_render(lv_event_t *e)
{
    static int64_t began_ms;
    if (lv_event_get_code(e) == LV_EVENT_RENDER_START) began_ms = now_ms();
    else if (now_ms() - began_ms >= 120) ESP_LOGI(TAG, "a repaint took %lld ms", now_ms() - began_ms);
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
    if (!native_net_image(key, (int)w, (int)h, 0)) ESP_LOGW(TAG, "picture %s could not be asked for", key);
}

static void on_brightness(int percent, void *ctx)
{
    (void)ctx;
    lit_glass_brightness(percent);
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

/* What the connection brought, taken on this task: the renderer is called
 * from here alone. */
static void take_messages(QueueHandle_t queue)
{
    native_msg_t msg;
    while (xQueueReceive(queue, &msg, 0) == pdTRUE) {
        if (msg.kind == NATIVE_MSG_CLOCK) {
            if (msg.n != s_clock_offset_s) ESP_LOGI(TAG, "local time is UTC%+d min", (int)(msg.n / 60));
            s_clock_offset_s = msg.n;
        } else if (msg.kind == NATIVE_MSG_IMAGE) {
            const int w = msg.n >> 16, h = msg.n & 0xFFFF;
            if (msg.b && !tn_set_image(s_tn, msg.a, w, h, (const uint8_t *)msg.b))
                ESP_LOGW(TAG, "picture %s %dx%d was not taken", msg.a, w, h);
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
            lighten(msg.a);
            if (tn_load(s_tn, msg.a, err, sizeof err))
            {
                s_scene_stands = true;
                ESP_LOGI(TAG, "scene from the server built in %lld ms; heap free %u, least ever %u", now_ms() - t0,
                         (unsigned)esp_get_free_heap_size(), (unsigned)esp_get_minimum_free_heap_size());
            }
            else ESP_LOGW(TAG, "scene from the server refused: %s", err);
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

void native_run(int woke_key)
{
    (void)woke_key;
    ESP_LOGW(TAG, "NATIVE_UI on a lit glass: %dx%d", UI_W, UI_H);
    if (!lit_glass_init()) stop("the panel did not come up");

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
    lv_display_set_color_format(display, LV_COLOR_FORMAT_RGB565);
    lv_display_set_buffers(display, band, NULL, band_bytes, LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(display, flush);
    lv_display_add_event_cb(display, on_render, LV_EVENT_RENDER_START, NULL);
    lv_display_add_event_cb(display, on_render, LV_EVENT_RENDER_READY, NULL);
    lv_indev_t *indev = lv_indev_create();
    lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(indev, pointer);

    tn_host_t host = {.action = on_action, .local_time = local_time, .brightness = on_brightness,
                      .image_wanted = on_image_wanted};
    s_tn = tn_create(display, TN_GLASS_LCD, &host);
    if (!s_tn) stop("no memory for the renderer");

    /* The scene: the one kept in flash; failing that, with a server, a line
     * that says it is on its way, and without one the built-in demo. */
    uint32_t scene_crc = 0;
    char err[96];
    char *kept = native_store_load(&scene_crc);
    const bool online = native_net_configured();
    int64_t t0 = now_ms();
    if (kept) lighten(kept);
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

    /* The first picture whole, and only then the light. How long it took is
     * what every whole repaint costs: a page change, a slide's every frame. */
    t0 = now_ms();
    lv_timer_handler();
    ESP_LOGI(TAG, "first picture drawn in %lld ms", now_ms() - t0);
    lit_glass_brightness(tn_brightness(s_tn));

    QueueHandle_t from_net = xQueueCreate(32, sizeof(native_msg_t));
    if (online && from_net) native_net_start(from_net, scene_crc);
    else ESP_LOGW(TAG, "no server or token: the built-in scene stays");

    int64_t said_ms = now_ms();
    for (;;) {
        if (from_net) take_messages(from_net);
        uint32_t wait = lv_timer_handler();
        if (now_ms() - said_ms > 60000) {
            said_ms = now_ms();
            ESP_LOGI(TAG, "heap free %u, least ever %u, largest block %u", (unsigned)esp_get_free_heap_size(),
                     (unsigned)esp_get_minimum_free_heap_size(),
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        }
        vTaskDelay(pdMS_TO_TICKS(wait < 1 ? 1 : wait > 10 ? 10 : wait));
    }
}

#endif /* BOARD_LIT_GLASS */
