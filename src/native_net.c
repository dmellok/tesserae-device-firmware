/* Native UI: the device's connection to its server. See native_net.h. */
#include "native_net.h"

#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "app_config.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/task.h"
/* JPEG pictures: a lit glass with PSRAM. Paper takes its pictures as pixels
 * cut to its inks, and has no use for it. */
#if CONFIG_SPIRAM && defined(BOARD_LIT_GLASS)
#define NATIVE_JPEG 1
#include "esp_jpeg_dec.h"
#else
#define NATIVE_JPEG 0
#endif
#include "soc/soc_caps.h"
#if NATIVE_JPEG && SOC_PPA_SUPPORTED && SOC_JPEG_DECODE_SUPPORTED
#define NATIVE_FIT 1
#else
#define NATIVE_FIT 0
#endif
#include "freertos/semphr.h"
#include "native_run.h"
#include "net_rest.h"
#include "native_store.h"
#include "rest_config.h"
#include "wifi_manager.h"

static const char *TAG = "native_net";

#if CONFIG_SPIRAM
#define LINE_MAX_BYTES (16 * 1024)   /* one line of the stream: a list or a history fits */
#define SCENE_MAX_BYTES (256 * 1024)
#else
/* Without PSRAM all of this comes out of the chip's own RAM, beside Wi-Fi and
 * the renderer: a line and a scene are held to what a small glass needs. */
#define LINE_MAX_BYTES (4 * 1024)
#define SCENE_MAX_BYTES (48 * 1024)
#endif
#define SILENCE_MS 60000             /* keepalives come every 15 s */
#define BEAT_EVERY_MS 60000          /* the heartbeat while awake */
#define ACTION_IDLE_MS 15000        /* keep a short burst of controls on one connection */
#define ACTION_KEEPALIVE_MS 30000   /* refresh before the reverse proxy's idle timeout */
#define ACTION_PROBE_TIMEOUT_MS 2500
#define ACTION_TIMEOUT_MS 5000
#define RETRY_MIN_MS 1000
#define RETRY_MAX_MS 30000

typedef struct { char id[48]; char value[160]; } action_t;
typedef struct { char key[64]; int w, h, inks; int64_t asked_ms; } image_ask_t;

static QueueHandle_t s_to_ui, s_actions;
static uint32_t s_scene_crc;          /* of the scene the UI has */
static volatile bool s_beat_done, s_ready, s_posting;
static atomic_bool s_external_power;

static esp_http_client_handle_t s_stream, s_action_client;
static int64_t s_last_action_ms;
static int64_t s_next_action_probe_ms;
static bool s_action_connected;
static int64_t s_last_rx_ms;
static char *s_line, *s_data;
static size_t s_line_len, s_data_len;
static char s_event[24];

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }

bool native_net_configured(void)
{
    const rest_config_t *c = rest_config_get();
    return rest_config_has_server() && c->device_token[0] != '\0';
}

static void native_url(char *url, size_t size, const char *what)
{
    snprintf(url, size, "%s/api/v1/device/%s/native/%s", rest_config_get()->server_url,
             rest_config_device_id(), what);
}

static esp_err_t set_device_auth(esp_http_client_handle_t cli)
{
    char auth[300];
    snprintf(auth, sizeof auth, "Bearer %s", rest_config_get()->device_token);
    return esp_http_client_set_header(cli, "Authorization", auth);
}

static esp_http_client_handle_t open_client(const char *url, esp_http_client_method_t method, int timeout_ms,
                                            http_event_handle_cb event_handler)
{
    esp_http_client_config_t cfg = {
        .url = url,
        .method = method,
        .timeout_ms = timeout_ms,
        .buffer_size = 2048,
        .keep_alive_enable = true,
        .event_handler = event_handler,
    };
    if (strncmp(url, "https://", 8) == 0) cfg.crt_bundle_attach = esp_crt_bundle_attach;
    return esp_http_client_init(&cfg);
}

static esp_http_client_handle_t client(const char *what, esp_http_client_method_t method, int timeout_ms)
{
    char url[320];
    native_url(url, sizeof url, what);
    esp_http_client_handle_t cli = open_client(url, method, timeout_ms, NULL);
    if (cli && set_device_auth(cli) != ESP_OK) {
        esp_http_client_cleanup(cli);
        return NULL;
    }
    return cli;
}

static void to_ui_n(native_msg_kind_t kind, char *a, char *b, int32_t n)
{
    native_msg_t msg = {.kind = kind, .a = a, .b = b, .n = n};
    if (xQueueSend(s_to_ui, &msg, pdMS_TO_TICKS(2000)) != pdTRUE) {
        free(a);
        free(b);
    }
}

static void to_ui(native_msg_kind_t kind, char *a, char *b) { to_ui_n(kind, a, b, 0); }

/* A line for the start-up screen, while one is being shown. */
static atomic_bool s_notes;

void native_net_notes(bool on) { atomic_store(&s_notes, on); }

/* The camera that has the glass: its frames go to the UI as they came. Only
 * its: with one camera on the glass and three more on the page, every frame
 * of all four went over undecoded, and the UI's core decoded them all, each
 * first tried a strip at a time and turned down (an S3, 10 Dec 2026). */
static atomic_bool s_jpeg_as_it_came;
static portMUX_TYPE s_glass_key_lock = portMUX_INITIALIZER_UNLOCKED;
static char s_glass_key[40];

void native_net_jpeg_as_it_came(const char *key)
{
    taskENTER_CRITICAL(&s_glass_key_lock);
    snprintf(s_glass_key, sizeof s_glass_key, "%s", key ? key : "");
    taskEXIT_CRITICAL(&s_glass_key_lock);
    atomic_store(&s_jpeg_as_it_came, key && key[0]);
}

static bool jpeg_as_it_came(const char *key)
{
    if (!atomic_load(&s_jpeg_as_it_came)) return false;
    taskENTER_CRITICAL(&s_glass_key_lock);
    const bool it = strcmp(s_glass_key, key) == 0;
    taskEXIT_CRITICAL(&s_glass_key_lock);
    return it;
}

static atomic_bool s_kept_by_ui;
void native_net_scene_kept_by_ui(bool on) { atomic_store(&s_kept_by_ui, on); }

static void note_n(int32_t n, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void note_n(int32_t n, const char *fmt, ...)
{
    if (!atomic_load(&s_notes) || !s_to_ui) return;
    char line[96];
    va_list args;
    va_start(args, fmt);
    vsnprintf(line, sizeof line, fmt, args);
    va_end(args);
    to_ui_n(NATIVE_MSG_NOTE, strdup(line), NULL, n);
    if (n) atomic_store(&s_notes, false);   /* up: the screen has gone to the page */
}
#define note(...) note_n(0, __VA_ARGS__)

/* The heartbeat. The server answers with how far its local time stands from
 * UTC (tz_offset_seconds), which is the offset the clock on the glass needs.
 * The local hour and minute are an older way to the same number that no
 * server sends today; they are read if the offset is not there. */
/* What the screen says of itself on the sheet pulled down from its top edge:
 * names and words, in the value "_sys". */
static void say_of_itself(void)
{
    cJSON *said = cJSON_CreateObject();
    if (!said) return;
    char ssid[33] = "", ip[20] = "", signal[16];
    wifi_creds_get_ssid(ssid, sizeof ssid);
    if (ssid[0]) cJSON_AddStringToObject(said, "Wi-Fi", ssid);
    if (wifi_manager_get_sta_ip(ip, sizeof ip)) {
        cJSON_AddStringToObject(said, "Address", ip);
        snprintf(signal, sizeof signal, "%d dBm", wifi_manager_get_rssi());
        cJSON_AddStringToObject(said, "Signal", signal);
    }
    cJSON_AddStringToObject(said, "Firmware", FW_VERSION);
    char *json = cJSON_PrintUnformatted(said);
    cJSON_Delete(said);
    if (json) to_ui(NATIVE_MSG_VALUE, strdup("_sys"), json);
}

static void beat(void)
{
    native_beat_t b;
    if (!native_beat(&b)) {
        note("server: no answer");
        return;
    }
    s_beat_done = true;
    note("server: checked in");
    if (b.tz_offset_s != REST_NO_TZ) {
        to_ui_n(NATIVE_MSG_CLOCK, NULL, NULL, b.tz_offset_s);
    } else if (b.server_time && b.local_hh >= 0 && b.local_mm >= 0) {
        int32_t utc = (int32_t)(b.server_time % 86400) / 60 * 60;
        int32_t off = b.local_hh * 3600 + b.local_mm * 60 - utc;
        if (off > 14 * 3600) off -= 86400;
        if (off < -12 * 3600) off += 86400;
        off = (off + (off >= 0 ? 450 : -450)) / 900 * 900;   /* zones are whole quarter hours */
        to_ui_n(NATIVE_MSG_CLOCK, NULL, NULL, off);
    }
}

/* The scene, whole, to the UI. */
static bool fetch_scene(void)
{
    esp_http_client_handle_t cli = client("scene", HTTP_METHOD_GET, 8000);
    if (!cli) return false;
    bool ok = false;
    char *body = NULL;
    if (esp_http_client_open(cli, 0) == ESP_OK) {
        int64_t length = esp_http_client_fetch_headers(cli);
        int status = esp_http_client_get_status_code(cli);
        if (status == 200) {
            size_t cap = length > 0 ? (size_t)length + 1 : 8192, used = 0;
            body = heap_caps_malloc(cap, TESSERAE_FB_CAPS);
            while (body) {
                if (used + 1 >= cap) {
                    if (cap >= SCENE_MAX_BYTES) break;
                    char *grown = heap_caps_realloc(body, cap * 2, TESSERAE_FB_CAPS);
                    if (!grown) break;
                    body = grown;
                    cap *= 2;
                }
                int n = esp_http_client_read(cli, body + used, (int)(cap - used - 1));
                if (n <= 0) { ok = n == 0 && used > 0; break; }
                used += (size_t)n;
            }
            if (body) body[used] = '\0';
        } else {
            ESP_LOGW(TAG, "scene: http %d", status);
            note("scene: http %d", status);
        }
    }
    esp_http_client_close(cli);
    esp_http_client_cleanup(cli);
    if (ok) {
        const size_t len = strlen(body);
        const uint32_t crc = native_store_crc(body, len);
        if (crc == s_scene_crc) {
            ESP_LOGI(TAG, "scene: unchanged");
            note("scene: unchanged");
            free(body);
        } else {
            ESP_LOGI(TAG, "scene: %u bytes, new", (unsigned)len);
            note("scene: new, %u bytes", (unsigned)len);
            s_scene_crc = crc;
            if (!atomic_load(&s_kept_by_ui)) native_store_save(body, len);
            to_ui(NATIVE_MSG_SCENE, body, NULL);
        }
    } else {
        free(body);
    }
    return ok;
}

/* ---------- the pictures asked for, and which is fetched next ----------
 *
 * Pictures come one at a time down one road. Asked for in a queue, served in
 * the order they came, every camera on a page got the same share of it
 * whatever pace the page gave it: four cameras and a printer's on a page, at
 * 30, 15 and 5 frames a second and a still, each had about three frames a
 * second, the one at 5 as many as the one at 30. Now each picture has one
 * ask kept (a newer one takes its place), and the next fetched is the one
 * most overdue for its own pace: a camera at 30 a second that has waited
 * 100 ms is three frames late, one at 5 that has waited as long is half of
 * one. When the road can carry less than the page asks, each camera gets a
 * share in proportion to its pace. A picture with no pace (a still, a cover)
 * is asked for seldom and goes first. A full table of asks, which a queue
 * reached when one fetch hung for its whole timeout, cannot happen: a second
 * ask for a picture replaces the first. */
#define ASK_SLOTS 12
#define PACE_KEYS 16
typedef struct { image_ask_t ask; bool pending; int64_t served_ms; } ask_slot_t;
static ask_slot_t s_asks[ASK_SLOTS];
static struct { char key[64]; int32_t every_ms; } s_paces[PACE_KEYS];
static portMUX_TYPE s_asks_lock = portMUX_INITIALIZER_UNLOCKED;

/* Time from asking to the page, for the UI's ten-second line. */
static struct { int n; int64_t wait_ms, fetch_ms, road_ms; } s_road;
static portMUX_TYPE s_road_lock = portMUX_INITIALIZER_UNLOCKED;

static void road_note(const image_ask_t *ask, int64_t began_ms, int64_t fetched_ms)
{
    const int64_t now = now_ms();
    taskENTER_CRITICAL(&s_road_lock);
    s_road.n++;
    s_road.wait_ms += ask->asked_ms ? began_ms - ask->asked_ms : 0;
    s_road.fetch_ms += fetched_ms;
    s_road.road_ms += ask->asked_ms ? now - ask->asked_ms : now - began_ms;
    taskEXIT_CRITICAL(&s_road_lock);
}

bool native_net_road(int *n, int *wait_ms, int *fetch_ms, int *road_ms)
{
    taskENTER_CRITICAL(&s_road_lock);
    const int count = s_road.n;
    if (count) {
        *wait_ms = (int)(s_road.wait_ms / count);
        *fetch_ms = (int)(s_road.fetch_ms / count);
        *road_ms = (int)(s_road.road_ms / count);
    }
    memset(&s_road, 0, sizeof s_road);
    taskEXIT_CRITICAL(&s_road_lock);
    *n = count;
    return count > 0;
}

static int32_t pace_of(const char *key)   /* under s_asks_lock */
{
    for (int i = 0; i < PACE_KEYS && s_paces[i].key[0]; i++)
        if (strcmp(s_paces[i].key, key) == 0) return s_paces[i].every_ms;
    return 0;
}

static bool asks_waiting(void)
{
    bool any = false;
    taskENTER_CRITICAL(&s_asks_lock);
    for (int i = 0; i < ASK_SLOTS && !any; i++) any = s_asks[i].pending;
    taskEXIT_CRITICAL(&s_asks_lock);
    return any;
}

static bool ask_keep(const image_ask_t *ask)
{
    bool kept = false;
    taskENTER_CRITICAL(&s_asks_lock);
    ask_slot_t *slot = NULL, *spare = NULL, *idle = NULL;
    for (int i = 0; i < ASK_SLOTS; i++) {
        ask_slot_t *a = &s_asks[i];
        /* One ask a picture, and a key at two sizes is two pictures: a cover
         * in a tile and on the page it opens, asked for together, were one
         * ask, and one of the two places never had its own (11 Dec 2026). */
        if (a->ask.key[0] && a->ask.inks == ask->inks && a->ask.w == ask->w && a->ask.h == ask->h &&
            strcmp(a->ask.key, ask->key) == 0) { slot = a; break; }
        if (!a->ask.key[0] && !spare) spare = a;
        if (a->ask.key[0] && !a->pending && (!idle || a->served_ms < idle->served_ms)) idle = a;
    }
    if (!slot && spare) { slot = spare; slot->served_ms = 0; }
    if (!slot && idle) { slot = idle; slot->served_ms = 0; }   /* the picture asked for longest ago gives way */
    if (slot) {
        const int64_t first = slot->pending ? slot->ask.asked_ms : ask->asked_ms;
        slot->ask = *ask;
        slot->ask.asked_ms = first;   /* waiting since the first ask that was not yet fetched */
        slot->pending = true;
        kept = true;
    }
    taskEXIT_CRITICAL(&s_asks_lock);
    return kept;
}

/* The ask to fetch now: a still first, then the camera most behind its pace. */
static bool ask_next(image_ask_t *out)
{
    const int64_t now = now_ms();
    taskENTER_CRITICAL(&s_asks_lock);
    ask_slot_t *best = NULL;
    double best_late = -1;
    for (int i = 0; i < ASK_SLOTS; i++) {
        ask_slot_t *a = &s_asks[i];
        if (!a->pending) continue;
        const int32_t every = pace_of(a->ask.key);
        const int64_t since = now - (a->served_ms ? a->served_ms : a->ask.asked_ms - 1000);
        const double late = every > 0 ? (double)since / every : 1e9 + (double)(now - a->ask.asked_ms);
        if (late > best_late) { best = a; best_late = late; }
    }
    if (best) {
        *out = best->ask;
        best->pending = false;
        best->served_ms = now;
    }
    taskEXIT_CRITICAL(&s_asks_lock);
    return best != NULL;
}

/* Each live picture's pace, from the scene: "live" (frames a second, or true
 * for five; the renderer asks for 30 at most) on a node bound to a key. */
static void paces_walk(const cJSON *node, char keys[][64], int32_t *every, int *n)
{
    if (cJSON_IsObject(node)) {
        const cJSON *bind = cJSON_GetObjectItemCaseSensitive(node, "bind");
        const cJSON *live = cJSON_GetObjectItemCaseSensitive(node, "live");
        if (cJSON_IsString(bind) && bind->valuestring[0] && (cJSON_IsTrue(live) || (cJSON_IsNumber(live) && live->valuedouble > 0))) {
            double fps = cJSON_IsNumber(live) ? live->valuedouble : 5;
            if (fps > 30) fps = 30;
            const int32_t ms = (int32_t)(1000 / fps);
            int at = 0;
            while (at < *n && strcmp(keys[at], bind->valuestring) != 0) at++;
            if (at == *n && *n < PACE_KEYS) {
                snprintf(keys[at], 64, "%s", bind->valuestring);
                every[at] = ms;
                (*n)++;
            } else if (at < *n && ms < every[at]) {
                every[at] = ms;   /* the same camera twice: the quicker */
            }
        }
    }
    if (cJSON_IsObject(node) || cJSON_IsArray(node)) {
        const cJSON *child;
        cJSON_ArrayForEach(child, node) paces_walk(child, keys, every, n);
    }
}

void native_net_paces(const char *scene_json)
{
    static char keys[PACE_KEYS][64];
    int32_t every[PACE_KEYS] = {0};
    int n = 0;
#if CONFIG_SPIRAM
    cJSON *scene = scene_json ? cJSON_Parse(scene_json) : NULL;
#else
    /* A second copy of the scene in the chip's own memory, beside the one the
     * renderer is about to make, is more than a board without PSRAM has to
     * spare for a camera's pace: its pictures are served as they are asked. */
    cJSON *scene = NULL;
    (void)scene_json;
#endif
    if (scene) paces_walk(scene, keys, every, &n);
    cJSON_Delete(scene);
    taskENTER_CRITICAL(&s_asks_lock);
    memset(s_paces, 0, sizeof s_paces);
    for (int i = 0; i < n; i++) {
        snprintf(s_paces[i].key, sizeof s_paces[i].key, "%s", keys[i]);
        s_paces[i].every_ms = every[i];
    }
    taskEXIT_CRITICAL(&s_asks_lock);
}

static void close_action_client(void)
{
    if (s_action_client) {
        esp_http_client_cleanup(s_action_client);
        s_action_client = NULL;
    }
}

static esp_err_t action_event(esp_http_client_event_t *event)
{
    if (event->event_id == HTTP_EVENT_ON_CONNECTED) s_action_connected = true;
    return ESP_OK;
}

/* Switching between two paths on the same server keeps the TLS connection. */
static esp_err_t prepare_action_client(const char *url, esp_http_client_method_t method, int timeout_ms)
{
    if (!s_action_client) {
        s_action_client = open_client(url, method, timeout_ms, action_event);
        return s_action_client ? ESP_OK : ESP_ERR_NO_MEM;
    }
    esp_http_client_set_method(s_action_client, method);
    esp_http_client_set_timeout_ms(s_action_client, timeout_ms);
    return esp_http_client_set_url(s_action_client, url);
}

static void post_action(const action_t *a)
{
    /* esp_http_client borrows the body. It stays valid until the next action. */
    static char body[280];
    const int len = snprintf(body, sizeof body, "{\"id\":\"%s\",\"value\":%s}", a->id, a->value);
    char url[320];
    native_url(url, sizeof url, "action");
    s_posting = true;
    s_action_connected = false;
    const int64_t t0 = now_ms();
    esp_err_t err = prepare_action_client(url, HTTP_METHOD_POST, ACTION_TIMEOUT_MS);
    if (err == ESP_OK) err = set_device_auth(s_action_client);
    if (err == ESP_OK) err = esp_http_client_set_header(s_action_client, "Content-Type", "application/json");
    if (err == ESP_OK) err = esp_http_client_set_post_field(s_action_client, body, len);
    if (err == ESP_OK) err = esp_http_client_perform(s_action_client);
    if (err == ESP_ERR_HTTP_WRITE_DATA && !s_action_connected) {
        /* The server had closed the kept connection (seen as "connection
         * reset" on the write) and the request never left: nothing was done,
         * so it is sent once more on a new connection. A failure after the
         * request went out is not tried again: the server may have done it. */
        ESP_LOGI(TAG, "action %s: the kept connection was closed, sending on a new one", a->id);
        close_action_client();
        s_action_connected = false;
        err = prepare_action_client(url, HTTP_METHOD_POST, ACTION_TIMEOUT_MS);
        if (err == ESP_OK) err = set_device_auth(s_action_client);
        if (err == ESP_OK) err = esp_http_client_set_header(s_action_client, "Content-Type", "application/json");
        if (err == ESP_OK) err = esp_http_client_set_post_field(s_action_client, body, len);
        if (err == ESP_OK) err = esp_http_client_perform(s_action_client);
    }
    s_last_action_ms = now_ms();
    s_next_action_probe_ms = s_last_action_ms + ACTION_KEEPALIVE_MS;
    /* Action values can contain sensitive data such as door codes. */
    if (err == ESP_OK) {
        const int status = esp_http_client_get_status_code(s_action_client);
        ESP_LOGI(TAG, "action %s: %s, http %d in %lld ms (%s connection)", a->id, esp_err_to_name(err),
                 status, s_last_action_ms - t0, s_action_connected ? "new" : "reused");
    } else {
        ESP_LOGW(TAG, "action %s: %s after %lld ms", a->id, esp_err_to_name(err), s_last_action_ms - t0);
        /* A failed response does not tell us whether the server performed the action. */
        close_action_client();
    }
    s_posting = false;
}

static void probe_action_connection(void)
{
    char url[320];
    snprintf(url, sizeof url, "%s/healthz", rest_config_get()->server_url);
    s_action_connected = false;
    const int64_t t0 = now_ms();
    esp_err_t err = prepare_action_client(url, HTTP_METHOD_GET, ACTION_PROBE_TIMEOUT_MS);
    if (err == ESP_OK) {
        /* The headers may already be absent after a probe or on a fresh client. */
        esp_http_client_delete_header(s_action_client, "Authorization");
        esp_http_client_set_post_field(s_action_client, NULL, 0);
        err = esp_http_client_perform(s_action_client);
    }
    const int status = err == ESP_OK ? esp_http_client_get_status_code(s_action_client) : 0;
    const int64_t finished_ms = now_ms();
    s_next_action_probe_ms = finished_ms + ACTION_KEEPALIVE_MS;
    if (status == 200) {
        ESP_LOGI(TAG, "action keepalive: http %d in %lld ms (%s connection)", status,
                 finished_ms - t0, s_action_connected ? "new" : "reused");
    } else {
        ESP_LOGW(TAG, "action keepalive: %s, http %d in %lld ms", esp_err_to_name(err), status, finished_ms - t0);
        close_action_client();
    }
}

/* Pictures come over one connection that is kept between them: a camera
 * asks for one after another, and a new connection each time costs more than
 * the picture. */
static esp_http_client_handle_t s_image_client;
static int s_stream_waits_ms = 150;        /* how long a read of the event stream waits */
static int64_t s_last_image_ms = -100000;   /* when a picture last came: a camera is playing */

static void close_picture_client(esp_http_client_handle_t *cli)
{
    if (*cli) {
        esp_http_client_cleanup(*cli);
        *cli = NULL;
    }
}

static void close_image_client(void) { close_picture_client(&s_image_client); }

/* One GET on a kept connection: the status, and the body whole in *body
 * (the caller frees it). A server that closed the connection since the last
 * picture is asked once more on a new one. */
static int picture_get(esp_http_client_handle_t *cli, const char *what, uint8_t **body, size_t *len, bool *jpeg)
{
    char url[320];
    native_url(url, sizeof url, what);
    *body = NULL;
    *len = 0;
    *jpeg = false;
    for (int attempt = 0; attempt < 2; attempt++) {
        if (!(*cli)) {
            /* A dashboard is rendered when it is asked for, which takes the server a while. */
            (*cli) = open_client(url, HTTP_METHOD_GET, 25000, NULL);
            if (!(*cli)) return 0;
        } else if (esp_http_client_set_url((*cli), url) != ESP_OK) {
            close_picture_client(cli);
            continue;
        }
        if (set_device_auth((*cli)) != ESP_OK || esp_http_client_open((*cli), 0) != ESP_OK) {
            close_picture_client(cli);
            continue;
        }
        const int64_t length = esp_http_client_fetch_headers((*cli));
        const int status = esp_http_client_get_status_code((*cli));
        if (length < 0 || status <= 0) {
            close_picture_client(cli);
            continue;
        }
        size_t used = 0;
        uint8_t *buf = NULL;
        if (status == 200 && length > 0 && length <= 4 * 1024 * 1024)
            buf = heap_caps_malloc((size_t)length, TESSERAE_FB_CAPS);
        bool whole = false;
        if (buf) {
            while (used < (size_t)length) {
                int n = esp_http_client_read((*cli), (char *)buf + used, (int)((size_t)length - used));
                if (n <= 0) break;
                used += (size_t)n;
            }
            whole = used == (size_t)length;
        } else if (length > 0 && length <= 2048) {
            /* A short refusal is read away so the connection can be used again. */
            char spill[256];
            int64_t left = length;
            while (left > 0) {
                int n = esp_http_client_read((*cli), spill, left > (int64_t)sizeof spill ? (int)sizeof spill : (int)left);
                if (n <= 0) break;
                left -= n;
            }
            whole = left == 0;
        }
        /* Anything not read to its end leaves the connection in the middle of an answer. */
        if (!whole) close_picture_client(cli);
        if (buf && !whole) {
            free(buf);
            buf = NULL;
        }
        /* A JPEG says so in its first bytes; pixels, which an older server
         * still sends, are known by their count. */
        *jpeg = buf && used > 3 && buf[0] == 0xFF && buf[1] == 0xD8 && buf[2] == 0xFF;
        *body = buf;
        *len = buf ? used : 0;
        return status;
    }
    return 0;
}

static int image_get(const char *what, uint8_t **body, size_t *len, bool *jpeg)
{
    return picture_get(&s_image_client, what, body, len, jpeg);
}

#if NATIVE_JPEG
/* A JPEG as the renderer takes a lit picture: RGB565, low byte first. NULL
 * when it is not a picture of the size that was asked for. Espressif's
 * decoder (esp_new_jpeg), which wants its output on a 16-byte boundary. */
static uint8_t *jpeg_pixels(uint8_t *jpeg, size_t len, int w, int h)
{
    static jpeg_dec_handle_t dec;
    if (!dec) {
        jpeg_dec_config_t config = DEFAULT_JPEG_DEC_CONFIG();
        config.output_type = JPEG_PIXEL_FORMAT_RGB565_LE;
        if (jpeg_dec_open(&config, &dec) != JPEG_ERR_OK) {
            dec = NULL;
            return NULL;
        }
    }
    jpeg_dec_io_t io = {.inbuf = jpeg, .inbuf_len = (int)len};
    jpeg_dec_header_info_t info = {0};
    int need = 0;
    if (jpeg_dec_parse_header(dec, &io, &info) != JPEG_ERR_OK || info.width != w || info.height != h ||
        jpeg_dec_get_outbuf_len(dec, &need) != JPEG_ERR_OK || need != w * h * 2)
        return NULL;
    uint8_t *px = heap_caps_aligned_alloc(16, (size_t)need, TESSERAE_FB_CAPS);
    if (!px) return NULL;
    io.outbuf = px;
    if (jpeg_dec_process(dec, &io) != JPEG_ERR_OK) {
        free(px);
        return NULL;
    }
    return px;
}
#endif

/* A picture, whole, to the UI: one byte a pixel for a paper glass, two (RGB565,
 * low byte first) for a lit one, which asks with no inks. A lit glass with
 * PSRAM asks for it as a JPEG, a twentieth of the bytes, and decodes it here;
 * a server from before it knew the word answers with the pixels as it always
 * did, and those are taken as they are. */
static void fetch_image(const image_ask_t *ask)
{
    char what[176];
    const bool ask_jpeg = NATIVE_JPEG && ask->inks == 0;
    /* "fit=1": this chip scales a picture up to its place itself (the
     * ESP32-P4's pixel accelerator), so a smaller one may be sent. Only a
     * camera that has the glass is scaled: a picture among other things on a
     * page is decoded here to the size it was asked at, and one of any other
     * size is no use to it. So the word is said only while a camera has the
     * glass. */
    const bool fit = ask_jpeg && NATIVE_FIT;
    snprintf(what, sizeof what, "image/%s?w=%d&h=%d&inks=%d%s%s", ask->key, ask->w, ask->h, ask->inks,
             ask_jpeg ? "&fmt=jpeg" : "", fit ? "&fit=1" : "");
    const size_t want = (size_t)ask->w * ask->h * (ask->inks == 0 ? 2 : 1);
    uint8_t *body = NULL, *px = NULL;
    size_t len = 0;
    bool jpeg = false;
    s_posting = true;
    int64_t t0 = now_ms();
    const int status = image_get(what, &body, &len, &jpeg);
    const int64_t fetched_ms = now_ms() - t0;
    if (body && jpeg && len != want && (NATIVE_FIT || jpeg_as_it_came(ask->key))) {
        /* The UI decodes this one itself, onto the glass. */
        ESP_LOGD(TAG, "picture %s: %u bytes of JPEG, fetched in %lld ms", ask->key, (unsigned)len, fetched_ms);
        s_last_image_ms = now_ms();
        road_note(ask, t0, fetched_ms);
        to_ui_n(NATIVE_MSG_JPEG, strdup(ask->key), (char *)body, (int32_t)len);
        s_posting = false;
        return;
    }
    if (body && jpeg && len != want) {
#if NATIVE_JPEG
        px = jpeg_pixels(body, len, ask->w, ask->h);
#endif
        free(body);
    } else if (body && len == want) {
        px = body;
    } else {
        free(body);
    }
    ESP_LOGI(TAG, "picture %s %dx%d: http %d, %s in %lld ms (%u bytes%s, fetched in %lld ms)", ask->key, ask->w,
             ask->h, status, px ? "taken" : "none", now_ms() - t0, (unsigned)len, jpeg ? " of JPEG" : "",
             fetched_ms);
    if (px) {
        s_last_image_ms = now_ms();
        road_note(ask, t0, fetched_ms);
    }
    to_ui_n(NATIVE_MSG_IMAGE, strdup(ask->key), (char *)px, (ask->w << 16) | ask->h);
    s_posting = false;
}

#if defined(LIT_CAMERA_TASK) && NATIVE_JPEG
/* ---------- playing cameras' own roads ----------
 *
 * A playing camera is fetched by a task of its own, on a connection of its
 * own, up to CAMERA_SLOTS of them at once. The renderer asks for the next
 * frame when it has shown the last, so on the one connection a frame was
 * fetched, then shown, then asked for again, each waiting on the one before;
 * a tap waited behind whichever picture was on its way; and with several
 * cameras on a page each waited behind the others. Here each camera's next
 * frame is on the road while the last is being shown.
 *
 * The renderer's asks are still what keeps a camera going: a key asked for
 * twice within a second is a camera playing, and it is fetched for as long as
 * the asks keep coming. A camera playing alone is fetched as fast as its
 * frames come. With others playing beside it, each is fetched once for each
 * time the renderer asks, so they share the glass's time between them and
 * none takes it all. No more than one frame of a camera is ever waiting for
 * the UI, so what is shown is never more than a frame behind what was fetched.
 * A chip that scales pictures itself decodes every frame on the UI's side, so
 * a camera need not have the glass to have a road; another waits for the
 * glass. */
#define CAMERA_ASKS_WITHIN_MS 1000
#define CAMERA_SLOTS 4
typedef struct {
    TaskHandle_t task;
    image_ask_t ask;               /* the camera being played */
    int64_t asked_ms, before_ms;   /* its last ask, and the one before */
    atomic_int ahead;              /* frames handed to the UI and not yet shown */
    atomic_int asks;               /* asks not yet answered with a frame */
    int n;
} camera_slot_t;
static SemaphoreHandle_t s_camera_lock;
static camera_slot_t s_cameras[CAMERA_SLOTS];

static bool camera_may_play(void)
{
    return NATIVE_FIT || atomic_load(&s_jpeg_as_it_came);
}

static bool slot_plays(const camera_slot_t *c, int64_t now)
{
    return c->ask.key[0] && now - c->asked_ms < CAMERA_ASKS_WITHIN_MS;
}

static void camera_task(void *arg);

/* An ask a camera's task answers: true, and the connection's own task has
 * nothing to do. */
static bool camera_takes(const image_ask_t *ask)
{
    if (!s_camera_lock || ask->inks != 0 || !camera_may_play()) return false;
    xSemaphoreTake(s_camera_lock, portMAX_DELAY);
    const int64_t now = now_ms();
    camera_slot_t *c = NULL;
    for (int i = 0; i < CAMERA_SLOTS && !c; i++)
        if (strcmp(s_cameras[i].ask.key, ask->key) == 0) c = &s_cameras[i];
    for (int i = 0; i < CAMERA_SLOTS && !c; i++)
        if (!slot_plays(&s_cameras[i], now)) c = &s_cameras[i];
    bool ours = false;
    if (c) {
        const bool same = strcmp(c->ask.key, ask->key) == 0;
        if (!same) {
            atomic_store(&c->ahead, 0);
            atomic_store(&c->asks, 0);
        }
        c->before_ms = same ? c->asked_ms : -100000;
        c->asked_ms = now;
        c->ask = *ask;
        /* The first ask goes the ordinary way; the second says it plays. */
        ours = same && now - c->before_ms < CAMERA_ASKS_WITHIN_MS;
        if (ours && atomic_load(&c->asks) < 2) atomic_fetch_add(&c->asks, 1);
        if (ours && !c->task) {
            char name[16];
            snprintf(name, sizeof name, "native_cam%d", c->n);
            if (xTaskCreatePinnedToCore(camera_task, name, 8 * 1024, c, 4, &c->task, 0) != pdPASS) c->task = NULL;
        }
        ours = ours && c->task;
    }
    xSemaphoreGive(s_camera_lock);
    if (ours) xTaskNotifyGive(c->task);
    return ours;
}

static void camera_task(void *arg)
{
    camera_slot_t *c = arg;
    esp_http_client_handle_t cli = NULL;
    int frames = 0;
    int64_t fetch_ms = 0, bytes = 0, said_ms = now_ms();
    for (;;) {
        xSemaphoreTake(s_camera_lock, portMAX_DELAY);
        const image_ask_t ask = c->ask;
        const int64_t now = now_ms();
        const bool playing = slot_plays(c, now);
        int others = 0;
        for (int i = 0; i < CAMERA_SLOTS; i++)
            if (&s_cameras[i] != c && slot_plays(&s_cameras[i], now)) others++;
        xSemaphoreGive(s_camera_lock);
        if (!playing || !camera_may_play()) {
            atomic_store(&c->ahead, 0);
            atomic_store(&c->asks, 0);
            close_picture_client(&cli);
            frames = 0;
            fetch_ms = bytes = 0;
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            said_ms = now_ms();
            continue;
        }
        if (atomic_load(&c->ahead) >= 2) {   /* one being shown, one waiting */
            vTaskDelay(pdMS_TO_TICKS(2));
            continue;
        }
        if (others) {
            if (atomic_load(&c->asks) <= 0) {   /* not asked for yet */
                ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
                continue;
            }
            atomic_fetch_sub(&c->asks, 1);
        }
        char what[176];
        snprintf(what, sizeof what, "image/%s?w=%d&h=%d&inks=0&fmt=jpeg%s", ask.key, ask.w, ask.h,
                 NATIVE_FIT ? "&fit=1" : "");
        uint8_t *body = NULL;
        size_t len = 0;
        bool jpeg = false;
        const int64_t t0 = now_ms();
        const int status = picture_get(&cli, what, &body, &len, &jpeg);
        if (!body || !jpeg) {
            free(body);
            if (status != 200) vTaskDelay(pdMS_TO_TICKS(250));   /* no camera just now, or no server */
            continue;
        }
        fetch_ms += now_ms() - t0;
        bytes += (int64_t)len;
        frames++;
        atomic_fetch_add(&c->ahead, 1);
        s_last_image_ms = now_ms();
        to_ui_n(NATIVE_MSG_JPEG, strdup(ask.key), (char *)body, (int32_t)len);
        if (now_ms() - said_ms >= 10000) {
            ESP_LOGI(TAG, "camera %s: %d frames in %lld s, %lld ms and %lld bytes each on the road%s", ask.key, frames,
                     (now_ms() - said_ms) / 1000, fetch_ms / frames, bytes / frames, others ? " (shared)" : "");
            frames = 0;
            fetch_ms = bytes = 0;
            said_ms = now_ms();
        }
    }
}

void native_net_frame_shown(const char *key)
{
    if (!s_camera_lock) return;
    xSemaphoreTake(s_camera_lock, portMAX_DELAY);
    for (int i = 0; i < CAMERA_SLOTS; i++)
        if (strcmp(s_cameras[i].ask.key, key) == 0 && atomic_load(&s_cameras[i].ahead) > 0)
            atomic_fetch_sub(&s_cameras[i].ahead, 1);
    xSemaphoreGive(s_camera_lock);
}
#else
void native_net_frame_shown(const char *key) { (void)key; }
#endif

static void stream_close(void)
{
    if (s_stream) {
        esp_http_client_close(s_stream);
        esp_http_client_cleanup(s_stream);
        s_stream = NULL;
    }
    s_line_len = s_data_len = 0;
    s_event[0] = '\0';
    s_ready = false;
}

static bool stream_open(void)
{
    s_stream = client("events", HTTP_METHOD_GET, 8000);
    if (!s_stream) return false;
    esp_http_client_set_header(s_stream, "Accept", "text/event-stream");
    if (esp_http_client_open(s_stream, 0) != ESP_OK) { stream_close(); return false; }
    int64_t hdr = esp_http_client_fetch_headers(s_stream);
    int status = esp_http_client_get_status_code(s_stream);
    if (hdr < 0 || status != 200) {
        ESP_LOGW(TAG, "events: http %d", status);
        note("events: http %d", status);
        stream_close();
        return false;
    }
    /* Short reads from here on, so the task comes round to the actions between
     * them. An idle stream times a read out, which is not a dropped connection. */
    esp_http_client_set_timeout_ms(s_stream, 150);
    s_stream_waits_ms = 150;
    s_last_rx_ms = now_ms();
    ESP_LOGI(TAG, "events: connected");
    note_n(1, "events: connected");
    return true;
}

/* One finished event. Returns false when the scene must be fetched again. */
static bool dispatch(void)
{
    bool scene_stands = true;
    if (strcmp(s_event, "ready") == 0) {
        s_ready = true;
    } else if (strcmp(s_event, "scene") == 0) {
        scene_stands = false;
    } else if (strcmp(s_event, "value") == 0 && s_data_len > 0) {
        cJSON *doc = cJSON_Parse(s_data);
        const cJSON *key = cJSON_GetObjectItemCaseSensitive(doc, "key");
        const cJSON *value = cJSON_GetObjectItemCaseSensitive(doc, "value");
        if (cJSON_IsString(key) && value) {
            char *json = cJSON_PrintUnformatted(value);
            if (json) to_ui(NATIVE_MSG_VALUE, strdup(key->valuestring), json);
        }
        cJSON_Delete(doc);
    } else if (strcmp(s_event, "touch") == 0 && s_data_len > 0) {
        to_ui(NATIVE_MSG_TOUCH, strdup(s_data), NULL);
    }
    s_event[0] = '\0';
    s_data_len = 0;
    s_data[0] = '\0';
    return scene_stands;
}

static bool feed_line(void)
{
    s_line[s_line_len] = '\0';
    if (s_line_len == 0) return dispatch();   /* a blank line ends an event */
    if (s_line[0] == ':') return true;        /* a comment: the keepalive */
    if (strncmp(s_line, "event:", 6) == 0) {
        const char *v = s_line + 6;
        while (*v == ' ') v++;
        snprintf(s_event, sizeof s_event, "%s", v);
    } else if (strncmp(s_line, "data:", 5) == 0) {
        const char *v = s_line + 5;
        while (*v == ' ') v++;
        size_t n = strlen(v);
        if (s_data_len + n + 1 < LINE_MAX_BYTES) {
            memcpy(s_data + s_data_len, v, n + 1);
            s_data_len += n;
        }
    }
    return true;
}

/* Read what the stream has. 1: fine, 0: the scene changed, -1: the stream dropped. */
static int stream_pump(void)
{
    if (now_ms() - s_last_rx_ms > SILENCE_MS) {
        ESP_LOGW(TAG, "events: silent, reconnecting");
        return -1;
    }
    int result = 1;
    char chunk[512];
    /* How long a read waits for the stream to say something. While a camera
     * is playing the task has a picture to fetch every round, and 150 ms of
     * listening before each one was most of the time between two frames. */
    const int want_ms = asks_waiting() || now_ms() - s_last_image_ms < 1000 ? 10 : 150;
    if (want_ms != s_stream_waits_ms) {
        esp_http_client_set_timeout_ms(s_stream, want_ms);
        s_stream_waits_ms = want_ms;
    }
    for (int round = 0; round < 8; round++) {
        int n = esp_http_client_read(s_stream, chunk, sizeof chunk);
        if (n == -ESP_ERR_HTTP_EAGAIN || n == 0) break;
        if (n < 0) return -1;
        s_last_rx_ms = now_ms();
        for (int i = 0; i < n; i++) {
            char c = chunk[i];
            if (c == '\r') continue;
            if (c == '\n') {
                if (!feed_line()) result = 0;
                s_line_len = 0;
            } else if (s_line_len < LINE_MAX_BYTES - 1) {
                s_line[s_line_len++] = c;
            }
        }
    }
    return result;
}

static bool action_keepalive_enabled(void)
{
    return atomic_load_explicit(&s_external_power, memory_order_relaxed) &&
        strncmp(rest_config_get()->server_url, "https://", 8) == 0;
}

static void net_task(void *arg)
{
    (void)arg;
    bool have_scene = false;
    int retry_ms = RETRY_MIN_MS;
    int64_t next_beat_ms = 0;
    for (;;) {
        if (!action_keepalive_enabled()) {
            if (s_action_client && now_ms() - s_last_action_ms >= ACTION_IDLE_MS) close_action_client();
            s_next_action_probe_ms = 0;
        }
        char ip[20];
        if (!wifi_manager_get_sta_ip(ip, sizeof ip)) {
            stream_close();
            close_action_client();
            close_image_client();
            s_next_action_probe_ms = 0;
            ESP_LOGI(TAG, "Wi-Fi: connecting");
            char ssid[33] = "";
            wifi_creds_get_ssid(ssid, sizeof ssid);
            note("wifi: joining %s", ssid);
            if (wifi_sta_connect_stored() != ESP_OK) {
                note("wifi: not joined, trying again");
                vTaskDelay(pdMS_TO_TICKS(5000));
                continue;
            }
            if (wifi_manager_get_sta_ip(ip, sizeof ip)) note("wifi: %s", ip);
            note("server: %s", rest_config_get()->server_url);
        }
        if (now_ms() >= next_beat_ms) {
            beat();
            say_of_itself();
            next_beat_ms = now_ms() + BEAT_EVERY_MS;
        }
        bool ok = true;
        if (!have_scene) ok = have_scene = fetch_scene();
        if (ok && !s_stream) ok = stream_open();
        if (!ok) {
            vTaskDelay(pdMS_TO_TICKS(retry_ms));
            retry_ms = retry_ms * 2 > RETRY_MAX_MS ? RETRY_MAX_MS : retry_ms * 2;
            continue;
        }
        retry_ms = RETRY_MIN_MS;

        int state = stream_pump();
        if (state < 0) stream_close();
        if (state == 0) have_scene = false;

        action_t action;
        while (xQueueReceive(s_actions, &action, 0) == pdTRUE) post_action(&action);
        /* One picture a round, so a tap is not kept waiting behind several. */
        image_ask_t ask;
        if (ask_next(&ask)) fetch_image(&ask);
        if (s_ready && now_ms() >= s_next_action_probe_ms &&
            uxQueueMessagesWaiting(s_actions) == 0 && action_keepalive_enabled()) {
            probe_action_connection();
        }
    }
}

void native_net_set_external_power(bool powered)
{
    atomic_store_explicit(&s_external_power, powered, memory_order_relaxed);
}

void native_net_action(const char *id, const char *value_json)
{
    if (!s_actions) return;
    action_t a;
    snprintf(a.id, sizeof a.id, "%s", id);
    snprintf(a.value, sizeof a.value, "%s", value_json && value_json[0] ? value_json : "null");
    xQueueSend(s_actions, &a, 0);
}

bool native_net_image(const char *key, int w, int h, int inks)
{
    if (w <= 0 || h <= 0 || w > 0xFFFF || h > 0xFFFF) return false;
    image_ask_t ask = {.w = w, .h = h, .inks = inks, .asked_ms = now_ms()};
    snprintf(ask.key, sizeof ask.key, "%s", key);
#if defined(LIT_CAMERA_TASK) && NATIVE_JPEG
    if (camera_takes(&ask)) return true;
#endif
    return ask_keep(&ask);
}

bool native_net_settled(void)
{
    return s_beat_done && s_ready && !s_posting && s_actions && uxQueueMessagesWaiting(s_actions) == 0 &&
           !asks_waiting();
}

void native_net_start(QueueHandle_t to_ui_queue, uint32_t scene_crc)
{
    s_to_ui = to_ui_queue;
    s_scene_crc = scene_crc;
    s_actions = xQueueCreate(8, sizeof(action_t));
    s_line = heap_caps_malloc(LINE_MAX_BYTES, TESSERAE_FB_CAPS);
    s_data = heap_caps_malloc(LINE_MAX_BYTES, TESSERAE_FB_CAPS);
    if (!s_actions || !s_line || !s_data) {
        ESP_LOGE(TAG, "no memory for the connection");
        return;
    }
    s_data[0] = '\0';
#if defined(LIT_CAMERA_TASK) && NATIVE_JPEG
    s_camera_lock = xSemaphoreCreateMutex();
    for (int i = 0; i < CAMERA_SLOTS; i++) {
        s_cameras[i].n = i;
        s_cameras[i].asked_ms = s_cameras[i].before_ms = -100000;
    }
#endif
#if defined(LIT_GLASS_ROWS) && !CONFIG_FREERTOS_UNICORE
    /* On the first core, with Wi-Fi: the second is the renderer's, which
     * puts a camera's frame on the glass while the next is fetched here. */
    xTaskCreatePinnedToCore(net_task, "native_net", 16 * 1024, NULL, 5, NULL, 0);   /* a firmware update runs on it */
#else
    xTaskCreate(net_task, "native_net", 16 * 1024, NULL, 5, NULL);   /* a firmware update runs on it */
#endif
}
