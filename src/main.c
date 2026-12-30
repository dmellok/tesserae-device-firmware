/*
 * tesserae-device-esp32-bin - battery-powered MQTT-driven e-paper client
 * for the Tesserae composer/renderer pipeline. Subscribes to a retained
 * frame URL, downloads the panel-native 4bpp .bin, paints it, and goes
 * back to deep sleep.
 *
 * Lifecycle of one wake:
 *
 *   boot
 *     -> wifi creds in NVS?           no  -> captive portal -> reboot
 *     -> connect STA                  fail-> captive portal -> reboot
 *     -> grab retained MQTT job       miss-> sleep (nothing new to show)
 *     -> url unchanged since last?    yes -> sleep (skip refresh)
 *     -> fetch + decode + paint panel fail-> sleep (try again next wake)
 *     -> persist new hash             -> deep sleep for SLEEP_INTERVAL_S
 */

#include <string.h>
#include <time.h>

#include "soc/soc_caps.h"
#if SOC_USB_SERIAL_JTAG_SUPPORTED
#include "driver/usb_serial_jtag.h"
#endif
#include "driver/spi_master.h"
#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_rom_sys.h"
#include "esp_rom_crc.h"
#include "soc/gpio_reg.h"
#include "esp_partition.h"
#include "esp_random.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "app_config.h"
#include "memory_diag.h"
#include "nvs_flash.h"      /* factory-reset erase (20 s refresh-button hold) */
#include "buttons.h"          /* front-button wake/report (header-only; no-op if none) */
#include "power_latch.h"      /* battery self-latch (header-only; no-op if none) */
#include "buzzer.h"        /* piezo feedback on an input (no-op without a buzzer) */
#include "deck_run.h"       /* SD deck cache: local nav + sync (no-op w/o card) */
#include "collection_run.h" /* offline Album: SD playback + collection sync */
#include "overlay_run.h"    /* local overlay render mode (no-op w/o partial panel) */
#include "wake_align.h"     /* synchronized wake: absolute targets + drift trim */
#include "proto2_run.h"     /* protocol v2: device-owned touch (no-op w/o touch) */
#include "touch3_run.h"     /* touch v3: device-drawn primitives (no-op w/o touch) */
#include "sse_client.h"     /* proto2 push transport (kiosk mode only) */
#include "panel_bench.h"
#include "overlay.h"        /* pure overlay engine (used by OVERLAY_SELFTEST) */
#include "s6_probe.h"       /* experimental waveform bench probe (EPD_S6_LUT_PROBE) */
#include "waveform_run.h"   /* experimental custom-waveform refresh */
#ifdef NATIVE_UI
#include "native_run.h"
#endif
#include "touch3.h"         /* pure touch-v3 engine (used by TOUCH3_SELFTEST) */
#include "deck_cache.h"     /* + sdcard.h/deck.h: DECK_SD_SELFTEST round trip */
#include "sdcard.h"
#include "sdmmc_cmd.h"      /* raw-sector benchmark in DECK_SD_SELFTEST */
#include "esp_heap_caps.h"
#include "touch_gt911.h"    /* GT911 touch wake (guarded by BOARD_HAS_TOUCH) */
#include "m5pm1.h"          /* PaperMono frontlight (BOARD_FRONTLIGHT_M5PM1) */
#include "panel/epd_panel.h" /* epd_active_driver()->info.bpp (selftests) */
#if defined(BOARD_LIT_GLASS)
#include "lit_glass.h"       /* the selftest's light and touch on a lit glass */
#endif
#include "touch_queue.h"    /* RTC replay queue for unsent touches (guarded) */
#include "touch_wakestub.h" /* RTC wake-stub early touch capture (guarded) */
#include "battery.h"
#include "led.h"          /* green status LED (no-op without one) */
#include "rtc_pcf8563.h"  /* board RTC seed at boot (no-op without one) */
#include "time_ready.h"   /* clock gate before any TLS request */
#include "panel/busy_sleep.h" /* light sleep gate while radios are down */
#include "ble_setup.h"
#include "ble_photo_mode.h"
#include "diag_run.h"     /* detected-failure latch, reported on /status */
#include "epd_driver.h"
#include "image_decoder.h"
#include "image_fetcher.h"
#include "log_capture.h"  /* esp_log tee for server-requested log upload */
#include "net_rest.h"
#include "ota_boot.h"
#include "ota_install.h"
#include "ota_manifest.h"
#include "ota_report.h"
#include "ota_verify.h"
#include "provisioning.h"
#include "serial_setup.h"
#include "relay.h"        /* cloud relay: remote panels */
#include "rest_config.h"
#include "splash.h"
#include "wifi_manager.h"

static const char *TAG = "main";

/* ---------- OTA logs (docs/ota/contract.md "OTA logs") ---------- */

/* Send this wake's log as an OTA log when the OTA report is at a point one
 * goes with and none has been sent for it yet (ota_report_log_due()). Call it
 * with the link up: right after an attempt ends in this wake, before the reboot
 * into a new image, and after a heartbeat that carried a confirmed/rolled_back.
 * Best-effort: a failure leaves it due for a later wake, and nothing here
 * blocks the install, the reboot or the report. */
static void ota_log_flush_if_due(void)
{
#if TESSERAE_OTA_CAPABILITY_ENABLED
    if (!ota_report_log_due()) return;
    const char *phase = NULL, *target = NULL, *attempt = NULL;
    ota_report_log_tag(&phase, &target, &attempt);
    if (log_capture_upload_ota(phase, target, attempt)) ota_report_log_sent();
#endif
}

/* ---------- double-tap-reset -> settings mode ---------- */

/* The tap counter lives in RTC slow memory so it survives the RESET button
 * (and deep sleep). A magic word tells "retained" apart from power-on garbage.
 *
 * NOTE: whether the RESET button preserves RTC memory is board-specific. If a
 * given board fully power-cycles the RTC domain on reset, the counter never
 * reaches 2 and double-tap simply never fires -- a harmless no-op. In that
 * case use the captive portal (no creds) or `idf.py erase-flash` instead. */
#define RTC_TAP_MAGIC  0x54455353u   /* 'TESS' */
RTC_NOINIT_ATTR static uint32_t s_rtc_magic;
RTC_NOINIT_ATTR static uint32_t s_reset_taps;

/* Consecutive failed WiFi connects across deep-sleep wakes (RTC-retained). An
 * already-onboarded device retries a few wakes on a transient outage before it
 * gives up and reopens the portal, instead of dropping to AP on the first miss. */
RTC_NOINIT_ATTR static uint32_t s_wifi_fail_count;

/* Outage state after an onboarded device's setup portal expired unused
 * (dmellok/tesserae#270). Non-zero = the portal was already offered for
 * this outage, holding wifi_creds_fingerprint() of the credentials it was
 * offered for, so a credential change (portal, BLE, serial setup) drops it.
 * While set, a failed connect sleeps WIFI_OUTAGE_RETRY_SLEEP_S instead of
 * reopening the portal. Cleared on a successful connect, when a portal
 * opens, and by a power-on / RESET, which reopens setup on the next miss.
 * s_outage_retries counts those timed retries for the backoff. */
RTC_NOINIT_ATTR static uint32_t s_outage_portal_fp;
RTC_NOINIT_ATTR static uint32_t s_outage_retries;

/* Set at boot when a power-on / RESET (or, later, a button wake) arrived
 * while s_outage_portal_fp was set: the user is at the panel, so a failed
 * connect this boot opens setup straight away. */
static bool s_outage_user_reopen;

static void outage_clear(void)
{
    s_outage_portal_fp = 0;
    s_outage_retries = 0;
}

/* Monotonic id bumped on every button wake (RTC-retained) so the server can
 * dedup a retried request to one action; survives deep sleep, distinct per press. */
RTC_NOINIT_ATTR static uint64_t s_button_event_seq;

/* One-shot deep-sleep interval override (seconds); 0 = use the server interval.
 * Set before sleep to schedule a shorter WiFi retry backoff. */
static int32_t s_sleep_override_s = 0;

/* proto2_run mints its /tap event ids off the same counter every other
 * input event uses (contract: one uint64 stream per boot). */
uint64_t app_next_event_id(void)
{
    return ++s_button_event_seq;
}

/* Increment on each manual reset; two within one wake window => settings mode.
 * The window is closed by zeroing the counter when we commit to deep sleep
 * (see sleep_forever_or_until_timer), so single taps minutes apart don't add
 * up to a false double-tap. */
static bool detect_settings_mode(esp_reset_reason_t reason)
{
    if (s_rtc_magic != RTC_TAP_MAGIC) {   /* power-on / garbage: seed it */
        s_rtc_magic = RTC_TAP_MAGIC;
        s_reset_taps = 0;
        s_wifi_fail_count = 0;
        outage_clear();
        /* Random seed, NOT zero: the server dedups on event_id ACROSS
         * reboots (device_facts persistence), so restarting the sequence at
         * 1 after a power-on/reflash replays already-consumed ids and every
         * button/touch action is silently dropped as a duplicate (bench
         * 2026-07-25: taps 304-acked but HA never fired). Random restart
         * points keep ids unique for any realistic history; within a boot
         * the sequence stays monotonic for retry dedup. */
        /* 52-bit random start point: ids travel as JSON numbers, so they
         * must stay <= 2^53 for the cJSON double round-trip to be exact
         * (proto2 /tap event_id). Monotonic within a boot as before. */
        s_button_event_seq = ((uint64_t)(esp_random() & 0xFFFFF) << 32)
                             | esp_random();
    }

    bool manual = (reason == ESP_RST_POWERON || reason == ESP_RST_EXT);
    if (manual && s_outage_portal_fp) {
        /* A person pressed RESET / re-powered the panel during an outage
         * whose portal already expired: end the quiet retry mode so a miss
         * on this boot opens setup again (#270). */
        s_outage_user_reopen = true;
        outage_clear();
    }
    if (manual) {
        s_reset_taps++;
    } else {
        s_reset_taps = 0;   /* timer wake / software restart isn't a tap */
    }

    if (s_reset_taps >= 2) {
        s_reset_taps = 0;
        return true;
    }
    return false;
}

/* ---------- REST cycle helpers ---------- */

/* Resolve a (possibly relative) frame URL against the server origin. Ported
 * from the pico-bin client -- the /frame endpoint may return a path-only url. */
static void resolve_url(const char *server, const char *u, char *out, size_t cap)
{
    if (strncmp(u, "http://", 7) == 0 || strncmp(u, "https://", 8) == 0) {
        snprintf(out, cap, "%s", u);
        return;
    }
    char origin[200];
    snprintf(origin, sizeof origin, "%s", server);
    char *p = strstr(origin, "://");
    p = p ? p + 3 : origin;
    char *sl = strchr(p, '/');
    if (sl) *sl = '\0';                      /* drop any path on the server_url */
    snprintf(out, cap, "%s%s%s", origin, (u[0] == '/') ? "" : "/", u);
}

static int current_rssi(void)
{
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK) return 0;
    return ap.rssi;
}

/* Effective deep-sleep interval: the REST-config value (server-driven via
 * next_poll_s / sleep_interval_s), clamped to sane bounds. */
static int effective_sleep_s(void)
{
    int32_t v = rest_config_get()->sleep_s;
    if (v < SLEEP_INTERVAL_MIN_S || v > SLEEP_INTERVAL_MAX_S) return SLEEP_INTERVAL_S;
    return v;
}

/* Bring up the panel's port, or say why not. A port that will not come up (a
 * panel power path that does not answer, as when a board runs another board's
 * build) used to be an ESP_ERROR_CHECK: a panic, a reboot, the same fetch and
 * the same panic again every sleep interval. Now it is a detected paint failure
 * (reported on /status like any other) and the caller skips the paint and goes
 * on to sleep as usual. */
static bool panel_port_ready(void)
{
    esp_err_t err = epd_port_init();
    if (err == ESP_OK) return true;
    ESP_LOGE(TAG, "panel port init failed (%s); not painting this wake",
             esp_err_to_name(err));
    diag_note_paint(DIAG_PAINT_INIT_FAILED);
    return false;
}

#if defined(EPD_SELFTEST) || defined(EPD_PARTIAL_SELFTEST) || \
    defined(OVERLAY_SELFTEST) || defined(TOUCH3_SELFTEST)
/* The bench self-tests end by halting; one whose panel will not come up halts
 * at once with the reason on the console rather than panicking into a loop. */
static __attribute__((unused)) void panel_port_or_halt(const char *what)
{
    if (panel_port_ready()) return;
    ESP_LOGE(TAG, "%s: panel did not come up; halting. Press RESET to repeat.", what);
    while (1) vTaskDelay(pdMS_TO_TICKS(1000));
}
#endif

/* A downloaded, decoded frame that has not been put on the glass yet.
 *
 * Fetching and painting used to be one indivisible step, which was fine while
 * the only caller painted immediately. Always-on mode needs to hold a frame
 * when the panel's repaint floor has not elapsed, so the two halves are
 * separable -- see frame_fetch() / frame_paint() below, which are still
 * composed into fetch_and_paint_current() with nothing in between so that every
 * other caller behaves exactly as before. Defined here rather than beside them
 * because the always-on loop holds one by value across iterations. */
typedef struct {
    uint8_t          *frame;   /* malloc'd; owned by whoever holds this */
    size_t            frame_len;   /* its length: picks mono or grey to paint */
    rest_frame_out_t  fo;
} pending_frame_t;

/* Streamed grey: a dual-depth board with no PSRAM holds a mono frame easily
 * and cannot hold a grey one beside a TLS session (96000 bytes on the XIAO
 * 7.5" C3 left the download about 16 KB short). Where the driver can take a
 * grey frame a row at a time, the download goes straight to the panel. Only
 * sequential-plane drivers keep the second bit plane in RAM. */
#if defined(EPD_GRAY_BUF_BYTES) && !CONFIG_SPIRAM && !defined(TESSERAE_STREAM_FRAMES)
#define TESSERAE_GRAY_STREAM 1
#else
#define TESSERAE_GRAY_STREAM 0
#endif

/* ---------- deep sleep ---------- */

/* Always-on mode (server config always_on): never deep-sleep, hold the Wi-Fi
 * association, and poll on a short cadence.
 *
 * The point is reachability. Asleep, a device is unreachable, so a manual Send,
 * a schedule firing or a touch lands whenever the panel next happens to wake --
 * minutes, on the default cadence. Awake, it lands within awake_poll_s.
 *
 * Two cadences, deliberately independent:
 *   - FRAME POLLS run on next_poll_s (falling back to awake_poll_s). Cheap: one
 *     conditional GET that almost always 304s and touches nothing. The server
 *     pulls next_poll_s forward when it knows content is about to change, which
 *     is why we honour it rather than hardcoding awake_poll_s.
 *   - HEARTBEATS run on AWAKE_HEARTBEAT_S. They carry battery / RSSI / IP and
 *     drive the server's device card; at a 5 s poll cadence, sending one per
 *     poll would be pure noise. They also re-deliver config and server_time, so
 *     the clock re-syncs without an NTP client.
 *
 * Escape hatches, checked every iteration: config turns it off (adopted on the
 * next heartbeat, no reboot), or a visible cell runs down (see
 * power_battery_critical) -- then fall back to normal sleep cycles whatever the
 * server thinks, because protecting the pack outranks honouring the setting.
 *
 * Not board-specific: compiled for every board, offered to every board (see
 * power_can_stay_awake in battery.h). Touch, SSE and the overlay engine are
 * conditional inside. A queued OTA is still deliberately not applied mid-run;
 * it lands on the next reboot. */
static bool fetch_and_paint_current(const char *server_url);
#if defined(TESSERAE_STREAM_FRAMES) && defined(TESSERAE_BOARD_PAPERLESSPAPER_OPENPAPER_L)
static bool openpaper_l_paint_cached_frame_if_pending(void);
#endif
static bool frame_fetch(const char *server_url, const char *held_etag,
                        pending_frame_t *out, bool may_paint, bool *painted);
static void frame_paint(pending_frame_t *p);
static void frame_discard(pending_frame_t *p);

/* Poll cadence in seconds: the server's next_poll_s when it gave one, else
 * the configured awake cadence. Re-clamped here as well as in rest_config
 * because next_poll_s arrives on a different path and never passed through the
 * setter. */
static int32_t awake_poll_s(int32_t server_next_poll_s)
{
    int32_t v = server_next_poll_s > 0 ? server_next_poll_s
                                       : rest_config_get()->awake_poll_s;
    if (v < AWAKE_POLL_MIN_S) v = AWAKE_POLL_MIN_S;
    if (v > AWAKE_POLL_MAX_S) v = AWAKE_POLL_MAX_S;
    return v;
}

static void enter_ble_maintenance_from_awake_window(void);   /* defined below */

/* Whether this device stays awake between check-ins. The server's always_on
 * says so for paper; a lit glass always does, because it shows nothing while
 * the chip sleeps or restarts, and a screen that goes dark between check-ins
 * is not showing a picture. */
static bool stays_awake(const rest_config_t *c)
{
#ifdef BOARD_LIT_GLASS
    (void)c;
    return true;
#else
    return c->always_on;
#endif
}

static void always_on_loop(void)
{
    ESP_LOGI(TAG, "always-on: staying awake (config always_on, poll %d s)",
             (int)rest_config_get()->awake_poll_s);
    if (wifi_sta_connect_stored() != ESP_OK)
        return;   /* no network: sleep normally, retry next wake */
#if BOARD_HAS_TOUCH
    /* Every touch board, not only the overlay ones: a panel that never sleeps
     * has no ext1 wake to catch a tap, so the loop below must poll the
     * digitiser itself or touch simply does nothing while always-on. */
    if (touch_init() != ESP_OK) ESP_LOGW(TAG, "always-on: GT911 init failed");
#endif
#ifdef BOARD_HAS_BUTTONS
    /* Likewise the front buttons: asleep they are ext1 wake sources, awake
     * they need polling, and without it a press (and its beep) goes nowhere. */
    buttons_poll_init();
#endif

    const int64_t US = 1000000;
    int64_t next_beat_us  = 0;      /* 0 = due now: beat once on entry */
    int64_t next_poll_us  = 0;
    /* Seeded with "now", not zero. The boot path fetches and paints the current
     * frame immediately before deciding to stay awake, so the glass has just
     * been driven when we get here. Starting at zero makes the loop believe it
     * has never painted, and its first repaint then follows the boot paint
     * instantly: observed on hardware as two full refreshes 10 s apart under a
     * 30 s floor. The panel does not care which code path drove it.
     *
     * When the boot path did not paint, the cost is that the first change waits
     * out one floor, which is the guarantee being made anyway. */
    int64_t last_paint_us = esp_timer_get_time();
    int64_t last_ok_us    = esp_timer_get_time();   /* stall guard */
    int64_t next_heap_us  = esp_timer_get_time() + (int64_t)AWAKE_HEAP_LOG_S * US;
    int64_t next_defer_log_us = 0;
    int32_t server_next_poll_s = -1;
    int      reconnect_backoff_s = 1;
    /* A fetched frame waiting for the panel's refresh floor to elapse. At most
     * one: a newer fetch replaces it rather than queueing behind it. */
    pending_frame_t pending = {0};
#if BOARD_HAS_TOUCH && !defined(BOARD_OVERLAY_PARTIAL)
    /* Touch follow-up. A tap whose action changes something outside Tesserae
     * (a Home Assistant service call) is answered 304: the server re-renders
     * the page a few seconds later, once the new state has settled, and on
     * this board that render can only arrive as a whole frame on a poll. Left
     * to the normal cadence it showed up to one poll interval after it was
     * ready (#21). So after such a tap the loop polls every
     * AWAKE_TOUCH_FOLLOW_POLL_S until the frame arrives or this deadline
     * passes, and paints it without waiting on the refresh floor, like every
     * other answer to a finger. Zero = no tap is being followed.
     *
     * Not on an overlay board: there the result arrives as a patch over SSE
     * or /frame/data, and an early /frame poll would make the server promote
     * that patch to a full repaint. */
    int64_t touch_follow_until_us = 0;
#endif

    for (;;) {
        const rest_config_t *c = rest_config_get();
        /* Server config, re-read every loop: the heartbeat below adopts the
         * latest config.always_on, so turning it off takes effect on the next
         * poll with no reboot. */
        if (!stays_awake(c)) { ESP_LOGI(TAG, "always-on off (config)"); break; }
        if (power_battery_critical()) {
            ESP_LOGW(TAG, "always-on: battery %d%%; resuming sleep cycles",
                     battery_read_pct());
            break;
        }

        int64_t now = esp_timer_get_time();

        /* Association health. An AP reboot, a DHCP lease change or a roam must
         * not need a device reset, and must not hot-loop either: back off to a
         * cap and keep trying. Everything below needs the link, so restart the
         * iteration rather than issuing requests that are certain to fail. */
        char ip[16] = {0};
        if (!wifi_manager_get_sta_ip(ip, sizeof ip) || ip[0] == '\0') {
            ESP_LOGW(TAG, "always-on: link down; reconnecting in %d s",
                     reconnect_backoff_s);
            vTaskDelay(pdMS_TO_TICKS(reconnect_backoff_s * 1000));
            if (wifi_sta_connect_stored() == ESP_OK) {
                ESP_LOGI(TAG, "always-on: link back");
                reconnect_backoff_s = 1;
            } else if (reconnect_backoff_s < 60) {
                reconnect_backoff_s *= 2;
                if (reconnect_backoff_s > 60) reconnect_backoff_s = 60;
            }
            /* A long outage must still reboot rather than sit here for ever. */
            if (now - last_ok_us > (int64_t)AWAKE_STALL_REBOOT_S * US) {
                ESP_LOGE(TAG, "always-on: no successful exchange in %d s; "
                              "restarting", AWAKE_STALL_REBOOT_S);
                esp_restart();
            }
            continue;
        }

#ifdef BOARD_HAS_BUTTONS
        {
            button_id_t b = buttons_poll_pressed();
            if (b != BTN_NONE) {
                if (buttons_is_maintenance_button(b) &&
                    buttons_maintenance_held_for_activation()) {
                    enter_ble_maintenance_from_awake_window();
                    return;   /* not reached */
                }
                uint64_t ev = ++s_button_event_seq;
                ESP_LOGI(TAG, "always-on press '%s' (event %llu)", button_name(b),
                         (unsigned long long)ev);
                rest_set_button(button_name(b), ev);
                buzzer_feedback();
                /* A manual press forces a repaint (200, not 304), as on a wake. */
                rest_config_set_frame_etag("");
                if (fetch_and_paint_current(c->server_url)) {
                    rest_config_save();
                    last_paint_us = esp_timer_get_time();
                    if (pending.frame) frame_discard(&pending);
                }
                rest_set_button(NULL, 0);
                continue;
            }
        }
#endif

#if BOARD_HAS_TOUCH
        if (touch_int_asserted()) {
            touch_stroke_t st;
            /* The sample callback tracks a v3 slider live while the finger is
             * down; it is a no-op for every other primitive and when no v3
             * spec is held. */
            touch_capture_stroke_cb(&st, TOUCH_FIRST_POINT_MS, TOUCH_CAP_MS,
                                    touch3_stroke_sample, NULL);
            /* Touch-driven repaints COUNT toward the floor but are never
             * deferred by it. Deferring the response to a finger would be a
             * worse bug than driving the glass slightly hard: the whole reason
             * this device stays awake is that a tap lands in about a second.
             * They still stamp last_paint_us, so a poll-driven repaint cannot
             * follow one immediately and double up on the panel. */
            if (st.valid) {
                buzzer_feedback();   /* same reason as the wake path (#258) */
                bool p2_poll = false;
                bool painted = false;
                if (touch3_try_touch(st.x0, st.y0, st.x1, st.y1, st.ms,
                                     &p2_poll)) {
                    if (p2_poll) painted = fetch_and_paint_current(c->server_url);
                } else if (proto2_try_touch(st.x0, st.y0, st.x1, st.y1, st.ms,
                                            &p2_poll)) {
                    if (p2_poll) painted = fetch_and_paint_current(c->server_url);
                } else {
                    overlay_try_echo(st.x1, st.y1);
                    uint64_t ev = ++s_button_event_seq;
                    ESP_LOGI(TAG, "always-on touch (%d,%d)->(%d,%d) %ums (event %llu)",
                             st.x0, st.y0, st.x1, st.y1, (unsigned)st.ms,
                             (unsigned long long)ev);
                    rest_set_touch(st.x0, st.y0, st.x1, st.y1, st.ms,
                                   c->last_frame_etag, ev);
                    painted = fetch_and_paint_current(c->server_url);
                    rest_set_touch(0, 0, 0, 0, 0, NULL, 0);
#if !defined(BOARD_OVERLAY_PARTIAL)
                    if (painted) {
                        touch_follow_until_us = 0;   /* answered on the tap itself */
                    } else {
                        int64_t t = esp_timer_get_time();
                        touch_follow_until_us = t + (int64_t)AWAKE_TOUCH_FOLLOW_S * US;
                        next_poll_us = t + (int64_t)AWAKE_TOUCH_FOLLOW_POLL_S * US;
                    }
#endif
                }
                if (painted) {
                    last_paint_us = esp_timer_get_time();
                    /* Whatever was queued is now stale: the tap fetched and
                     * painted something newer. */
                    if (pending.frame) frame_discard(&pending);
                }
            }
            continue;
        }
#endif /* BOARD_HAS_TOUCH */

#if defined(BOARD_HAS_TOUCH) && defined(BOARD_OVERLAY_PARTIAL)
        sse_pump(150);
        if (!sse_connected()) overlay_linger_poll();   /* polling fallback */
        proto2_flush_reports();
        touch3_flush_reports();
        proto2_linger_tick();
        if (overlay_take_refetch()) {
            rest_config_set_frame_etag("");
            rest_config_save();
            if (fetch_and_paint_current(c->server_url))
                last_paint_us = esp_timer_get_time();
        }
#elif defined(BOARD_OVERLAY_PARTIAL)
        /* Overlay without touch (the epdiy v7): patches here are the server's
         * periodic small changes, a clock tick, never the answer to a tap, so
         * nothing is latency-bound and the SSE stream (built for tap feedback)
         * is not opened. Instead /frame/data is read just before each frame
         * poll, on the same cadence. That order matters: the server promotes a
         * patch whose blob nobody fetched into a full frame on the next /frame
         * poll, so fetching the blob first is what keeps a clock tick a
         * partial instead of a full flash. */
        if (esp_timer_get_time() >= next_poll_us) overlay_linger_poll();
        if (overlay_take_refetch()) {
            /* No tap is waiting on this, so the full repaint the contract
             * falls back to goes through the normal poll and the refresh
             * floor: drop the ETag so the poll returns 200, and poll now. */
            rest_config_set_frame_etag("");
            rest_config_save();
            next_poll_us = 0;
        }
#endif
#if defined(BOARD_OVERLAY_PARTIAL)
        /* A superseded frame is ordinary new content, so it goes through the
         * normal poll rather than painting here: the poll is conditional and
         * the digest really did change, so it returns 200 without dropping
         * the ETag, and the queued frame still waits on the refresh floor. */
        if (overlay_take_stale()) next_poll_us = 0;
        if (proto2_sync_pending()) proto2_sync_tail();
#endif

        /* ---- frame poll ----
         * Polling and repainting are limited by different things and must not
         * be conflated. A poll is a conditional GET that answers 304 while the
         * frame is unchanged and never touches the glass, so it runs on
         * schedule, always. The panel's refresh floor bounds the PAINT only,
         * below.
         *
         * Deliberately NOT a stall-guard input: frame_fetch() returns false for
         * a 304 and for a hard network error alike, so treating it as liveness
         * would make a total outage look healthy. The heartbeat reports its
         * status unambiguously and is what feeds last_ok_us. */
        now = esp_timer_get_time();
        if (now >= next_poll_us) {
            pending_frame_t fresh;
            /* A streamed grey frame is painted by the fetch itself, so the
             * floor has to be consulted before the request rather than after
             * it, and a frame already held goes to the glass first. */
            bool may_paint = !pending.frame &&
                             now - last_paint_us >= (int64_t)AWAKE_MIN_REPAINT_S * US;
            bool painted_in_fetch = false;
            if (frame_fetch(c->server_url,
                            pending.frame ? pending.fo.etag : NULL, &fresh,
                            may_paint, &painted_in_fetch)) {
                if (pending.frame) {
                    /* Superseded before it ever reached the glass. Replace
                     * rather than keep the older one: the floor is about how
                     * fast the panel may be driven, not about painting stale
                     * content, so the panel must always land on the newest
                     * frame. */
                    ESP_LOGI(TAG, "always-on: held frame superseded (%s -> %s)",
                             pending.fo.etag, fresh.fo.etag);
                    frame_discard(&pending);
                }
                pending = fresh;
            }
            if (painted_in_fetch) {
                rest_config_save();
                last_paint_us = esp_timer_get_time();
            }
            next_poll_us = esp_timer_get_time() +
                           (int64_t)awake_poll_s(server_next_poll_s) * US;
#if BOARD_HAS_TOUCH && !defined(BOARD_OVERLAY_PARTIAL)
            if (touch_follow_until_us) {
                if (esp_timer_get_time() < touch_follow_until_us)
                    next_poll_us = esp_timer_get_time() +
                                   (int64_t)AWAKE_TOUCH_FOLLOW_POLL_S * US;
                else
                    touch_follow_until_us = 0;   /* nothing came; back to cadence */
            }
#endif
        }

        /* ---- repaint, bounded by the panel's own floor ----
         * The server no longer bounds repaint rate (it used to, by accident,
         * via a slow poll cadence), and it never knew this panel's limit
         * anyway. The device does, so the guarantee lives here.
         *
         * A deferred paint and a missed Send look identical from the operator's
         * side, so a held frame is always logged with the remaining wait. It is
         * never dropped. */
        now = esp_timer_get_time();
#if BOARD_HAS_TOUCH && !defined(BOARD_OVERLAY_PARTIAL)
        if (pending.frame && touch_follow_until_us) {
            /* The frame a tap was waiting for: never deferred by the floor. */
            ESP_LOGI(TAG, "always-on: painting touch follow-up frame %s",
                     pending.fo.etag);
            frame_paint(&pending);
            last_paint_us = esp_timer_get_time();
            touch_follow_until_us = 0;
        }
#endif
        if (pending.frame) {
            int64_t since = now - last_paint_us;
            if (since >= (int64_t)AWAKE_MIN_REPAINT_S * US) {
                frame_paint(&pending);
                last_paint_us = esp_timer_get_time();
            } else if (now >= next_defer_log_us) {
                int wait_s = (int)(((int64_t)AWAKE_MIN_REPAINT_S * US - since)
                                   / US) + 1;
                ESP_LOGI(TAG, "always-on: holding frame %s for %d s "
                              "(panel refresh floor %d s)",
                         pending.fo.etag, wait_s, AWAKE_MIN_REPAINT_S);
                next_defer_log_us = now + US;   /* at most once a second */
            }
        }

        /* ---- heartbeat ----
         * Its own, much slower clock. Carries telemetry, and brings back config
         * (always_on, awake_poll_s, sleep_interval_s), next_poll_s and
         * server_time -- which is how the clock re-syncs, there being no NTP
         * client in this firmware. */
        now = esp_timer_get_time();
        if (now >= next_beat_us) {
            rest_status_out_t so;
            /* next_sleep_s / sleep_until are suppressed inside rest_post_status
             * while always_on; the 0 here is just the unused argument. */
            if (rest_post_status(current_rssi(), ip, EPD_WIDTH, EPD_HEIGHT,
                                 0, 0, FW_VERSION, &so, 8000) == REST_OK) {
                if (so.logs_upload) log_capture_upload();
                ota_log_flush_if_due();
#if defined(BOARD_OVERLAY_PARTIAL)
                /* proto2/touch3 calls are no-op stubs on a board without
                 * touch; values and patches still reach the overlay engine. */
                if (so.overlay_values[0]) {
                    overlay_ingest_values(so.overlay_values,
                                          strlen(so.overlay_values));
                    proto2_ingest_values(so.overlay_values,
                                         strlen(so.overlay_values));
                    touch3_ingest_values(so.overlay_values,
                                         strlen(so.overlay_values));
                }
                if (so.overlay_patches[0])
                    overlay_ingest_patches(so.overlay_patches,
                                           strlen(so.overlay_patches));
                proto2_note_clock(so.server_time, so.local_hh, so.local_mm);
                if (so.sync_obj[0])
                    proto2_note_sync(so.sync_obj, strlen(so.sync_obj));
#endif
                /* Keep the deep-sleep cadence current even though we are not
                 * using it: it is what we fall back to the instant always_on
                 * goes false, and it must not be stale when that happens. */
                if (so.sleep_interval_s > 0)
                    rest_config_set_sleep_s(so.sleep_interval_s);
                server_next_poll_s = so.next_poll_s;
                last_ok_us = esp_timer_get_time();
                /* The cadence actually in force, and where it came from. Worth
                 * a line per minute: next_poll_s overrides the configured
                 * awake cadence, so when a panel polls slower than Settings
                 * says, this is the difference between a firmware bug and the
                 * server still deriving the value from the sleep interval. */
                ESP_LOGI(TAG, "always-on: next_poll_s=%d, awake_poll_s=%d "
                              "-> polling every %d s",
                         (int)so.next_poll_s,
                         (int)rest_config_get()->awake_poll_s,
                         (int)awake_poll_s(server_next_poll_s));
            }
            next_beat_us = esp_timer_get_time() + (int64_t)AWAKE_HEARTBEAT_S * US;
        }

        /* ---- long-uptime guards ----
         * Deep sleep used to reset this device every cycle and hide leaks; it
         * may now run for months. */
        now = esp_timer_get_time();
        if (now >= next_heap_us) {
            ESP_LOGI(TAG, "always-on: uptime %lld min, free heap %u B (min %u B)",
                     (long long)(now / US / 60),
                     (unsigned)esp_get_free_heap_size(),
                     (unsigned)esp_get_minimum_free_heap_size());
            next_heap_us = now + (int64_t)AWAKE_HEAP_LOG_S * US;
        }
        if (now - last_ok_us > (int64_t)AWAKE_STALL_REBOOT_S * US) {
            /* Nothing has succeeded for half an hour while the link is up, so
             * the loop itself is wedged. A reset returns to always-on mode;
             * sitting here shows a stale frame for ever. */
            ESP_LOGE(TAG, "always-on: no successful exchange in %d s; restarting",
                     AWAKE_STALL_REBOOT_S);
            esp_restart();
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    /* Leaving always-on: a frame still waiting on the floor goes to the glass
     * now rather than being thrown away. The next thing this device does is
     * deep-sleep, so dropping it would strand the panel on older content until
     * the next wake -- the one case where honouring the floor costs more than
     * it protects. */
    if (pending.frame) {
        ESP_LOGI(TAG, "always-on: painting held frame %s before sleeping",
                 pending.fo.etag);
        frame_paint(&pending);
    }
#if defined(BOARD_HAS_TOUCH) && defined(BOARD_OVERLAY_PARTIAL)
    sse_stop();
#endif
    wifi_sta_stop();
}

/* Load-switch enables the firmware never uses (reTerminal mic rail on
 * GPIO38, the E1003 header rail on GPIO46) sit at their reset state through
 * deep sleep. Drive them low and hold them so a floating enable cannot leak
 * a rail on for the whole sleep; Seeed's ~14 uA figure was measured without
 * doing this, so the gain is a bench question, the safety is not.
 *
 * Pulls go off before the hold: a hold latches the pad as it stands, internal
 * pull-up included, and a pull-up into a pad driven low is ~70 uA each for
 * the whole sleep (server #327). */
static void sleep_park_rails(void)
{
#ifdef BOARD_SLEEP_DRIVE_LOW_MASK
    uint64_t mask = BOARD_SLEEP_DRIVE_LOW_MASK;
    for (int pin = 0; pin < 64; pin++) {
        if (!(mask & (1ULL << pin))) continue;
        gpio_hold_dis((gpio_num_t)pin);
        gpio_set_direction((gpio_num_t)pin, GPIO_MODE_OUTPUT);
        gpio_set_pull_mode((gpio_num_t)pin, GPIO_FLOATING);
        gpio_set_level((gpio_num_t)pin, 0);
        gpio_hold_en((gpio_num_t)pin);
    }
    gpio_deep_sleep_hold_en();
#endif
#ifdef BOARD_SLEEP_DRIVE_HIGH_MASK
    /* Pins that must stay HIGH through the sleep: a display controller's
     * reset and chip select on a panel that keeps showing its image only
     * while it is powered and left alone (the Waveshare RLCD 4.2). Driven
     * high BEFORE the old hold is released: a hold overrides the pad while
     * it is on, so the release hands over to a pad already at the level, and
     * a reset line never dips. This runs on every sleep, painted or not --
     * a wake that found its frame unchanged never touched the panel driver,
     * and without this its pins would isolate with everything else and the
     * image would be gone by the next wake. */
    uint64_t hmask = BOARD_SLEEP_DRIVE_HIGH_MASK;
    for (int pin = 0; pin < 64; pin++) {
        if (!(hmask & (1ULL << pin))) continue;
        gpio_set_direction((gpio_num_t)pin, GPIO_MODE_OUTPUT);
        gpio_set_pull_mode((gpio_num_t)pin, GPIO_FLOATING);
        gpio_set_level((gpio_num_t)pin, 1);
        gpio_hold_dis((gpio_num_t)pin);
        gpio_set_level((gpio_num_t)pin, 1);
        gpio_hold_en((gpio_num_t)pin);
    }
    gpio_deep_sleep_hold_en();
#endif
}

#if BOARD_RTC_POWER_OFF
/* Battery sleep as a power-off (M5Paper): program the RTC's countdown timer,
 * drop the main-rail latch and let the board switch itself off; the RTC's INT
 * line switches it back on when the timer runs out, which is what M5EPD's
 * shutdown(seconds) does. On battery the rail collapses within milliseconds
 * and nothing after the release runs. On USB the rail stays up, so this
 * returns, re-asserts the latch and the caller deep-sleeps on the SoC timer
 * as before; the RTC timer fires into an already-running board, and its flag
 * is cleared at the next boot. Falls back to deep sleep whenever the RTC
 * cannot be armed. */
static void rtc_power_off_or_return(int interval_s)
{
    if (!rtc_pcf8563_present()) {
        ESP_LOGW(TAG, "RTC absent; deep sleep instead of power-off");
        return;
    }
    uint32_t armed = rtc_pcf8563_arm_wake_timer((uint32_t)interval_s);
    if (armed == 0) {
        ESP_LOGW(TAG, "RTC timer arm failed; deep sleep instead of power-off");
        return;
    }
    ESP_LOGI(TAG, "on battery; powering off, RTC wakes in %u s", (unsigned)armed);
    vTaskDelay(pdMS_TO_TICKS(20));   /* let the log line out before the rail goes */
    power_latch_release();
    vTaskDelay(pdMS_TO_TICKS(500));
    /* Still here: an external supply is holding the rail up. */
    ESP_LOGI(TAG, "rail stayed up after the latch release (USB power?); "
                  "deep sleeping on the SoC timer");
    power_latch_hold();
}
#endif

/* Rails that must be ON while awake and that sleep_park_rails() turns off:
 * release the hold left by the last sleep and drive them high, before any
 * peripheral behind them is touched. The M5Paper's 5 V boost (GPIO5) is one.
 * BOARD_WAKE_DRIVE_LOW_MASK is the same for active-low enables, which a cold
 * boot would otherwise leave at their reset state until the first sleep parks
 * them (the Huessen frame's charger enables). No-op without a mask. */
static void rails_wake(void)
{
#ifdef BOARD_WAKE_DRIVE_HIGH_MASK
    uint64_t mask = BOARD_WAKE_DRIVE_HIGH_MASK;
    for (int pin = 0; pin < 64; pin++) {
        if (!(mask & (1ULL << pin))) continue;
        gpio_set_direction((gpio_num_t)pin, GPIO_MODE_OUTPUT);
        gpio_set_level((gpio_num_t)pin, 1);
        gpio_hold_dis((gpio_num_t)pin);
        gpio_set_level((gpio_num_t)pin, 1);
    }
#endif
#ifdef BOARD_WAKE_DRIVE_LOW_MASK
    uint64_t low_mask = BOARD_WAKE_DRIVE_LOW_MASK;
    for (int pin = 0; pin < 64; pin++) {
        if (!(low_mask & (1ULL << pin))) continue;
        gpio_set_direction((gpio_num_t)pin, GPIO_MODE_OUTPUT);
        gpio_set_level((gpio_num_t)pin, 0);
        gpio_hold_dis((gpio_num_t)pin);
        gpio_set_level((gpio_num_t)pin, 0);
    }
#endif
}

#ifdef NATIVE_UI
/* Set by native_deep_sleep(): the native UI decides for itself whether to stay
 * awake, and always wants a tap to wake it. */
static bool s_native_sleep;
#else
#define s_native_sleep false
#endif

#if defined(NATIVE_UI) && BOARD_HAS_TOUCH
/* The last heartbeat said quiet hours ask for touch to be off
 * (config.touch_quiet). The native UI arms its tap wake whatever touch_enabled
 * says, so without this it woke to a finger all night (#157). Kept in RAM:
 * every native wake hears the server before it sleeps, and one that does not
 * keeps its tap wake, which is the safe way to be wrong. */
static bool s_touch_quiet;
#else
#define s_touch_quiet false
#endif

static void sleep_forever_or_until_timer(void)
{
    buzzer_idle();   /* never leave the piezo driven across a sleep (#258) */
    /* Always-on power policy: server config opted this device out of deep sleep
     * (config.always_on, read on every /status poll). Runs until config or a
     * draining cell says otherwise, then falls through to the normal sleep
     * below on sleep_interval_s -- no reboot needed either way. */
    if (stays_awake(rest_config_get()) && !s_native_sleep) always_on_loop();

    /* Card off before every deep sleep (and before a dev-loop restart);
     * no-op when nothing is mounted. */
    deck_pre_sleep();
    led_prepare_sleep();
    sleep_park_rails();

    /* Decide between deep sleep (battery) and short-delay restart loop (dev):
     *   DEV_DISABLE_SLEEP defined -> always loop (dev override)
     *   DEV_FORCE_SLEEP   defined -> always deep-sleep, even on USB host
     *                                (exercise battery path while plugged in)
     *   otherwise -> auto-detect: USB host (laptop / SOF-emitter) loops, a
     *                bare USB charger / power bank does not emit SOFs and is
     *                treated as battery. */
    /* Close the double-tap window: once we're committing to sleep/loop, a
     * later single reset should start counting from zero again. */
    s_reset_taps = 0;

#if defined(DEV_DISABLE_SLEEP) && defined(DEV_FORCE_SLEEP)
#  error "DEV_DISABLE_SLEEP and DEV_FORCE_SLEEP are mutually exclusive"
#endif

    bool loop = false;
    const char *reason = NULL;

#ifdef DEV_DISABLE_SLEEP
    loop = true;
    reason = "DEV_DISABLE_SLEEP";
#elif defined(DEV_FORCE_SLEEP)
    /* Skip the USB-host check entirely; behave as if on battery. */
#elif SOC_USB_SERIAL_JTAG_SUPPORTED && !defined(BOARD_USB_SERIAL_JTAG_ABSENT)
    if (usb_serial_jtag_is_connected()) {
        loop = true;
        reason = "USB host detected";
    }
#else
    /* Classic ESP32: no USB-Serial-JTAG peripheral, so a connected laptop
     * cannot be detected. Default to the battery (deep-sleep) path; use
     * DEV_DISABLE_SLEEP to loop while iterating with the monitor open. */
#endif

    if (loop) {
        ESP_LOGI(TAG, "%s: software restart in %d s", reason, DEV_LOOP_INTERVAL_S);
        vTaskDelay(pdMS_TO_TICKS(DEV_LOOP_INTERVAL_S * 1000));
        wifi_sta_stop();   /* deauth before the restart; no-op if already down */
        esp_restart();
    }

    int interval = (s_sleep_override_s > 0) ? s_sleep_override_s : effective_sleep_s();
    if (s_sleep_override_s <= 0) {
        interval = collection_next_sleep_s(interval);
        /* Synchronized wake: when /status carried an absolute wake_at,
         * convert it to a delta HERE, at sleep entry, so the fetch +
         * paint time since the response doesn't push the wake late.
         * No-op without a target; a collection-shortened interval wins. */
        interval = wake_align_sleep_s(interval);
    }
#ifdef TESSERAE_BOARD_PAPERLESSPAPER_OPENPAPER_7
    memory_diag("sleep");
#endif
    ESP_LOGI(TAG, "on battery; deep sleep for %d s%s",
             interval,
             s_sleep_override_s > 0 ? " (retry backoff)"
               : (interval == SLEEP_INTERVAL_S) ? " (default)" : " (server-driven)");
    /* epd_sleep() already dropped the panel power rail; no extra cleanup
     * needed before going down. */
    /* Wake on any front button too (armed as one ext1 mask; no-op if the board
     * has none). A press wakes early and, via the button report, drives the
     * server action (refresh / rotate) on the next boot. See buttons.h. */
#if BOARD_HAS_TOUCH
    /* Fold the active-low touch INT into the button ext1 ANY_LOW mask when the
     * server enabled touch. In tap mode touch_prepare_sleep() leaves the GT911
     * scanning and latches TP_RST across sleep so the controller keeps its
     * address; with touch_wake "gesture" it parks the controller in gesture
     * mode and arms ext0 itself, and the mask below stays 0 (#327). Off by
     * default -> touch_wake_mask stays 0 and this is just the buttons. */
    uint64_t touch_wake_mask = 0;
    if ((rest_config_get()->touch_enabled || s_native_sleep) && !s_touch_quiet &&
        rest_config_get()->touch_wake_mode != TOUCH_WAKE_BUTTON) {
        touch_prepare_sleep(rest_config_get()->touch_wake_mode == TOUCH_WAKE_GESTURE);
        touch_wake_mask = touch_sleep_wake_mask();   /* 0 when INT is armed as ext0 */
    } else {
        /* Touch off is not the same as touch quiet: a digitiser on an ungated
         * rail keeps scanning through the whole sleep unless it is told to
         * stop, and until server #327 nothing told it. */
        touch_park_idle();
    }
    buttons_arm_ext1_with(touch_wake_mask);
#else
    buttons_arm_ext1();
#endif
    /* Drift-corrected program: the RTC slow clock's measured drift (learned
     * from the per-wake Date-header disciplines) trims the timer so a long
     * aligned sleep lands on the wall-clock instant, not ppm-late. Exactly
     * interval * 1e6 until a drift estimate exists. */
#if BOARD_RTC_POWER_OFF
    /* Off rather than asleep, but only on the plain server-driven interval:
     * the retry and outage paths (s_sleep_override_s) keep their state in RTC
     * RAM, which a power-off erases, and would reopen the setup portal on
     * every retry (#270). */
    if (s_sleep_override_s <= 0) rtc_power_off_or_return(interval);
#endif
    esp_sleep_enable_timer_wakeup(wake_align_timer_us(interval));
    power_latch_hold_through_sleep();   /* or the timer wakes nothing */
    esp_deep_sleep_start();
    /* not reached */
}

/* ---------- app ---------- */

static bool apply_ble_result(ble_setup_result_t result);

static bool registered_wifi_recovery_needed(void)
{
    const rest_config_t *cfg = rest_config_get();
    return !wifi_creds_present() &&
           rest_config_has_server() &&
           cfg->device_token[0];
}

static ble_setup_mode_t setup_ble_mode(void)
{
    if (registered_wifi_recovery_needed()) {
        ESP_LOGI(TAG, "saved registration found; BLE will repair Wi-Fi in place");
        return BLE_SETUP_MODE_MAINTENANCE;
    }
    return BLE_SETUP_MODE_NEW_DEVICE;
}

/* Painted once when an onboarded device gives up on the setup portal for
 * this outage, replacing the portal splash (whose SoftAP is about to go
 * away). The cached ETags are dropped and persisted so the first frame
 * after the network returns repaints instead of 304ing onto this screen. */
static void show_wifi_unavailable_screen(void)
{
    char body[160];
    /* The screen is painted once and stays through the whole outage, so it
     * gives both paces: it said "every 12 minutes" long after the retries had
     * slowed to every 30 (dmellok/tesserae#270). */
    snprintf(body, sizeof body,
             "Retrying every %d minutes, then every %d after %d hours. "
#if defined(BOARD_HAS_BUTTONS)
             "Press a button or restart the panel to open Wi-Fi setup.",
#else
             "Restart the panel to open Wi-Fi setup.",
#endif
             WIFI_OUTAGE_RETRY_SLEEP_S / 60, WIFI_OUTAGE_RETRY_SLOW_S / 60,
             WIFI_OUTAGE_BACKOFF_AFTER * WIFI_OUTAGE_RETRY_SLEEP_S / 3600);
    splash_show_message("Wi-Fi unavailable", body);
    rest_config_set_frame_etag("");
    rest_config_set_relay_etag("");
    esp_err_t err = rest_config_save();
    if (err != ESP_OK)
        ESP_LOGW(TAG, "could not persist the cleared ETags: %s", esp_err_to_name(err));
}

static void run_provisioning_then_reboot(const char *note)
{
    const char *portal_note = note;
    /* An automatically offered setup AP should not stay awake all night
     * when a nearby phone rejoins it. Manual and first setup stay idle-based. */
    bool outage_portal = s_wifi_fail_count >= WIFI_FAIL_AP_THRESHOLD &&
                         !s_outage_user_reopen &&
                         (rest_config_get()->device_token[0] || relay_ready());
    /* The portal is being offered now; outage mode starts again only if it
     * expires unused (below). */
    outage_clear();
    while (1) {
        ESP_LOGW(TAG, "opening captive portal%s%s",
                 portal_note ? ": " : "", portal_note ? portal_note : "");
        /* Bring the AP up FIRST (joinable in ~1-2 s), THEN paint the portal
         * splash. The user can use 192.168.4.1 immediately, or hold the board's
         * maintenance control to tear AP down and switch to Companion BLE. */
#if defined(TESSERAE_BOARD_PAPERLESSPAPER_OPENPAPER_L)
        ESP_LOGW(TAG, "painting portal splash before provisioning_begin");
        if (portal_note) splash_show_portal_note(portal_note);
        else             splash_show_portal();
#endif
        provisioning_begin();
        led_blink(100, 1000);             /* slow blink: portal open */
#if !defined(TESSERAE_BOARD_PAPERLESSPAPER_OPENPAPER_L)
        if (portal_note) splash_show_portal_note(portal_note);
        else             splash_show_portal();
#endif
        provisioning_result_t result = provisioning_serve(outage_portal);
        led_set(false);
        if (result == PROVISIONING_RESULT_SAVED) {
            ESP_LOGI(TAG, "creds saved; rebooting to use them");
            esp_restart();
            /* not reached */
        }
        if (result == PROVISIONING_RESULT_BLE_REQUESTED) {
            outage_portal = false;  /* physical setup request */
            ble_setup_result_t ble_result = ble_setup_run(
                setup_ble_mode(), BLE_SETUP_TIMEOUT_S);
            if (apply_ble_result(ble_result)) return;
            ESP_LOGW(TAG, "BLE setup ended without a saved configuration; returning to AP");
            portal_note = "Bluetooth ended; use AP";
            continue;
        }
        break;
    }

    /* Portal expired with no client ever joining (or no submission). An
     * onboarded device most likely got here through an outage (network
     * switched off overnight, router down for hours), not bad credentials.
     * Offer the portal once per outage, not on every retry: reopening it
     * each wake kept the SoftAP up for 15 of every 45 minutes and repainted
     * the panel each time, the likely cause of a PhotoPainter losing 7 % of
     * its battery in five hours (dmellok/tesserae#270). Paint a "Wi-Fi unavailable" screen
     * once, remember the outage in RTC memory, and retry the stored network
     * on a timer with the radio off in between; a successful connect ends
     * it, a power-on / RESET or a button press reopens setup. Only a
     * never-onboarded device powers down completely and requires a manual
     * RESET, since there the stored configuration itself is the likely
     * problem. The board's RESET button (chip EN line) causes a fresh boot
     * which re-enters the portal. */
    if (wifi_creds_present() &&
        (rest_config_get()->device_token[0] != '\0' || relay_ready())) {
        ESP_LOGW(TAG, "captive portal expired idle; not reopening it this outage, "
                      "retrying stored Wi-Fi every %d min", WIFI_OUTAGE_RETRY_SLEEP_S / 60);
        s_outage_portal_fp = wifi_creds_fingerprint();
        s_outage_retries = 0;
        show_wifi_unavailable_screen();
        s_sleep_override_s = WIFI_OUTAGE_RETRY_SLEEP_S;
        sleep_forever_or_until_timer();
        /* not reached */
    }
    ESP_LOGW(TAG, "captive portal expired idle; deep sleep until RESET button");
    led_prepare_sleep();
    sleep_park_rails();
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    /* No wake source at all, so on a latched board drop the rail: a real
     * power-off, not an indefinite trickle. No-op elsewhere. The boot's
     * fallback RTC timer goes first, or it would switch the board back on. */
#if BOARD_RTC_POWER_OFF
    rtc_pcf8563_disarm_wake_timer();
#endif
    power_latch_release();
    esp_deep_sleep_start();
    /* not reached */
}

/* Show the splash on a true cold boot -- power-on or RESET button. Skip
 * it on timer-wake (production sleep cycle) AND on software restart
 * (DEV_DISABLE_SLEEP / DEV_FORCE_SLEEP loop iterations), so we don't burn
 * 25-30 s of panel refresh on every quick test cycle.
 *
 * If we'll be going straight to the captive portal anyway (no creds), skip
 * the logo splash -- run_provisioning_then_reboot() paints the portal splash
 * instead, avoiding a wasted second ~30 s refresh on the no-creds path. */
static bool maybe_show_splash(esp_reset_reason_t reset_reason, bool has_creds)
{
#ifdef TESSERAE_BOARD_PAPERLESSPAPER_OPENPAPER_L
    /* The 13.3" dual-controller glass already needs a full refresh for the
     * real frame; a cold-boot logo costs another ~30 s and can leave one half
     * stale on this board. Skip the cosmetic logo and let the real frame paint. */
    return false;
#endif
    if (reset_reason != ESP_RST_POWERON && reset_reason != ESP_RST_EXT) {
        return false;
    }
    if (!has_creds) {
        return false;
    }
    ESP_LOGI(TAG, "cold boot; showing logo splash");
    splash_show_logo();
    return true;
}

/* The logo replaced the last frame on the glass. Forget the held ETags so
 * this cycle's fetch cannot 304 and leave the logo up until the dashboard
 * next changes (bench 2026-09-14: a RESET press on an EE03 with an unchanged
 * frame stayed on the logo for half an hour; firmware #21: a PaperS3 power
 * cycle did the same). Same treatment as the BLE maintenance screen; RAM
 * only, the paint stores the new ETag. A relay-only panel dedups on its own
 * relay ETag instead, so drop that one too (the button-wake path clears both
 * the same way).
 *
 * This MUST run after the boot's rest_config_load(): the load re-reads both
 * ETags from NVS, so clearing them before it (as maybe_show_splash did once
 * the splash moved ahead of the Wi-Fi start) silently undid the clear. Only
 * a boot that painted the logo calls this; a deep-sleep wake never does, so
 * a timer wake with the last frame still on the glass keeps its 304. */
static void forget_etags_after_splash(void)
{
    ESP_LOGI(TAG, "logo on glass; dropping the held ETags so the first fetch paints");
    rest_config_set_frame_etag("");
    rest_config_set_relay_etag("");
}

/* ---------- REST onboarding ---------- */

/* Sanity window for the wall clock (set from each REST response's Date header):
 * now must look like a real time before we ship a sleep_until in the status. */
#define EPOCH_REASONABLE_MIN 1700000000LL   /* 2023-11-14 */
#define EPOCH_REASONABLE_MAX 2200000000LL   /* 2039-09-13 */

/* Onboarding outcome, so the caller can give the right on-screen feedback. */
typedef enum {
    BOOTSTRAP_OK,           /* hold a token now -- continue the cycle          */
    BOOTSTRAP_PENDING,      /* server reachable, awaiting admin approval        */
    BOOTSTRAP_UNREACHABLE,  /* can't reach Tesserae / code rejected -> portal   */
} bootstrap_res_t;

/* Persisted onboarding-splash state (rest_config_get/set_ui_state), so a status
 * splash repaints only on a real transition -- not on every retry wake or, on
 * USB dev power, every software-restart loop while the state is unchanged. */
enum { UI_NONE = 0, UI_PENDING = 1, UI_CONNECTED = 2 };

/* First-boot onboarding: obtain a device token. On a non-OK result a backoff is
 * written to rest_config's sleep_s and a short human reason into `note` (for the
 * portal subtitle on UNREACHABLE, or the message body on PENDING). Zero-touch
 * discover/claim by default (admin clicks Register in Tesserae, no typing on the
 * device); a stored pairing code opts into strict admin-gated register. Ported
 * from tesserae-device-pico-bin main.c rest_bootstrap(). */
static bootstrap_res_t rest_bootstrap(uint16_t pw, uint16_t ph, const char *mac,
                                      bool *dirty, char *note, size_t note_sz)
{
    const rest_config_t *c = rest_config_get();
    if (c->device_token[0] != '\0') return BOOTSTRAP_OK;   /* already bootstrapped */

    if (c->pairing_code[0] != '\0') {
        rest_register_out_t ro;
        rest_status_t rs = rest_register(pw, ph, mac, FW_VERSION, &ro, 10000);
        if (rs == REST_OK) {
            rest_config_set_device_token(ro.token);
            /* Adopt the server's canonical device id (MAC-matched; the token is
             * bound to it -- frame/status URLs must use it or the server 403s). */
            if (ro.device_id[0] && strcmp(ro.device_id, rest_config_device_id()) != 0)
                rest_config_set_device_id(ro.device_id);
            rest_config_set_pairing("");            /* one-shot; clear on success */
            if (ro.sleep_interval_s > 0) rest_config_set_sleep_s(ro.sleep_interval_s);
            if (ro.button_wake_s >= 0) rest_config_set_button_wake_s(ro.button_wake_s);
            *dirty = true;
            ESP_LOGI(TAG, "registered via pairing code; token stored (id=%s)",
                     rest_config_device_id());
            return BOOTSTRAP_OK;
        }
        int32_t backoff = (c->sleep_s > 0) ? c->sleep_s : 900;
        bootstrap_res_t res = BOOTSTRAP_UNREACHABLE;
        if (rs == REST_UNAUTH || rs == REST_FORBIDDEN) {
            backoff = 3600;
            ESP_LOGW(TAG, "register rejected (%d); sleeping 1h to re-pair", rs);
            snprintf(note, note_sz, "Pairing code rejected");   /* -> portal */
        } else if (rs == REST_RATELIMIT) {
            backoff = (ro.retry_after_s > 0) ? ro.retry_after_s : 3600;
            ESP_LOGW(TAG, "register rate-limited; backoff %lds", (long)backoff);
            snprintf(note, note_sz, "Tesserae is busy; it will keep retrying.");
            res = BOOTSTRAP_PENDING;
        } else {
            ESP_LOGW(TAG, "register failed (%d); retry next cycle", rs);
            snprintf(note, note_sz, "Can't reach the server");   /* -> portal */
        }
        rest_config_set_sleep_s(backoff);
        return res;
    }

    /* Zero-touch: announce via discover and claim the token once the admin
     * clicks Register. Retried every wake, by design (no caching). */
    rest_discover_out_t dd;
    rest_status_t ds = rest_discover(pw, ph, mac, FW_VERSION, &dd, 10000);
    if (ds == REST_OK && dd.registered) {
        rest_config_set_device_token(dd.token);
        if (dd.device_id[0] && strcmp(dd.device_id, rest_config_device_id()) != 0) {
            ESP_LOGI(TAG, "adopting server device id '%s' (was '%s')",
                     dd.device_id, rest_config_device_id());
            rest_config_set_device_id(dd.device_id);
        }
        if (dd.sleep_interval_s > 0) rest_config_set_sleep_s(dd.sleep_interval_s);
        *dirty = true;
        ESP_LOGI(TAG, "claimed token via discover; bootstrap complete (id=%s)",
                 rest_config_device_id());
        return BOOTSTRAP_OK;
    }
    int32_t backoff;
    bootstrap_res_t res;
    if (ds == REST_OK) {            /* registered:false, awaiting admin Register */
        backoff = (dd.retry_after_s > 0) ? dd.retry_after_s : 30;
        ESP_LOGI(TAG, "discovered, waiting for admin to Register; retry in %lds",
                 (long)backoff);
        snprintf(note, note_sz, "Approve this device in Tesserae, Settings > Devices.");
        res = BOOTSTRAP_PENDING;
    } else if (ds == REST_RATELIMIT) {
        backoff = (dd.retry_after_s > 0) ? dd.retry_after_s : 60;
        ESP_LOGW(TAG, "discover rate-limited; backoff %lds", (long)backoff);
        snprintf(note, note_sz, "Tesserae is busy; it will keep retrying.");
        res = BOOTSTRAP_PENDING;
    } else {
        backoff = 30;   /* unreachable (e.g. wrong server URL): send to portal */
        ESP_LOGW(TAG, "discover failed (%d); retry in %lds", ds, (long)backoff);
        snprintf(note, note_sz, "Can't reach the server");
        res = BOOTSTRAP_UNREACHABLE;
    }
    rest_config_set_sleep_s(backoff);
    return res;
}

#if TESSERAE_GRAY_STREAM
/* ---------- streamed grey (dual-depth boards with no PSRAM) ----------
 *
 * One request, two outcomes, chosen from the Content-Length the server sends:
 * a mono frame is buffered exactly as before, and a grey frame is painted as
 * it arrives. The driver splits each 2bpp row into two 1bpp planes. Drivers
 * that must write the planes in sequence keep the second (EPD_BUF_BYTES);
 * row-addressable drivers can send both as they receive each row.
 *
 * Fetch and paint are therefore one step for grey here, which the buffered
 * path's hold-then-paint cannot be. A caller that may not paint yet (the
 * always-on refresh floor) says so with may_paint = false: the body is dropped
 * at its first chunk, nothing is stored, and since the ETag is only saved by a
 * paint, the next poll is offered the same frame again.
 *
 * A short or failed body abandons without a refresh, so the glass keeps its
 * previous image. */
typedef enum {
    GRAY_FETCH_BUFFERED,   /* not a streamed frame: `img` holds the body */
    GRAY_FETCH_PAINTED,    /* grey frame streamed and refreshed */
    GRAY_FETCH_DEFERRED,   /* grey frame offered while painting was not allowed */
    GRAY_FETCH_FAILED,
} gray_fetch_t;

#define GRAY_ROW_IN_BYTES   ((size_t)EPD_WIDTH / 4)   /* one 2bpp frame row */
#define GRAY_ROW_OUT_BYTES  ((size_t)EPD_WIDTH / 8)   /* one 1bpp plane row */

typedef struct {
    bool     may_paint;
    bool     deferred;
    bool     begun;      /* the panel is inside the grey transfer */
    bool     bad;
    uint8_t *plane2;     /* optional EPD_BUF_BYTES for sequential-plane drivers */
    size_t   total;      /* body bytes accepted so far */
    size_t   fill;       /* bytes of the current row collected */
    int      y;          /* rows handed to the panel */
    uint8_t  row[GRAY_ROW_IN_BYTES];
} gray_stream_t;

static esp_err_t gray_stream_sink(void *user, const uint8_t *data, size_t len,
                                  int64_t content_length)
{
    gray_stream_t *c = user;
    (void)content_length;   /* image_fetch_split() only splits an exact match */
    if (c->bad || c->deferred) return ESP_FAIL;
    if (!c->begun) {
        if (!c->may_paint) {
            c->deferred = true;
            return ESP_FAIL;
        }
        if (epd_gray_stream_buffers_plane2()) {
            c->plane2 = heap_caps_malloc(EPD_BUF_BYTES, TESSERAE_FB_CAPS);
            if (!c->plane2) {
                ESP_LOGE(TAG, "grey stream: no %u B for the second plane "
                         "(free %u B, largest block %u B)", (unsigned)EPD_BUF_BYTES,
                         (unsigned)heap_caps_get_free_size(TESSERAE_FB_CAPS),
                         (unsigned)heap_caps_get_largest_free_block(TESSERAE_FB_CAPS));
                c->bad = true;
                return ESP_FAIL;
            }
        }
        ESP_LOGI(TAG, "grey frame: streaming into the panel as it downloads");
        if (!panel_port_ready()) {
            c->bad = true;
            return ESP_FAIL;
        }
        epd_init();
        if (!epd_gray_stream_begin()) {
            ESP_LOGE(TAG, "panel refused a streamed grey frame");
            epd_sleep();
            c->bad = true;
            return ESP_FAIL;
        }
        c->begun = true;
    }
    if (c->total + len > (size_t)EPD_GRAY_BUF_BYTES) {
        ESP_LOGE(TAG, "grey frame body exceeds %u bytes; refusing to paint",
                 (unsigned)EPD_GRAY_BUF_BYTES);
        c->bad = true;
        return ESP_FAIL;
    }
    while (len) {
        size_t n = GRAY_ROW_IN_BYTES - c->fill;
        if (n > len) n = len;
        memcpy(c->row + c->fill, data, n);
        c->fill  += n;
        c->total += n;
        data     += n;
        len      -= n;
        if (c->fill == GRAY_ROW_IN_BYTES) {
            uint8_t *plane2_row = c->plane2
                ? c->plane2 + (size_t)c->y * GRAY_ROW_OUT_BYTES : NULL;
            if (!epd_gray_stream_row(c->row, c->y, plane2_row)) {
                ESP_LOGE(TAG, "panel refused grey frame row %d", c->y);
                c->bad = true;
                return ESP_FAIL;
            }
            c->y++;
            c->fill = 0;
        }
    }
    return ESP_OK;
}

static gray_fetch_t frame_fetch_gray_aware(const char *url, bool may_paint,
                                           fetched_image_t *img)
{
    if (!epd_supports_gray_stream())
        return image_fetch(url, img) == ESP_OK ? GRAY_FETCH_BUFFERED
                                               : GRAY_FETCH_FAILED;

    gray_stream_t c = { .may_paint = may_paint };
    bool split = false;
    esp_err_t err = image_fetch_split(url, NULL, img, EPD_GRAY_BUF_BYTES,
                                      gray_stream_sink, &c, &split);
    if (!split)
        return err == ESP_OK ? GRAY_FETCH_BUFFERED : GRAY_FETCH_FAILED;

    if (c.deferred) {
        ESP_LOGI(TAG, "grey frame is waiting on the panel refresh floor; "
                      "it will be fetched again on a later poll");
        return GRAY_FETCH_DEFERRED;
    }
    bool ok = err == ESP_OK && !c.bad && c.begun &&
              c.total == (size_t)EPD_GRAY_BUF_BYTES;
    if (c.begun) {
        if (ok)
            ESP_LOGI(TAG, "grey frame: %u bytes in; refreshing", (unsigned)c.total);
        else
            ESP_LOGE(TAG, "grey frame incomplete (%u of %u bytes, err %s); "
                     "leaving the current image", (unsigned)c.total,
                     (unsigned)EPD_GRAY_BUF_BYTES, esp_err_to_name(err));
        ok = epd_gray_stream_end(c.plane2, ok);
        epd_sleep();
    }
    free(c.plane2);
    return ok ? GRAY_FETCH_PAINTED : GRAY_FETCH_FAILED;
}
#endif /* TESSERAE_GRAY_STREAM */

/* Fetch the current frame and paint it if the server returned a new one. Used
 * inside the touch-linger and button-wake windows and by the always-on loop,
 * where WiFi is kept up so repeated interactions don't pay reconnect/boot
 * latency. Any touch/button params must already be set on the REST client.
 * Returns true if a new frame was painted. */
/* Fetch + decode the current frame. True means `out` owns a frame that must
 * eventually reach frame_paint() or frame_discard(). False covers 304, 204 and
 * every error alike: nothing new, nothing allocated.
 *
 * held_etag, when non-NULL, is the etag of a frame already fetched and waiting
 * on the repaint floor. It exists because If-None-Match necessarily carries the
 * etag of what is ON THE GLASS, not what we are holding -- that is what lets a
 * held frame be superseded safely. The consequence is that every poll during a
 * deferral is a 200 for the frame we already have, and on this panel that is
 * 1.3 MB re-downloaded per poll. Comparing etags before touching the body turns
 * that back into metadata-only round trips. */
static bool frame_fetch(const char *server_url, const char *held_etag,
                        pending_frame_t *out, bool may_paint, bool *painted)
{
    memset(out, 0, sizeof *out);
    if (painted) *painted = false;
    if (rest_get_frame(&out->fo, 8000) != REST_OK) return false;
    if (held_etag && held_etag[0] && out->fo.etag[0] &&
        strcmp(held_etag, out->fo.etag) == 0)
        return false;   /* already holding exactly this frame */
    /* A 200 body carries the freshest button_wake_s; adopt it mid-window too. */
    if (out->fo.button_wake_s >= 0)
        rest_config_set_button_wake_s(out->fo.button_wake_s);
    char fullurl[512];
    resolve_url(server_url, out->fo.url, fullurl, sizeof fullurl);
    fetched_image_t img;
#if TESSERAE_GRAY_STREAM
    switch (frame_fetch_gray_aware(fullurl, may_paint, &img)) {
    case GRAY_FETCH_BUFFERED:
        break;
    case GRAY_FETCH_PAINTED:
        /* On the glass already: what frame_paint() does after its paint.
         * Nothing is left to hold, so this reports "no pending frame". */
        if (out->fo.etag[0]) rest_config_set_frame_etag(out->fo.etag);
        proto2_frame_painted(out->fo.etag);
        touch3_after_paint(out->fo.etag);
        if (painted) *painted = true;
        return false;
    default:
        return false;
    }
#else
    (void)may_paint;
    if (image_fetch(fullurl, &img) != ESP_OK) return false;
#endif
    if (image_decode_to_frame(&img, fullurl, &out->frame, &out->frame_len) != ESP_OK)
        out->frame = NULL;
    free(img.data);
    if (!out->frame) return false;
    /* "Downloaded" hooks fire here, not at paint time: they re-anchor specs to
     * the new digest, which the overlay and touch engines need as soon as the
     * bytes exist, whether or not the floor lets us paint yet. */
    overlay_frame_downloaded(out->fo.etag);
    proto2_frame_downloaded(out->fo.etag, out->fo.manifest_digest,
                            out->fo.manifest_url);
    touch3_frame_downloaded(out->fo.etag, out->fo.layout_digest);
    return true;
}

/* Put a fetched frame on the glass and release it. Consumes `p`. */
static void frame_paint(pending_frame_t *p)
{
    if (!panel_port_ready()) {
        /* Nothing reached the glass: keep the old ETag so the next wake
         * fetches and tries this frame again. */
        free(p->frame);
        p->frame = NULL;
        return;
    }
    epd_init();
    /* v3 draws its controls INTO the frame the server left blank there, so one
     * refresh shows image + controls together (touch-v3 firmware-spec §4). */
    touch3_compose(p->frame);
    epd_display_frame(p->frame, p->frame_len);
    epd_sleep();
    /* The etag is stored HERE rather than at fetch time, which is what makes a
     * deferred frame safe: a frame that was fetched and then superseded before
     * it ever reached the glass must not leave its etag behind as the thing we
     * send If-None-Match for. */
    if (p->fo.etag[0]) rest_config_set_frame_etag(p->fo.etag);
    /* Keep the overlay buffers current so follow-up echoes and schema-2
     * patch applications in this same linger window composite onto the
     * frame actually on glass (frame freed only after the copy). */
    overlay_after_paint(p->frame, p->fo.etag);
    proto2_frame_painted(p->fo.etag);   /* server-wins: clears the ledger */
    touch3_after_paint(p->fo.etag);     /* note the layout on glass, reset hygiene */
    free(p->frame);
    p->frame = NULL;
}

/* Release a fetched frame without painting it (superseded while held). */
static void frame_discard(pending_frame_t *p)
{
    free(p->frame);
    p->frame = NULL;
}

static bool fetch_and_paint_current(const char *server_url)
{
    pending_frame_t p;
    bool painted = false;
    if (!frame_fetch(server_url, NULL, &p, true, &painted)) return painted;
    frame_paint(&p);
    return true;
}

#ifdef TESSERAE_STREAM_FRAMES
/* ---------- streamed paint (boards with no RAM for a frame) ----------
 *
 * The paperlesspaper OpenPaper L's 960000-byte frame cannot be held on its
 * PSRAM-less ESP32-C6, so the download goes straight into the panel: the
 * HTTP body is collected EPD_STREAM_ROWS rows at a time and each block is
 * written into the controllers' RAM through the driver's stream_rows (partial
 * windows), and only once the whole body has arrived, byte-exact, is the
 * refresh triggered. Fetch and paint are therefore one step here, radio up
 * throughout; the frame_fetch / frame_paint split above (always-on, deferred
 * paints, relay, deck cache) needs a buffer and does not apply on this tier.
 *
 * A wrong Content-Length refuses before the first byte reaches the panel; a
 * short body abandons without a refresh (stream_end(false)), so the glass
 * keeps its previous image either way. */
typedef struct {
    uint8_t *block;         /* EPD_STREAM_ROWS rows of panel-native bytes */
    size_t   block_bytes;
    size_t   fill;          /* bytes in the block so far */
    size_t   total;         /* bytes accepted from the body so far */
    int      y;             /* panel row the next block starts at */
    bool     bad;           /* refused; drop everything after */
#if defined(TESSERAE_BOARD_PAPERLESSPAPER_OPENPAPER_L)
    size_t   nonwhite[2];   /* [0] = left half, [1] = right half */
#endif
} stream_ctx_t;

#define STREAM_ROW_BYTES ((size_t)EPD_BUF_BYTES / EPD_HEIGHT)

#if defined(TESSERAE_BOARD_PAPERLESSPAPER_OPENPAPER_L)
/* Scan whole rows of the filled block and tally non-white bytes per frame
 * half. A packed byte is 0x11 when both of its pixels are white. */
static void stream_scan(stream_ctx_t *c, size_t nbytes)
{
    const size_t HALF = STREAM_ROW_BYTES / 2;
    size_t rows = nbytes / STREAM_ROW_BYTES;
    for (size_t r = 0; r < rows; r++) {
        const uint8_t *row = c->block + r * STREAM_ROW_BYTES;
        for (size_t b = 0; b < STREAM_ROW_BYTES; b++)
            if (row[b] != 0x11) c->nonwhite[b < HALF ? 0 : 1]++;
    }
}
#endif

static esp_err_t stream_sink(void *user, const uint8_t *data, size_t len,
                             int64_t content_length)
{
    stream_ctx_t *c = user;
    if (c->bad) return ESP_FAIL;
    if (c->total == 0 && content_length > 0 &&
        content_length != (int64_t)EPD_BUF_BYTES) {
        ESP_LOGE(TAG, "frame size mismatch: Content-Length %lld, expected %u; "
                 "refusing to paint", (long long)content_length,
                 (unsigned)EPD_BUF_BYTES);
        c->bad = true;
        return ESP_FAIL;
    }
    if (c->total + len > (size_t)EPD_BUF_BYTES) {
        ESP_LOGE(TAG, "frame body exceeds %u bytes; refusing to paint",
                 (unsigned)EPD_BUF_BYTES);
        c->bad = true;
        return ESP_FAIL;
    }
    while (len) {
        size_t n = c->block_bytes - c->fill;
        if (n > len) n = len;
        memcpy(c->block + c->fill, data, n);
        c->fill  += n;
        c->total += n;
        data     += n;
        len      -= n;
        if (c->fill == c->block_bytes) {
#if defined(TESSERAE_BOARD_PAPERLESSPAPER_OPENPAPER_L)
            stream_scan(c, c->fill);
#endif
            if (!epd_stream_rows(c->block, c->y, EPD_STREAM_ROWS)) {
                c->bad = true;
                return ESP_FAIL;
            }
            c->y   += EPD_STREAM_ROWS;
            c->fill = 0;
        }
    }
    return ESP_OK;
}

static bool stream_fetch_and_paint(const char *url)
{
    stream_ctx_t c = {0};
    c.block_bytes = (size_t)EPD_STREAM_ROWS * STREAM_ROW_BYTES;
    c.block = heap_caps_malloc(c.block_bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!c.block) {
        ESP_LOGE(TAG, "OOM allocating %u-byte stream block", (unsigned)c.block_bytes);
        return false;
    }

    if (!panel_port_ready()) {
        free(c.block);
        return false;
    }
    epd_init();
    if (!epd_stream_begin()) {
        ESP_LOGE(TAG, "panel refused a streamed frame");
        epd_sleep();
        free(c.block);
        return false;
    }

    ESP_LOGI(TAG, "streaming frame into the panel (%d-row blocks)...", EPD_STREAM_ROWS);
    size_t received = 0;
    esp_err_t err = image_fetch_to_sink(url, NULL, stream_sink, &c, &received);
    bool ok = (err == ESP_OK) && !c.bad && c.total == (size_t)EPD_BUF_BYTES;
    if (ok && c.fill) {
        /* Trailing partial block (only when EPD_HEIGHT is not a multiple of
         * EPD_STREAM_ROWS). Whole rows by construction: total == EPD_BUF_BYTES. */
#if defined(TESSERAE_BOARD_PAPERLESSPAPER_OPENPAPER_L)
        stream_scan(&c, c.fill);
#endif
        ok = epd_stream_rows(c.block, c.y, (int)(c.fill / STREAM_ROW_BYTES));
    }
    if (ok) {
        ESP_LOGI(TAG, "streamed %u bytes; refreshing (~30 s)...", (unsigned)c.total);
#if defined(TESSERAE_BOARD_PAPERLESSPAPER_OPENPAPER_L)
        ESP_LOGI(TAG, "frame halves: non-white bytes left=%u right=%u "
                 "(a blank half means the frame itself is blank there)",
                 (unsigned)c.nonwhite[0], (unsigned)c.nonwhite[1]);
#endif
    } else {
        ESP_LOGE(TAG, "streamed frame incomplete (%u of %u bytes, err %s); "
                 "leaving the current image", (unsigned)c.total,
                 (unsigned)EPD_BUF_BYTES, esp_err_to_name(err));
    }
    epd_stream_end(ok);
    epd_sleep();
    free(c.block);
    return ok;
}

#if defined(TESSERAE_BOARD_PAPERLESSPAPER_OPENPAPER_L)
#define OPENPAPER_L_CACHE_MAGIC 0x4f504c46u
#define OPENPAPER_L_FRAME_RETRIES 2
#define OPENPAPER_L_RETRY_DELAY_MS 750
#define OPENPAPER_L_PAINT_SETTLE_MS 250
#define OPENPAPER_L_RADIO_QUIET_SLEEP_US 1000000ULL
#define OPENPAPER_L_PANEL_OFF_SETTLE_MS 500

typedef struct {
    uint32_t magic;
    uint32_t size;
    uint8_t backend;
    char etag[80];
    char part_label[17];    /* the app slot holding the frame, OTA_SLOT backend only */
    uint32_t crc;           /* CRC-32 of the frame as downloaded */
} openpaper_l_cache_state_t;

typedef enum {
    OPENPAPER_L_CACHE_NONE = 0,
    OPENPAPER_L_CACHE_EXT_FLASH = 1,
    OPENPAPER_L_CACHE_OTA_SLOT = 2,
} openpaper_l_cache_backend_t;

RTC_NOINIT_ATTR static openpaper_l_cache_state_t s_openpaper_l_cache;

static spi_device_handle_t s_openpaper_l_flash;
static bool s_openpaper_l_flash_ready;
static bool s_openpaper_l_flash_bus_inited;

typedef struct {
    openpaper_l_cache_backend_t backend;
    const esp_partition_t *part;
    size_t offset;
    size_t total;
    uint32_t crc;
    bool bad;
} openpaper_l_cache_sink_t;

/* The fallback cache borrows the app slot that is NOT running, the one the
 * next OTA would be written to, so OTA keeps working: the running app is
 * never touched, and an update simply overwrites a stale frame. It is refused
 * while that slot still matters as an app: the running image is on its first,
 * unconfirmed boot (the other slot is the rollback target), or an update has
 * been staged there and the reboot into it has not happened yet. */
static const esp_partition_t *openpaper_l_cache_partition(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (!running) return NULL;
#if CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
    esp_ota_img_states_t st;
    if (esp_ota_get_state_partition(running, &st) == ESP_OK &&
        st == ESP_OTA_IMG_PENDING_VERIFY) {
        ESP_LOGW(TAG, "running image not confirmed yet; keeping the other slot "
                 "as its rollback target");
        return NULL;
    }
#endif
    const esp_partition_t *boot = esp_ota_get_boot_partition();
    if (boot && boot != running) {
        ESP_LOGW(TAG, "an update is staged in '%s'; not caching over it",
                 boot->label);
        return NULL;
    }
    const esp_partition_t *spare = esp_ota_get_next_update_partition(NULL);
    if (!spare || spare == running) return NULL;
    return spare;
}

static esp_err_t openpaper_l_flash_txrx(const uint8_t *tx, uint8_t *rx, size_t len)
{
    spi_transaction_t t = {
        .length = len * 8,
        .tx_buffer = tx,
        .rx_buffer = rx,
    };
    return spi_device_polling_transmit(s_openpaper_l_flash, &t);
}

static esp_err_t openpaper_l_flash_cmd(uint8_t cmd)
{
    return openpaper_l_flash_txrx(&cmd, NULL, 1);
}

static esp_err_t openpaper_l_flash_wait_ready(void)
{
    uint8_t tx[2] = {0x05, 0x00};
    uint8_t rx[2] = {0};
    /* A page program finishes in well under a millisecond and a block erase
     * in a few hundred, so poll finely at first and only yield to the
     * scheduler once the part has been busy for a while; a fixed 10 ms sleep
     * per page made a 960000-byte frame take 50 s to write. */
    const int64_t start = esp_timer_get_time();
    const int64_t deadline = start + 30000000LL;
    do {
        esp_err_t err = openpaper_l_flash_txrx(tx, rx, sizeof tx);
        if (err != ESP_OK) return err;
        if ((rx[1] & 0x01) == 0) return ESP_OK;
        if (esp_timer_get_time() - start < 4000) esp_rom_delay_us(50);
        else vTaskDelay(1);
    } while (esp_timer_get_time() < deadline);
    return ESP_ERR_TIMEOUT;
}

static esp_err_t openpaper_l_flash_write_enable(void)
{
    esp_err_t err = openpaper_l_flash_cmd(0x06);
    if (err != ESP_OK) return err;
    uint8_t tx[2] = {0x05, 0x00};
    uint8_t rx[2] = {0};
    err = openpaper_l_flash_txrx(tx, rx, sizeof tx);
    if (err != ESP_OK) return err;
    return (rx[1] & 0x02) ? ESP_OK : ESP_FAIL;
}

static esp_err_t openpaper_l_flash_read_jedec(uint8_t id[3])
{
    uint8_t tx[4] = {0x9f, 0, 0, 0};
    uint8_t rx[4] = {0};
    esp_err_t err = openpaper_l_flash_txrx(tx, rx, sizeof tx);
    if (err == ESP_OK) memcpy(id, &rx[1], 3);
    return err;
}

/* Park the other chip select on the shared bus. The SD card's select is a
 * USB pad with no pull once the PHY is off; floating, the card answers the
 * clock and holds MISO low, and every flash read comes back as zeros. */
static void openpaper_l_bus_deselect_sd(void)
{
    gpio_config_t out = {
        .intr_type = GPIO_INTR_DISABLE,
        .mode = GPIO_MODE_OUTPUT,
        .pin_bit_mask = (1ULL << OPENPAPER_L_SD_CS),
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
    };
    gpio_config(&out);
    gpio_set_level(OPENPAPER_L_SD_CS, 1);
}

static spi_device_handle_t s_openpaper_l_sd_raw;   /* no chip select, 400 kHz */

/* Put the SD NAND into SPI mode. It powers up in SD-bus mode every time the
 * display rail comes on, and in that mode it listens on its command line,
 * which is the bus MOSI, and answers on it whenever a passing bit pattern
 * looks like a valid command: a frame streamed to the panel is megabytes of
 * such patterns. CMD0 with its select low moves it to SPI mode, where it
 * stays silent unless selected. The vendor firmware gets the same from its
 * SD library's begin(). Requires the SPI bus to be up and the rail on. */
static void openpaper_l_sd_quiesce(void)
{
    if (!s_openpaper_l_sd_raw) {
        spi_device_interface_config_t dev = {
            .clock_speed_hz = 400 * 1000,
            .mode = 0,
            .spics_io_num = -1,
            .queue_size = 1,
        };
        if (spi_bus_add_device(EPD_SPI_HOST, &dev, &s_openpaper_l_sd_raw) != ESP_OK) {
            s_openpaper_l_sd_raw = NULL;
            ESP_LOGW(TAG, "sd nand: could not add a bus device; left in SD mode");
            return;
        }
    }
    openpaper_l_bus_deselect_sd();
    uint8_t r1 = 0xFF;
    /* A card just powered answers 0x7f or nothing to the first CMD0 when it
     * has not finished its own power-up; give it a few goes 10 ms apart. */
    for (int attempt = 1; attempt <= 4; attempt++) {
        uint8_t ff[10]; memset(ff, 0xFF, sizeof ff);
        spi_transaction_t t = { .length = sizeof ff * 8, .tx_buffer = ff };
        spi_device_polling_transmit(s_openpaper_l_sd_raw, &t);   /* 80 clocks, deselected */
        gpio_set_level(OPENPAPER_L_SD_CS, 0);
        uint8_t cmd0[6] = {0x40, 0, 0, 0, 0, 0x95};
        spi_transaction_t c = { .length = sizeof cmd0 * 8, .tx_buffer = cmd0 };
        spi_device_polling_transmit(s_openpaper_l_sd_raw, &c);
        r1 = 0xFF;
        for (int i = 0; i < 8 && (r1 & 0x80); i++) {
            uint8_t tx = 0xFF, rx = 0xFF;
            spi_transaction_t r = { .length = 8, .tx_buffer = &tx, .rx_buffer = &rx };
            spi_device_polling_transmit(s_openpaper_l_sd_raw, &r);
            r1 = rx;
        }
        gpio_set_level(OPENPAPER_L_SD_CS, 1);
        uint8_t one = 0xFF;
        spi_transaction_t e = { .length = 8, .tx_buffer = &one };
        spi_device_polling_transmit(s_openpaper_l_sd_raw, &e);
        if (r1 == 0x01) {
            ESP_LOGI(TAG, "sd nand: CMD0 -> R1 0x01 (idle, SPI mode) on attempt %d", attempt);
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    ESP_LOGW(TAG, "sd nand: CMD0 -> R1 0x%02x after 4 attempts (%s); it may still answer on the bus",
             r1, r1 == 0xFF ? "no answer" : "unexpected");
}

/* The SD NAND that shares the bus is powered from the display rail; raise
 * it before any flash transfer so the unpowered chip cannot clamp MISO, and
 * settle the freshly powered chip into SPI mode. Returns true when it
 * raised the rail (so a caller that only probed can drop it again). */
static bool openpaper_l_bus_power_rail(void)
{
    gpio_config_t out = {
        .intr_type = GPIO_INTR_DISABLE,
        .mode = GPIO_MODE_OUTPUT,
        .pin_bit_mask = (1ULL << EPD_PIN_PWR),
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
    };
    gpio_config(&out);
    /* Read the driven level from the output register: gpio_get_level() on an
     * output-only pad reads its disabled input buffer, which is always 0, and
     * that re-settled the rail (100 ms plus a CMD0) on every flash transfer. */
    if ((REG_READ(GPIO_OUT_REG) >> EPD_PIN_PWR) & 1u) return false;
    gpio_set_level(EPD_PIN_PWR, 1);
    vTaskDelay(pdMS_TO_TICKS(EPD_PWR_SETTLE_MS));
    openpaper_l_sd_quiesce();
    return true;
}

static bool openpaper_l_flash_init(void)
{
    if (s_openpaper_l_flash_ready) { openpaper_l_bus_power_rail(); return true; }
    openpaper_l_bus_deselect_sd();
    if (!s_openpaper_l_flash_bus_inited) {
        spi_bus_config_t bus = {
            .mosi_io_num = EPD_PIN_MOSI,
            .miso_io_num = OPENPAPER_L_FLASH_MISO,
            .sclk_io_num = EPD_PIN_SCLK,
            .quadwp_io_num = -1,
            .quadhd_io_num = -1,
            .max_transfer_sz = 4096,
        };
        esp_err_t err = spi_bus_initialize(EPD_SPI_HOST, &bus, SPI_DMA_CH_AUTO);
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(TAG, "external flash spi bus init failed: %s", esp_err_to_name(err));
            return false;
        }
        s_openpaper_l_flash_bus_inited = true;
    }
    openpaper_l_bus_power_rail();
    spi_device_interface_config_t dev = {
        .clock_speed_hz = EPD_SPI_HZ,
        .mode = 0,
        .spics_io_num = OPENPAPER_L_FLASH_CS,
        .queue_size = 1,
    };
    esp_err_t err = spi_bus_add_device(EPD_SPI_HOST, &dev, &s_openpaper_l_flash);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "external flash add device failed: %s", esp_err_to_name(err));
        return false;
    }
    /* Release from deep power-down (0xAB) in case the previous firmware or a
     * warm reset left the part asleep; a part that is awake ignores it. */
    openpaper_l_flash_cmd(0xAB);
    esp_rom_delay_us(50);
    uint8_t id[3] = {0};
    err = openpaper_l_flash_read_jedec(id);
    if (err != ESP_OK || id[0] == 0x00 || id[0] == 0xff) {
        ESP_LOGW(TAG, "external flash JEDEC read failed: %s id=%02x %02x %02x",
                 esp_err_to_name(err), id[0], id[1], id[2]);
        spi_bus_remove_device(s_openpaper_l_flash);
        s_openpaper_l_flash = NULL;
        return false;
    }
    ESP_LOGI(TAG, "external flash JEDEC id: %02x %02x %02x", id[0], id[1], id[2]);
    s_openpaper_l_flash_ready = true;
    return true;
}

/* Boot-time probe, logged on every wake so a unit's flash state is visible
 * without waiting for a frame. */
static void openpaper_l_flash_probe_log(void)
{
    const bool rail_was_off = !((REG_READ(GPIO_OUT_REG) >> EPD_PIN_PWR) & 1u);
    if (openpaper_l_flash_init()) {
        ESP_LOGI(TAG, "external flash present; frame cache uses it");
    } else {
        ESP_LOGW(TAG, "external flash absent or silent; frame cache uses the spare app slot");
    }
    /* Only a probe: do not leave the panel rail burning through the wake. */
    if (rail_was_off) gpio_set_level(EPD_PIN_PWR, 0);
}

static esp_err_t openpaper_l_flash_read(size_t offset, void *dst, size_t len)
{
    if (!openpaper_l_flash_init()) return ESP_ERR_NOT_FOUND;
    uint8_t *out = dst;
    while (len) {
        size_t chunk = len > 4092 ? 4092 : len;
        uint8_t *tx = heap_caps_calloc(1, chunk + 4, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        uint8_t *rx = heap_caps_malloc(chunk + 4, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (!tx || !rx) {
            free(tx);
            free(rx);
            return ESP_ERR_NO_MEM;
        }
        tx[0] = 0x03;
        tx[1] = (uint8_t)(offset >> 16);
        tx[2] = (uint8_t)(offset >> 8);
        tx[3] = (uint8_t)offset;
        esp_err_t err = openpaper_l_flash_txrx(tx, rx, chunk + 4);
        if (err == ESP_OK) memcpy(out, rx + 4, chunk);
        free(tx);
        free(rx);
        if (err != ESP_OK) return err;
        offset += chunk;
        out += chunk;
        len -= chunk;
    }
    return ESP_OK;
}

static esp_err_t openpaper_l_flash_erase_frame(void)
{
    if (!openpaper_l_flash_init()) return ESP_ERR_NOT_FOUND;
    /* 64 KiB block erases (0xD8): 15 of them cover the frame, against 235
     * sector erases, and each is far quicker than the sixteen sectors it
     * replaces. The cache starts at offset 0, so the blocks are aligned. */
    const size_t erase_bytes = ((size_t)EPD_BUF_BYTES + 65535u) & ~65535u;
    for (size_t off = 0; off < erase_bytes; off += 65536) {
        esp_err_t err = openpaper_l_flash_write_enable();
        if (err != ESP_OK) return err;
        uint8_t tx[4] = {0xD8, (uint8_t)(off >> 16), (uint8_t)(off >> 8), (uint8_t)off};
        err = openpaper_l_flash_txrx(tx, NULL, sizeof tx);
        if (err != ESP_OK) return err;
        err = openpaper_l_flash_wait_ready();
        if (err != ESP_OK) return err;
    }
    return ESP_OK;
}

static esp_err_t openpaper_l_flash_write(size_t offset, const uint8_t *data, size_t len)
{
    if (!openpaper_l_flash_init()) return ESP_ERR_NOT_FOUND;
    while (len) {
        size_t page_left = 256 - (offset & 0xffu);
        size_t chunk = len < page_left ? len : page_left;
        esp_err_t err = openpaper_l_flash_write_enable();
        if (err != ESP_OK) return err;
        uint8_t *tx = heap_caps_malloc(chunk + 4, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (!tx) return ESP_ERR_NO_MEM;
        tx[0] = 0x02;
        tx[1] = (uint8_t)(offset >> 16);
        tx[2] = (uint8_t)(offset >> 8);
        tx[3] = (uint8_t)offset;
        memcpy(tx + 4, data, chunk);
        err = openpaper_l_flash_txrx(tx, NULL, chunk + 4);
        free(tx);
        if (err != ESP_OK) return err;
        err = openpaper_l_flash_wait_ready();
        if (err != ESP_OK) return err;
        offset += chunk;
        data += chunk;
        len -= chunk;
    }
    return ESP_OK;
}

static esp_err_t openpaper_l_cache_backend_write(openpaper_l_cache_sink_t *c,
                                                 const uint8_t *data, size_t len)
{
    if (c->backend == OPENPAPER_L_CACHE_EXT_FLASH) {
        return openpaper_l_flash_write(c->offset, data, len);
    }
    return esp_partition_write(c->part, c->offset, data, len);
}

static esp_err_t openpaper_l_cache_read(openpaper_l_cache_backend_t backend,
                                        const esp_partition_t *part,
                                        size_t offset, void *dst, size_t len)
{
    if (backend == OPENPAPER_L_CACHE_EXT_FLASH) {
        return openpaper_l_flash_read(offset, dst, len);
    }
    return esp_partition_read(part, offset, dst, len);
}

static esp_err_t openpaper_l_cache_sink(void *user, const uint8_t *data,
                                        size_t len, int64_t content_length)
{
    openpaper_l_cache_sink_t *c = user;
    if (c->bad) return ESP_FAIL;
    if (c->total == 0 && content_length > 0 &&
        content_length != (int64_t)EPD_BUF_BYTES) {
        ESP_LOGE(TAG, "frame size mismatch: Content-Length %lld, expected %u; "
                 "refusing cache", (long long)content_length,
                 (unsigned)EPD_BUF_BYTES);
        c->bad = true;
        return ESP_FAIL;
    }
    if (c->total + len > (size_t)EPD_BUF_BYTES) {
        ESP_LOGE(TAG, "frame body exceeds %u bytes; refusing cache",
                 (unsigned)EPD_BUF_BYTES);
        c->bad = true;
        return ESP_FAIL;
    }
    esp_err_t err = openpaper_l_cache_backend_write(c, data, len);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "cache write @%u failed: %s", (unsigned)c->offset,
                 esp_err_to_name(err));
        c->bad = true;
        return err;
    }
    c->crc = esp_rom_crc32_le(c->crc, data, len);
    c->offset += len;
    c->total += len;
    return ESP_OK;
}

static bool openpaper_l_prepare_cache_backend(openpaper_l_cache_backend_t backend,
                                              const esp_partition_t **part_out)
{
    *part_out = NULL;
    if (backend == OPENPAPER_L_CACHE_EXT_FLASH) {
        ESP_LOGI(TAG, "caching OpenPaper L frame to external flash (%u bytes)...",
                 (unsigned)EPD_BUF_BYTES);
        esp_err_t err = openpaper_l_flash_erase_frame();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "external flash erase failed: %s", esp_err_to_name(err));
            return false;
        }
        return true;
    }

    const esp_partition_t *part = openpaper_l_cache_partition();
    if (!part) {
        ESP_LOGE(TAG, "no spare app slot to cache the frame in");
        return false;
    }
    if (part->size < (size_t)EPD_BUF_BYTES) {
        ESP_LOGE(TAG, "%s too small for the frame cache: %u < %u", part->label,
                 (unsigned)part->size, (unsigned)EPD_BUF_BYTES);
        return false;
    }
    const size_t erase_bytes = ((size_t)EPD_BUF_BYTES + 4095u) & ~4095u;
    ESP_LOGI(TAG, "caching OpenPaper L frame to spare slot %s (%u bytes)...",
             part->label, (unsigned)EPD_BUF_BYTES);
    esp_err_t err = esp_partition_erase_range(part, 0, erase_bytes);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "cache erase failed: %s", esp_err_to_name(err));
        return false;
    }
    *part_out = part;
    return true;
}

static bool openpaper_l_cache_frame_backend(const char *url, const char *etag,
                                            openpaper_l_cache_backend_t backend)
{
    const esp_partition_t *part = NULL;
    if (!openpaper_l_prepare_cache_backend(backend, &part)) return false;

    openpaper_l_cache_sink_t c = {.backend = backend, .part = part};
    size_t received = 0;
    esp_err_t err = image_fetch_to_sink(url, NULL, openpaper_l_cache_sink, &c, &received);
    if (err != ESP_OK || c.bad || c.total != (size_t)EPD_BUF_BYTES) {
        ESP_LOGE(TAG, "cache download incomplete (%u of %u bytes, err %s)",
                 (unsigned)c.total, (unsigned)EPD_BUF_BYTES,
                 esp_err_to_name(err));
        return false;
    }
    s_openpaper_l_cache.size = EPD_BUF_BYTES;
    s_openpaper_l_cache.backend = (uint8_t)backend;
    snprintf(s_openpaper_l_cache.part_label, sizeof s_openpaper_l_cache.part_label,
             "%s", part ? part->label : "");
    snprintf(s_openpaper_l_cache.etag, sizeof s_openpaper_l_cache.etag, "%s",
             etag ? etag : "");
    s_openpaper_l_cache.crc = c.crc;
    s_openpaper_l_cache.magic = OPENPAPER_L_CACHE_MAGIC;
    ESP_LOGI(TAG, "cached frame in %s (crc %08x); entering radio-free paint pass",
             backend == OPENPAPER_L_CACHE_EXT_FLASH ? "external flash" : part->label,
             (unsigned)c.crc);
    return true;
}

static bool openpaper_l_cache_frame_from_url(const char *url, const char *etag)
{
    s_openpaper_l_cache.magic = 0;
    if (openpaper_l_cache_frame_backend(url, etag, OPENPAPER_L_CACHE_EXT_FLASH)) {
        return true;
    }
    ESP_LOGW(TAG, "external flash cache unavailable; falling back to the spare app slot");
    return openpaper_l_cache_frame_backend(url, etag, OPENPAPER_L_CACHE_OTA_SLOT);
}

static void openpaper_l_panel_hard_off(void)
{
    gpio_config_t out = {
        .intr_type = GPIO_INTR_DISABLE,
        .mode = GPIO_MODE_OUTPUT,
        .pin_bit_mask = (1ULL << EPD_PIN_PWR) |
                        (1ULL << EPD_PIN_RST) |
                        (1ULL << EPD_PIN_CS_M) |
                        (1ULL << EPD_PIN_CS_S),
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&out));
    gpio_set_level(EPD_PIN_CS_M, 1);
    gpio_set_level(EPD_PIN_CS_S, 1);
    gpio_set_level(EPD_PIN_RST, 0);
    gpio_set_level(EPD_PIN_PWR, 0);
}

static void openpaper_l_post_presleep_status(int pw, int ph)
{
    if (rest_config_get()->device_token[0] == '\0') return;
    char ip[16] = {0};
    wifi_manager_get_sta_ip(ip, sizeof ip);
    int32_t interval = rest_config_get()->sleep_s;
    time_t now = time(NULL);
    uint32_t sleep_until = (now > EPOCH_REASONABLE_MIN &&
                            now < EPOCH_REASONABLE_MAX && interval > 0)
                               ? (uint32_t)(now + interval) : 0;
    rest_status_out_t so;
    rest_status_t ss = rest_post_status(current_rssi(), ip, pw, ph, interval,
                                        sleep_until, FW_VERSION, &so, 8000);
    if (ss == REST_OK) {
        ESP_LOGI(TAG, "pre-paint status heartbeat posted");
        if (so.logs_upload) log_capture_upload();
        ota_log_flush_if_due();
        if (so.sleep_interval_s > 0) rest_config_set_sleep_s(so.sleep_interval_s);
        wake_align_set_target(so.wake_at);
    } else {
        ESP_LOGW(TAG, "pre-paint status heartbeat failed (%d)", ss);
    }
}

static void openpaper_l_radio_quiet_sleep(void)
{
    ESP_LOGI(TAG, "radio quiet sleep before cached paint");
    wifi_sta_stop();
    ESP_LOGI(TAG, "wifi deinit -> %s", esp_err_to_name(esp_wifi_deinit()));
    openpaper_l_panel_hard_off();
    vTaskDelay(pdMS_TO_TICKS(OPENPAPER_L_PANEL_OFF_SETTLE_MS));
    ESP_ERROR_CHECK(esp_sleep_enable_timer_wakeup(OPENPAPER_L_RADIO_QUIET_SLEEP_US));
    esp_deep_sleep_start();
}

static bool openpaper_l_paint_cached_frame_if_pending(void)
{
    if (s_openpaper_l_cache.magic != OPENPAPER_L_CACHE_MAGIC ||
        s_openpaper_l_cache.size != (uint32_t)EPD_BUF_BYTES)
        return false;

    openpaper_l_cache_backend_t backend =
        (openpaper_l_cache_backend_t)s_openpaper_l_cache.backend;
    const esp_partition_t *part = NULL;
    if (backend == OPENPAPER_L_CACHE_OTA_SLOT) {
        /* Read back from the slot the frame was written to, and never from the
         * one now running (a reboot into an update can swap them). */
        s_openpaper_l_cache.part_label[sizeof s_openpaper_l_cache.part_label - 1] = '\0';
        part = esp_partition_find_first(ESP_PARTITION_TYPE_APP,
                                        ESP_PARTITION_SUBTYPE_ANY,
                                        s_openpaper_l_cache.part_label);
        if (!part || part == esp_ota_get_running_partition()) {
            ESP_LOGE(TAG, "pending cached frame's slot '%s' is missing or now "
                     "running; dropping it", s_openpaper_l_cache.part_label);
            s_openpaper_l_cache.magic = 0;
            return false;
        }
    } else if (backend != OPENPAPER_L_CACHE_EXT_FLASH) {
        ESP_LOGE(TAG, "pending cached frame has unknown backend %u",
                 (unsigned)s_openpaper_l_cache.backend);
        s_openpaper_l_cache.magic = 0;
        return false;
    }

    stream_ctx_t c = {0};
    c.block_bytes = (size_t)EPD_STREAM_ROWS * STREAM_ROW_BYTES;
    c.block = heap_caps_malloc(c.block_bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!c.block) {
        ESP_LOGE(TAG, "OOM allocating %u-byte cached paint block",
                 (unsigned)c.block_bytes);
        return false;
    }

    ESP_LOGI(TAG, "painting cached OpenPaper L frame before WiFi...");
    openpaper_l_bus_deselect_sd();
    openpaper_l_panel_hard_off();
    vTaskDelay(pdMS_TO_TICKS(OPENPAPER_L_PANEL_OFF_SETTLE_MS));
    if (!panel_port_ready()) {
        free(c.block);
        return false;
    }
    epd_init();
    openpaper_l_sd_quiesce();   /* the rail came up again with the panel */
    vTaskDelay(pdMS_TO_TICKS(OPENPAPER_L_PAINT_SETTLE_MS));
    bool ok = epd_stream_begin();
    uint32_t rb_crc = 0; size_t rb_zero = 0;
    for (int side = 0; ok && side < 2; side++) {
        for (int y = 0; ok && y < EPD_HEIGHT; y += EPD_STREAM_ROWS) {
            int rows = EPD_STREAM_ROWS;
            if (y + rows > EPD_HEIGHT) rows = EPD_HEIGHT - y;
            size_t n = (size_t)rows * STREAM_ROW_BYTES;
            esp_err_t err = openpaper_l_cache_read(backend, part,
                                                   (size_t)y * STREAM_ROW_BYTES,
                                                   c.block, n);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "cache read y=%d backend=%u failed: %s", y,
                         (unsigned)backend, esp_err_to_name(err));
                ok = false;
                break;
            }
            if (side == 0) {
                stream_scan(&c, n);
                rb_crc = esp_rom_crc32_le(rb_crc, c.block, n);
                for (size_t i = 0; i < n; i++) if (c.block[i] == 0x00) rb_zero++;
            }
            ok = epd_stream_rows_side(side, c.block, y, rows);
        }
    }
    if (ok) {
        ESP_LOGI(TAG, "cached frame halves: non-white bytes left=%u right=%u",
                 (unsigned)c.nonwhite[0], (unsigned)c.nonwhite[1]);
        ESP_LOGI(TAG, "cache readback crc %08x vs download %08x (%s); %u all-black bytes",
                 (unsigned)rb_crc, (unsigned)s_openpaper_l_cache.crc,
                 rb_crc == s_openpaper_l_cache.crc ? "match" : "MISMATCH",
                 (unsigned)rb_zero);
    }
    epd_stream_end(ok);
    epd_sleep();
    free(c.block);

    if (ok) {
        if (s_openpaper_l_cache.etag[0]) rest_config_set_frame_etag(s_openpaper_l_cache.etag);
        rest_config_set_ui_state(UI_CONNECTED);
        rest_config_save();
        ESP_LOGI(TAG, "cached frame painted; etag=%s", s_openpaper_l_cache.etag);
    } else {
        ESP_LOGE(TAG, "cached frame paint failed; dropping pending cache marker");
    }
    s_openpaper_l_cache.magic = 0;
    return ok;
}
#endif /* TESSERAE_BOARD_PAPERLESSPAPER_OPENPAPER_L */
#endif /* TESSERAE_STREAM_FRAMES */

#if BOARD_HAS_TOUCH
/* Replay strokes queued from earlier wakes whose WiFi connect had failed. Each
 * is dispatched via a frame GET (the response is not painted -- the current
 * cycle paints the live frame); a completed request pops it, a transient network
 * error keeps it for next time. Call while WiFi is up. */
static void touch_queue_flush(void)
{
    touch_qentry_t e;
    int guard = 0;
    while (touch_queue_front(&e) && guard++ < TOUCH_QUEUE_MAX) {
        rest_set_touch(e.x0, e.y0, e.x1, e.y1, e.ms, e.digest, e.event_id);
        rest_frame_out_t fo;
        rest_status_t fs = rest_get_frame(&fo, 8000);
        if (fs == REST_NET_ERR || fs == REST_RATELIMIT) break;   /* transient: retry next wake */
        ESP_LOGI(TAG, "replayed queued touch (event %llu) -> %d",
                 (unsigned long long)e.event_id, fs);
        touch_queue_pop();   /* dispatched, stale-dropped, or unrecoverable -> remove */
    }
    rest_set_touch(0, 0, 0, 0, 0, NULL, 0);   /* clear so it doesn't leak into later GETs */
}
#endif

#if TESSERAE_OTA_CAPABILITY_ENABLED
/* Map a non-applied install result onto the contract's reason vocabulary
 * (docs/ota/contract.md "Reason codes"). The apply-time battery gate is a
 * `rejected` per the contract; transport errors fold into download_error;
 * slot/argument problems into flash_error. */
static void ota_report_install_failure(const ota_manifest_t *m,
                                       ota_install_result_t r,
                                       const char *attempt)
{
    switch (r) {
    case OTA_INSTALL_LOW_BATTERY:
        ota_report_set_detailed(OTA_REPORT_REJECTED, "battery_low", m->fw_version,
                                attempt, ota_install_last_detail());
        break;
    case OTA_INSTALL_HTTP_INIT_FAILED:
    case OTA_INSTALL_HTTP_FAILED:
    case OTA_INSTALL_HTTP_STATUS:
        ota_report_set(OTA_REPORT_FAILED, "download_error", m->fw_version, attempt);
        break;
    case OTA_INSTALL_SIZE_MISMATCH:
        ota_report_set(OTA_REPORT_FAILED, "size_mismatch", m->fw_version, attempt);
        break;
    case OTA_INSTALL_DIGEST_MISMATCH:
        ota_report_set(OTA_REPORT_FAILED, "digest_mismatch", m->fw_version, attempt);
        break;
    case OTA_INSTALL_IMAGE_INVALID:
        ota_report_set(OTA_REPORT_FAILED, "image_invalid", m->fw_version, attempt);
        break;
    default:
        ota_report_set(OTA_REPORT_FAILED, "flash_error", m->fw_version, attempt);
        break;
    }
}
#endif

/* ---------- low-battery goodbye ---------- */

/* Goodbye-on-screen flag lives in RTC RAM so it survives the hibernate sleeps;
 * a power loss or RESET repaints the goodbye once if the cell is still flat. */
RTC_DATA_ATTR static uint8_t s_goodbye_on_screen;

/* ETag of the last downloaded frame whose paint the driver reported as failed
 * and whose ETag was therefore not stored (see the paint in the wake cycle).
 * RTC-retained so the retry is limited to one per frame. */
RTC_DATA_ATTR static char s_failed_paint_etag[80];

/* Set when a wake finds the battery recovered while the goodbye is still on
 * the panel: the cycle must drop the cached ETag so the server sends a full
 * frame (a 304 would leave the goodbye up forever). */
static bool s_battery_recovered;

/* Battery-empty gate, run before any radio work. Returns only when the cell is
 * healthy, absent, or unknown. On a flat cell: paint the goodbye once, then
 * hibernate on an hourly recheck (front buttons still wake early, so plugging
 * in a charger and pressing a key resumes without waiting out the hour). */
static void battery_goodbye_check(bool settings_mode)
{
    if (settings_mode) return;   /* never lock the operator out of settings */

    int mv = battery_read_mv();
    if (mv < BATTERY_PRESENT_MIN_MV) return;   /* no/unknown cell (0 on mains) */

    if (mv >= (s_goodbye_on_screen ? BATTERY_RESUME_MV : BATTERY_GOODBYE_MV)) {
        if (s_goodbye_on_screen) {
            ESP_LOGW(TAG, "battery recovered (%d mV); resuming with a fresh frame", mv);
            s_goodbye_on_screen = 0;
            s_battery_recovered = true;
        }
        return;
    }

    if (!s_goodbye_on_screen) {
        ESP_LOGW(TAG, "battery empty (%d mV); painting goodbye and hibernating", mv);
        splash_show_message("Battery empty", "Recharge me to wake this display");
        s_goodbye_on_screen = 1;
    } else {
        ESP_LOGW(TAG, "battery still empty (%d mV); back to hibernation", mv);
    }
    buttons_arm_ext1();
    esp_sleep_enable_timer_wakeup((uint64_t)BATTERY_GOODBYE_RECHECK_S * 1000000ULL);
    power_latch_hold_through_sleep();   /* the recheck timer must survive */
    esp_deep_sleep_start();
    /* not reached */
}

/* ---------- front-button factory reset ---------- */

/* Hold Refresh (Key1) for BLE_MAINTENANCE_HOLD_S and release before
 * FACTORY_RESET_HOLD_S to enter bounded BLE maintenance. Keep holding through
 * FACTORY_RESET_HOLD_S to erase NVS and reboot into setup. The initiating press is an ordinary ext1 wake
 * (or the button can be held through a RESET/power-on), so this runs on every
 * boot but costs one GPIO read when the button is already up. It must run
 * BEFORE wifi_manager_init() so the erase cannot race the connect path's own
 * NVS writes (fast-connect hints, creds). Held through the reboot, the check
 * simply re-arms: NVS is already blank, and the portal opens on release. */
#if defined(BOARD_HAS_BUTTONS) && defined(BOARD_BTN_REFRESH_PIN)
static bool maybe_factory_reset_hold(button_id_t woke_btn, bool first_boot)
{
    if (!buttons_is_maintenance_button(woke_btn) && !first_boot) return false;

    buttons_poll_init();
    vTaskDelay(pdMS_TO_TICKS(10));   /* pull-up settle before the first read */
    if (!buttons_maintenance_is_pressed()) return false;

    int held_ms = 0;
    while (buttons_maintenance_is_pressed()) {
        if (held_ms == 0) {
            ESP_LOGW(TAG,
                     "refresh held: release after %d s for BLE maintenance; keep holding %d s to reset",
                     BLE_MAINTENANCE_HOLD_S, FACTORY_RESET_HOLD_S);
        }
        vTaskDelay(pdMS_TO_TICKS(100));
        held_ms += 100;
        if (held_ms % 5000 == 0 && held_ms < FACTORY_RESET_HOLD_S * 1000) {
            ESP_LOGW(TAG, "still holding: factory reset in %d s",
                     FACTORY_RESET_HOLD_S - held_ms / 1000);
        }
        if (held_ms >= FACTORY_RESET_HOLD_S * 1000) {
            ESP_LOGW(TAG, "factory reset: erasing NVS (creds + config) and rebooting into setup");
            nvs_flash_erase();   /* NVS not yet initialised here, so this is legal */
            esp_restart();
            /* not reached */
        }
    }
    if (held_ms) {
        if (held_ms >= BLE_MAINTENANCE_HOLD_S * 1000) {
            ESP_LOGI(TAG, "released after %d ms; entering BLE maintenance", held_ms);
            return true;
        }
        ESP_LOGI(TAG, "released after %d ms; continuing as a normal press", held_ms);
    }
    return false;
}
#else
static bool maybe_factory_reset_hold(button_id_t woke_btn, bool first_boot)
{
    (void)woke_btn; (void)first_boot;
    return false;
}
#endif


#if TESSERAE_BLE_PHOTO_ENABLED
/* Manual mode deliberately bypasses always_on and the USB development loop.
 * There are no network/advertising wakes: only a daily battery check or a
 * physical button. Existing low-battery goodbye/recovery gates run first. */
static void manual_photo_sleep(void)
{
    deck_pre_sleep();
    led_prepare_sleep();
    sleep_park_rails();
#if BOARD_HAS_TOUCH
    /* Manual photos have no touch interaction/wake. On E1003 the permanently
     * powered GT911 must be parked even when normal touch init was skipped. */
    touch_park_idle();
#endif
    buttons_arm_ext1();
    esp_sleep_enable_timer_wakeup(24ULL * 60 * 60 * 1000000);
    power_latch_hold_through_sleep();
    esp_deep_sleep_start();
}
#endif

static bool apply_ble_result(ble_setup_result_t result)
{
    if (result == BLE_SETUP_RESULT_CONFIGURED || result == BLE_SETUP_RESULT_REBOOT ||
        result == BLE_SETUP_RESULT_CLEAR_WIFI || result == BLE_SETUP_RESULT_FACTORY_RESET)
        outage_clear();   /* setup was used: a later outage starts over */
    switch (result) {
#if TESSERAE_BLE_PHOTO_ENABLED
    case BLE_SETUP_RESULT_PHOTO_RECEIVED:
        /* The local frame has replaced server content. Keep the configured
         * transport, but only an explicit return to Automatic may run it. */
        rest_config_set_frame_etag("");
        ESP_ERROR_CHECK(rest_config_save());
        manual_photo_sleep();
        return true;
#endif
    case BLE_SETUP_RESULT_CONFIGURED:
    case BLE_SETUP_RESULT_REBOOT:
        /* The setup splash replaced the physical panel contents. Persistently
         * invalidate the cached ETag before restarting so the next ordinary
         * wake cannot leave that splash visible after a server 304. */
        rest_config_set_frame_etag("");
        ESP_ERROR_CHECK(rest_config_save());
        esp_restart();
        return true;
    case BLE_SETUP_RESULT_CLEAR_WIFI:
        ESP_ERROR_CHECK(wifi_creds_clear());
        esp_restart();
        return true;
    case BLE_SETUP_RESULT_FACTORY_RESET:
        ESP_ERROR_CHECK(nvs_flash_erase());
        esp_restart();
        return true;
    default:
        return false;
    }
}


#if TESSERAE_BLE_PHOTO_ENABLED
static bool run_manual_photo_mode(bool button_wake)
{
    bool manual = false;
    uint8_t key[32];
    esp_err_t err = ble_photo_mode_get(&manual, key);
    memset(key, 0, sizeof key);
    if (err == ESP_OK && !manual) return false;
    if (err != ESP_OK) {
        /* Do not silently resume network updates after corrupt/unreadable
         * local authorization. Maintenance remains the recovery path. */
        ESP_LOGE(TAG, "photo mode state unreadable: %s", esp_err_to_name(err));
        manual_photo_sleep();
        return true;
    }
    bool show_prompt = false;
    err = ble_photo_mode_take_prompt(&show_prompt);
    if (err != ESP_OK) {
        /* A pending prompt must be consumed before either painting it or
         * accepting a photo that a later retry could otherwise overwrite. */
        ESP_LOGE(TAG, "photo entry prompt could not be consumed: %s", esp_err_to_name(err));
        manual_photo_sleep();
        return true;
    }
    if (show_prompt) {
        splash_show_message("Bluetooth photo mode",
                            "Open Companion and press Refresh once to send a photo.");
        manual_photo_sleep();
        return true;
    }
    if (button_wake) {
        ble_setup_result_t result = ble_setup_run(BLE_SETUP_MODE_PHOTO, 10 * 60);
        if (apply_ble_result(result)) return true;
    }
    manual_photo_sleep();
    return true;
}
#endif

/* Awake button windows used to dispatch Refresh on its first edge, making the
 * 3-second BLE gesture work only when waking from deep sleep. Enter through a
 * fresh software cycle after stopping Wi-Fi so every runtime state converges
 * on the same bounded maintenance path. */
static void enter_ble_maintenance_from_awake_window(void)
{
    ESP_LOGI(TAG, "awake-window Refresh hold: entering BLE maintenance");
    rest_set_button(NULL, 0);
    wifi_sta_stop();
    ble_setup_result_t result = ble_setup_run(
        BLE_SETUP_MODE_MAINTENANCE, BLE_SETUP_TIMEOUT_S);
    if (apply_ble_result(result)) return;   /* action paths restart */

    /* Timeout/error also replaced the panel with the maintenance splash.
     * Persist an empty ETag and restart so the normal cycle restores content. */
    rest_config_set_frame_etag("");
    ESP_ERROR_CHECK(rest_config_save());
    esp_restart();
}

/* One conditional relay frame poll, painting only a frame that decrypted AND
 * matches this panel's geometry. Returns true when the glass changed.
 *
 * Shared by the once-per-wake cycle and the post-button window, so both agree
 * on the rules that matter: the length is validated against bytes that passed
 * the GCM tag rather than a plaintext header the relay could have altered, and
 * the ETag is committed only after the frame actually reaches the glass. */
static bool relay_poll_and_paint(void)
{
    uint8_t *plain = NULL, *owned = NULL;
    size_t plain_len = 0;
    bool painted = false;

    switch (relay_fetch_frame(&plain, &plain_len, &owned)) {
    case RELAY_FRAME_NEW:
        if (epd_frame_bytes_ok(plain_len)) {
            ESP_LOGI(TAG, "relay frame %u bytes; painting (~30 s)...",
                     (unsigned)plain_len);
            if (panel_port_ready()) {
                epd_init();
                epd_display_frame(plain, plain_len);
                epd_sleep();
                rest_config_set_ui_state(UI_CONNECTED);
                relay_commit_frame();   /* only now is the ETag truthful */
                painted = true;
            }
        } else {
            ESP_LOGE(TAG, "relay frame is %u bytes, panel expects %u; "
                          "not painting",
                     (unsigned)plain_len, (unsigned)EPD_BUF_BYTES);
        }
        free(owned);
        break;
    case RELAY_FRAME_UNCHANGED:
        ESP_LOGI(TAG, "relay frame unchanged (304); keeping the image");
        break;
    case RELAY_FRAME_NONE:
        ESP_LOGI(TAG, "relay has no frame yet (204)");
        break;
    default:
        ESP_LOGW(TAG, "relay frame fetch failed");
        break;
    }
    return painted;
}

#ifdef NATIVE_UI
/* ---------- the native UI's share of the wake cycle (native_run.h) ----------
 *
 * The native UI does not run the cycle below it in app_main, so what that
 * cycle does for every device on each wake is done here on its heartbeat: the
 * status report, the config it brings back, a queued log upload, and a firmware
 * update. The frame path's own code is left as it is; this repeats the few
 * steps it needs rather than reshaping them. */
bool native_beat(native_beat_t *out)
{
    memset(out, 0, sizeof *out);
    out->local_hh = out->local_mm = -1;
    out->tz_offset_s = REST_NO_TZ;
#if TESSERAE_OTA_CAPABILITY_ENABLED
    /* As on the frame path: an image on its first boot is confirmed once
     * Wi-Fi is up, before the heartbeat that reports it. */
    static bool resolved;
    if (!resolved) {
        ota_boot_confirm_if_pending();
        ota_report_resolve_boot(FW_VERSION);
        resolved = true;
    }
#endif
    rest_status_out_t *so = calloc(1, sizeof *so);   /* too large for a task's stack */
    if (!so) return false;
    char ip[16] = {0};
    wifi_manager_get_sta_ip(ip, sizeof ip);
    rest_status_t ss = rest_post_status(current_rssi(), ip, EPD_WIDTH, EPD_HEIGHT,
                                        rest_config_get()->sleep_s, 0, FW_VERSION, so, 8000);
    if (ss != REST_OK) {
        ESP_LOGW(TAG, "native: status post failed (%d)", ss);
        free(so);
        return false;
    }
    bool dirty = false;
#if defined(BOARD_LED_PIN) || defined(BOARD_LED_M5PM1)
    if (rest_config_update_status_led(so->status_led_enabled)) dirty = true;
#endif
    if (so->logs_upload) log_capture_upload();
    ota_log_flush_if_due();
    if (so->sleep_interval_s > 0 && so->sleep_interval_s != rest_config_get()->sleep_s) {
        rest_config_set_sleep_s(so->sleep_interval_s);
        dirty = true;
    }
#if BOARD_HAS_TOUCH
#ifdef TESSERAE_BOARD_SEEED_STICKY
    if (rest_config_update_skip_sd(so->skip_sd_card)) dirty = true;
#endif
    if (so->touch_enabled >= 0 || so->touch_linger_s >= 0 || so->touch_wake_mode >= 0) {
        const rest_config_t *tc = rest_config_get();
        bool    en  = (so->touch_enabled  >= 0) ? (so->touch_enabled != 0) : tc->touch_enabled;
        int32_t lin = (so->touch_linger_s >= 0) ? so->touch_linger_s       : tc->touch_linger_s;
        uint8_t mode = so->touch_wake_mode >= 0 ? (uint8_t)so->touch_wake_mode : tc->touch_wake_mode;
        if (en != tc->touch_enabled || lin != tc->touch_linger_s || mode != tc->touch_wake_mode) {
            rest_config_set_touch(en, lin, mode);
            dirty = true;
        }
    }
    if ((so->touch_quiet > 0) != s_touch_quiet) {
        s_touch_quiet = so->touch_quiet > 0;
        ESP_LOGI(TAG, "native: quiet hours %s", s_touch_quiet ? "ask for touch off: no tap wake this sleep"
                                                               : "no longer ask for touch off");
    }
#endif
    out->server_time = so->server_time;
    out->tz_offset_s = so->tz_offset_s;
#if BOARD_OVERLAY_PARTIAL
    out->local_hh = so->local_hh;
    out->local_mm = so->local_mm;
#endif
#if TESSERAE_OTA_CAPABILITY_ENABLED
    if (so->ota_present && so->ota_reason == OTA_VERIFY_OK) {
        char attempt[8];
        snprintf(attempt, sizeof attempt, "%02x%02x%02x", so->ota_manifest.sha256[0],
                 so->ota_manifest.sha256[1], so->ota_manifest.sha256[2]);
        ota_report_set(OTA_REPORT_DOWNLOADING, "", so->ota_manifest.fw_version, attempt);
        ESP_LOGI(TAG, "native: installing firmware %s", so->ota_manifest.fw_version);
        ota_install_result_t install = ota_install_apply(&so->ota_manifest);
        if (install == OTA_INSTALL_APPLIED) {
            ota_report_set(OTA_REPORT_PENDING_CONFIRM, "", so->ota_manifest.fw_version, attempt);
            rest_config_save();
            ESP_LOGI(TAG, "rebooting into verified OTA image");
            ota_log_flush_if_due();
            esp_restart();
        }
        ota_report_install_failure(&so->ota_manifest, install, attempt);
        ESP_LOGW(TAG, "OTA install failed: %s", ota_install_result_name(install));
        ota_log_flush_if_due();
    } else if (so->ota_present) {
        ota_report_set(OTA_REPORT_REJECTED, ota_verify_reason_name(so->ota_reason),
                       so->ota_manifest.fw_version, NULL);
        ESP_LOGW(TAG, "OTA descriptor rejected: %s", ota_verify_reason_name(so->ota_reason));
    }
#endif
    if (dirty) rest_config_save();
    free(so);
    return true;
}

/* Set by native_enter_maintenance(), read once by the boot after it. Kept in
 * RTC memory, which a restart leaves alone and a power-on does not. */
#define NATIVE_MAINT_MAGIC 0x4d41494eu   /* "MAIN" */
RTC_NOINIT_ATTR static uint32_t s_native_maint;

void native_enter_maintenance(void)
{
    ESP_LOGI(TAG, "native: Refresh held; restarting into BLE maintenance");
    s_native_maint = NATIVE_MAINT_MAGIC;
    wifi_sta_stop();
    esp_restart();
    while (1) vTaskDelay(pdMS_TO_TICKS(1000));   /* not reached */
}

/* True, once, on the boot that follows native_enter_maintenance(). */
static bool native_maintenance_asked(esp_reset_reason_t reason)
{
    const bool asked = reason == ESP_RST_SW && s_native_maint == NATIVE_MAINT_MAGIC;
    s_native_maint = 0;
    return asked;
}

/* Deep sleep until the server's interval is up, a tap or a key. The glass
 * keeps its picture; native_run() has put away what it needs to pick up from. */
void native_deep_sleep(void)
{
    s_native_sleep = true;
    epd_sleep();
    wifi_sta_stop();
    sleep_forever_or_until_timer();
    esp_restart();   /* not reached: every way out of the call above sleeps or restarts */
}
#endif /* NATIVE_UI */

#if BOARD_HAS_TOUCH
/* One idle pass of an awake window with touch up (the touch linger, and the
 * button window since #138): values slots and schema-2 patches poll ~1 s ONLY
 * while awake in a window, and changed rects partial-refresh in place. A patch
 * the poll couldn't honour falls back to one normal /frame poll (the contract's
 * only fallback). Returns true when it went to the server for a frame, so the
 * config may have changed. A repaint pushes *deadline out to at least 6 s. */
static bool awake_touch_idle(int64_t *deadline)
{
    overlay_linger_poll();
    proto2_flush_reports();
    touch3_flush_reports();
    proto2_linger_tick();   /* local:clock minute re-blit */
    bool forced = overlay_take_refetch();
    bool stale  = overlay_take_stale();
    if (!forced && !stale) return false;
    /* The digest never changes under schema 2, so a forced repaint needs the
     * cached ETag dropped to get a 200. A stale-frame refetch keeps its ETag:
     * the digest moved, so the conditional GET answers 200 on its own, and
     * holding it means a frame that lands back on the old digest mid-fetch
     * still 304s. */
    if (forced) rest_config_set_frame_etag("");
    if (fetch_and_paint_current(rest_config_get()->server_url)) {
        /* The fallback full repaint can outlive the window; keep it open a few
         * more polls so the patch that forced the refetch can now apply onto
         * the live buffers (and taps latched during the paint still get
         * serviced). */
        int64_t floor_us = esp_timer_get_time() + 6 * 1000000LL;
        if (*deadline < floor_us) *deadline = floor_us;
    }
    return true;
}

/* Capture the stroke under a raised touch INT and dispatch it the way a touch
 * wake's is: touch v3, then protocol v2, then the v1 chain (echo, coordinate
 * dispatch, frame poll). Returns false when no stroke came of it. Sets *dirty
 * when a frame poll may have changed the config. `where` names the window in
 * the log. */
static bool awake_touch_take(bool *dirty, const char *where)
{
    touch_stroke_t st;
    touch_capture_stroke_cb(&st, TOUCH_FIRST_POINT_MS, TOUCH_CAP_MS,
                            touch3_stroke_sample, NULL);
    if (!st.valid) return false;
    buzzer_feedback();   /* same reason as the wake path (#258) */
    bool p2_poll = false;
    if (touch3_try_touch(st.x0, st.y0, st.x1, st.y1, st.ms, &p2_poll)) {
        /* v3 owned it: feedback is already on glass and the report is sent.
         * Only a tier-2/nav action needs a fresh frame. */
        if (p2_poll && fetch_and_paint_current(rest_config_get()->server_url))
            *dirty = true;
    } else if (proto2_try_touch(st.x0, st.y0, st.x1, st.y1, st.ms, &p2_poll)) {
        /* v2 owned it. Tier 0/1 results ride the 1 s patch polls; nav/refresh/
         * tier-2 want an actual frame poll. */
        if (p2_poll && fetch_and_paint_current(rest_config_get()->server_url))
            *dirty = true;
    } else {
        /* v1 chain: echo, coordinate dispatch, frame poll. */
        overlay_try_echo(st.x1, st.y1);
        uint64_t ev = ++s_button_event_seq;
        ESP_LOGI(TAG, "%s touch (%d,%d)->(%d,%d) %ums (event %llu)", where,
                 st.x0, st.y0, st.x1, st.y1, (unsigned)st.ms,
                 (unsigned long long)ev);
        rest_set_touch(st.x0, st.y0, st.x1, st.y1, st.ms,
                       rest_config_get()->last_frame_etag, ev);
        if (fetch_and_paint_current(rest_config_get()->server_url))
            *dirty = true;
    }
    return true;
}
#endif /* BOARD_HAS_TOUCH */

#if defined(TESSERAE_BOARD_GUITION_JC8012P4A1_V1) && defined(EPD_SELFTEST)
#include "guition_v1_selftest.h"
#endif

void app_main(void)
{
#if defined(TESSERAE_BOARD_GUITION_JC8012P4A1_V1) && defined(EPD_SELFTEST)
    /* Keep the hardware test independent of the installed NVS contents. */
    guition_v1_selftest();
    return;
#endif
    /* Hold our own power on before anything else: on a latched board (Xteink
     * X4) a unit that does not self-latch stays up only while the button is
     * held, so every line below would be racing the user's thumb. No-op
     * elsewhere. See power_latch.h. */
    power_latch_hold();
    /* Charger enable line, where the board has one: without this the Sticky
     * does not charge while it is awake (#93). */
    battery_charger_enable();
    /* Rails the panel path needs, switched on before anything behind them
     * runs: the M5Paper's 5 V boost, which sleep entry switches off. */
    rails_wake();
    /* Log capture next, so the uploadable log covers as much of the wake as
     * it can. UART output is unchanged. */
    log_capture_init();

    /* Park the SD card's chip-select before ANY code touches the shared SPI
     * bus (selftests included) -- a floating CS with a card fitted disturbs
     * panel refreshes. No-op on boards without a slot. See sdcard.h. */
    sdcard_quiesce();
    /* ...and claim the shared bus with the card's MISO before the splash or
     * any other paint sets it up without one. See sdcard.h. */
    sdcard_reserve_bus();

    /* NVS up front, because the button beep below is the first thing that asks
     * rest_config_get() for an answer and it cannot get a true one otherwise:
     * the lazy load behind it opens NVS, that open fails until the partition is
     * initialised (which wifi_manager does, hundreds of lines later), and the
     * config then reads as defaults with the beep off. On a deep-sleep button
     * wake that made the press silent while touch, which happens after the
     * explicit load, sounded correctly. Idempotent and cheap; wifi_manager
     * still owns the erase-and-retry path if this fails here. */
    esp_err_t nvs_early = nvs_flash_init();
    if (nvs_early != ESP_OK)
        ESP_LOGW(TAG, "early nvs init: %s (config reads defaults until wifi init)",
                 esp_err_to_name(nvs_early));
    /* Read the saved LED preference before driving the pin, even at boot. */
    led_init();
    /* Setup over the console port (serial_setup.h): a flasher or the cloud
     * console can hand the board its Wi-Fi and server right after writing the
     * firmware, and any time it is plugged in. Needs NVS, hence here. */
#ifdef EPD_BENCH
    /* The panel bench takes the console for itself and never returns. */
    panel_bench_run();
#endif
    serial_setup_start();

#ifdef BOARD_FRONTLIGHT_M5PM1
    /* Re-assert the saved frontlight level: the PMIC keeps its PWM across our
     * deep sleep, but a power cycle or a PMIC reset clears it. Cheap. */
    m5pm1_frontlight_set(rest_config_get()->frontlight_pct);
#endif

    esp_reset_reason_t reset_reason = esp_reset_reason();
#if BOARD_RTC_POWER_OFF
    /* An RTC-timed power-off ends in a power-on reset, which the rest of boot
     * would read as a person's doing: logo splash, LED left on, a reset tap
     * counted. The RTC's timer flag says which it was; it is read here,
     * before the clock seed below clears it. */
    if (reset_reason == ESP_RST_POWERON && rtc_pcf8563_woke_by_timer()) {
        ESP_LOGI(TAG, "power-on by the RTC timer; treating it as a timed wake");
        reset_reason = ESP_RST_DEEPSLEEP;
    }
#endif
    bool settings_mode = detect_settings_mode(reset_reason);
    /* A "first boot" (power-on, RESET button, or the reboot right after a portal
     * save) vs a timer wake from deep sleep. Connect-feedback splashes that we
     * only want to show once (not on every 30 s retry wake) key off this. */
    bool first_boot = (reset_reason != ESP_RST_DEEPSLEEP);
#ifdef TESSERAE_BOARD_PAPERLESSPAPER_OPENPAPER_7
    memory_diag("boot");
#endif
    ESP_LOGI(TAG, "boot; reset_reason=%d wakeup_cause=%d settings_mode=%d first_boot=%d",
             reset_reason, esp_sleep_get_wakeup_cause(), settings_mode, first_boot);
#if defined(TESSERAE_STREAM_FRAMES) && defined(TESSERAE_BOARD_PAPERLESSPAPER_OPENPAPER_L)
    openpaper_l_flash_probe_log();
    if (!settings_mode && openpaper_l_paint_cached_frame_if_pending()) {
        led_set(false);
        sleep_forever_or_until_timer();
        return;
    }
#endif
    /* The LED stays on through a cold boot (someone is looking) and goes off
     * as soon as a frame paints; a timed wake in the night keeps it dark. */
    if (!first_boot) led_set(false);
    /* Board RTC (reTerminals: PCF8563 on a coin cell): a clock before the
     * first fetch, so quiet hours / wake alignment work after a power loss
     * or a Wi-Fi outage. The HTTP Date header still disciplines it later. */
    if (rtc_pcf8563_seed_clock()) {
        time_t now = time(NULL);
        struct tm tm; gmtime_r(&now, &tm);
        ESP_LOGI(TAG, "clock seeded from the board RTC: %04d-%02d-%02d %02d:%02d:%02dZ",
                 tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    }
#if BOARD_RTC_POWER_OFF
    /* The seed above switched the countdown off, so from here to the sleep
     * entry's re-arm nothing would switch the board back on if the rail went
     * (a brownout the latch hold cannot ride out). Arm a fallback now: a wake
     * that dies comes back in RTC_FALLBACK_WAKE_S instead of never. A wake
     * that outlasts it only leaves INT asserted, which keeps the rail up
     * until the sleep entry re-arms the timer and clears the flag. */
    rtc_pcf8563_arm_wake_timer(RTC_FALLBACK_WAKE_S);
#endif
    /* After the clock seed, so a brownout / panic / watchdog latch carries a
     * real time where the board has one. */
    diag_run_boot();

    /* Front-button wake (see buttons.h): a press wakes us early via ext1. We tell
     * the REST client which button so the frame/status requests carry it, and we
     * force a fresh paint this cycle (drop the cached ETag below -> server returns
     * 200, not 304). Server maps refresh/left/right -> refresh/rotate_prev/next. */
    button_id_t woke_btn = buttons_which_woke();
    bool woke_by_button = (woke_btn != BTN_NONE);
    if (woke_by_button) {
        uint64_t ev = ++s_button_event_seq;
        ESP_LOGI(TAG, "woke on '%s' button: report + refresh (event %llu)",
                 button_name(woke_btn), (unsigned long long)ev);
        rest_set_button(button_name(woke_btn), ev);
        buzzer_feedback();   /* confirm the press now, not after the repaint (#258) */
    }

#ifdef BATTERY_DEBUG_SWEEP
    /* Battery sense bring-up: log every ADC1 channel to find the real sense pin
     * + divider. No networking. Enable with -DBATTERY_DEBUG_SWEEP. */
    ESP_LOGW(TAG, "BATTERY_DEBUG_SWEEP: logging ADC channels (no networking)");
    battery_debug_sweep();   /* never returns */
#endif

#if defined(EPD_S6_LUT_PROBE) && defined(EPD_S6_WAVEFORM)
    /* Experimental waveform bench probe (s6_probe.c): no networking. */
    s6_probe_run();   /* never returns */
#endif

#ifdef EPD_SELFTEST
    /* Panel-driver bring-up: no WiFi, no MQTT. Init the active panel and paint
     * the 6 colour bars, then sleep and halt. Use this to validate a new/ported
     * driver (pins, init sequence, refresh) in isolation. If every band shows
     * the expected ink, the driver + panel + LUT are healthy. Enable with
     * -DEPD_SELFTEST in the env's build_flags. */
    ESP_LOGW(TAG, "EPD_SELFTEST: painting colour bars (no networking)");
    panel_port_or_halt("EPD_SELFTEST");
    epd_init();
    epd_show_color_bars();
    epd_sleep();
#if BOARD_HAS_TOUCH
    /* Touch wiring check: probe the GT911 and stream raw + frame-translated
     * coordinates on every touch, so the digitiser and the orientation flags can
     * be verified with no server. A panel-corner tap should print frame (0,0). */
    if (touch_init() == ESP_OK) {
        ESP_LOGW(TAG, "EPD_SELFTEST: GT911 id=0x%08x; touch the panel (raw -> frame)",
                 (unsigned)touch_product_id());
        /* Also log every change of the INT line, so the wake path's premise
         * (INT low while touched, high idle) is checked on the same glass. */
        bool last_int = touch_int_asserted();
        ESP_LOGW(TAG, "EPD_SELFTEST: INT asserted=%d at start", (int)last_int);
        while (1) {
            int rx = 0, ry = 0, fx = 0, fy = 0; bool pressed = false;
            bool now_int = touch_int_asserted();
            if (now_int != last_int) {
                ESP_LOGI(TAG, "touch INT %s", now_int ? "ASSERTED (low)" : "released (high)");
                last_int = now_int;
            }
            if (touch_read_raw(&rx, &ry, &pressed) == ESP_OK && pressed) {
                touch_translate_raw(rx, ry, &fx, &fy);   /* same point, no re-read */
                ESP_LOGI(TAG, "touch raw=(%d,%d) -> frame=(%d,%d) int=%d", rx, ry, fx, fy, (int)now_int);
            }
            vTaskDelay(pdMS_TO_TICKS(TOUCH_POLL_MS));
        }
    }
    ESP_LOGW(TAG, "EPD_SELFTEST: GT911 not found; halting. Press RESET to repeat.");
#elif defined(BOARD_LIT_GLASS)
    /* A lit glass: the bars, then four bands of ramps (red, green, blue, grey
     * from the top, dark at the left), which say which way up the picture
     * is, and every touch as the driver reads it. */
    lit_glass_brightness(100);
    vTaskDelay(pdMS_TO_TICKS(5000));
    epd_show_palette_sweep();
    ESP_LOGW(TAG, "EPD_SELFTEST: lit glass; touch it (driver reading -> page point)");
    while (1) {
        int x = 0, y = 0;
        if (lit_glass_touch(&x, &y)) ESP_LOGI(TAG, "touch page=(%d,%d)", x, y);
        vTaskDelay(pdMS_TO_TICKS(30));
    }
#else
    ESP_LOGW(TAG, "EPD_SELFTEST: done; halting. Press RESET to repeat.");
#endif
    while (1) vTaskDelay(pdMS_TO_TICKS(1000));
#endif

#ifdef EPD_PARTIAL_SELFTEST
    /* Partial-refresh bring-up for a 4bpp grey panel, no networking: the
     * checks a photo of a full frame cannot make. A grey ramp goes up first
     * and must not flash or shift through any of what follows, then a large
     * digit ticks 0..9 as grey partials and 0..9 as 1-bit partials (ms per
     * update logged), then a bar is repainted from level 3 to level 11 beside
     * a bar that was painted 11 by the full refresh: a grey partial that lands
     * where a full paint does makes the two indistinguishable. Ends with a
     * full refresh. Enable with -DEPD_PARTIAL_SELFTEST. */
    ESP_LOGW(TAG, "EPD_PARTIAL_SELFTEST: partial refresh checks (no networking)");
    {
        extern char font8x8_basic[128][8];   /* splash.c owns the array */
        const int W = EPD_WIDTH, H = EPD_HEIGHT, pitch = EPD_WIDTH / 2;
        uint8_t *fb = heap_caps_malloc(EPD_BUF_BYTES, TESSERAE_FB_CAPS);
        if (!fb || epd_active_driver()->info.bpp != 4 || !epd_supports_partial()) {
            ESP_LOGE(TAG, "EPD_PARTIAL_SELFTEST: needs a 4bpp panel with partial "
                          "refresh and %u B of PSRAM; halting", (unsigned)EPD_BUF_BYTES);
            while (1) vTaskDelay(pdMS_TO_TICKS(1000));
        }
        /* 4bpp, high nibble = left pixel, 0 black .. 15 white. */
        #define PT_PX(px, py, g) do {                                          \
            uint8_t *b_ = &fb[(size_t)(py) * pitch + ((px) >> 1)];             \
            *b_ = ((px) & 1) ? (uint8_t)((*b_ & 0xF0) | (g))                   \
                             : (uint8_t)((*b_ & 0x0F) | ((g) << 4));           \
        } while (0)
        #define PT_FILL(x0, y0, w0, h0, g)                                     \
            for (int yy_ = (y0); yy_ < (y0) + (h0); yy_++)                     \
                for (int xx_ = (x0); xx_ < (x0) + (w0); xx_++) PT_PX(xx_, yy_, g)

        /* Top half: 16 ramp bars, black at the left. Bottom half: white, with
         * the digit box at the left and the two tone bars at the right. */
        memset(fb, 0xFF, EPD_BUF_BYTES);
        for (int x = 0; x < W; x++) {
            uint8_t g = (uint8_t)(x * 16 / W);
            for (int y = 0; y < H / 2; y++) PT_PX(x, y, g);
        }
        const int margin = H / 24;
        const int box = (H / 2 - 2 * margin) < W / 3 ? (H / 2 - 2 * margin) : W / 3;
        const int bx = margin, by = H / 2 + margin;
        const int scale = box / 10;
        const int gx = bx + (box - 8 * scale) / 2, gy = by + (box - 8 * scale) / 2;
        const int tw = W / 8, th = H / 2 - 2 * margin, ty = H / 2 + margin;
        const int ax = W / 2, bbx = W / 2 + W / 4;   /* bar A (changes), bar B */
        PT_FILL(bx, by, box, box, 12);
        PT_FILL(ax, ty, tw, th, 3);
        PT_FILL(bbx, ty, tw, th, 11);

        panel_port_or_halt("EPD_PARTIAL_SELFTEST");
        epd_init();
        int64_t t0 = esp_timer_get_time();
        epd_display(fb);
        ESP_LOGW(TAG, "EPD_PARTIAL_SELFTEST: base painted in %lld ms. Top: grey "
                      "ramp, black at the left. Bottom: a light grey box (digits) "
                      "and two bars, A dark and B light. Watch the ramp: it must "
                      "not flash or change from here on.",
                 (esp_timer_get_time() - t0) / 1000);
        ESP_LOGW(TAG, "EPD_PARTIAL_SELFTEST: rect-only partials possible: %d",
                 (int)epd_partial_is_rect_safe(EPD_RF_GC16));
        vTaskDelay(pdMS_TO_TICKS(5000));

        static const epd_refresh_t modes[2] = { EPD_RF_GC16, EPD_RF_DU };
        static const char *const names[2] = { "grey (GC16)", "1-bit (DU)" };
        for (int m = 0; m < 2; m++) {
            ESP_LOGW(TAG, "EPD_PARTIAL_SELFTEST: digits 0..9 as %s partials%s",
                     names[m], m == 0
                         ? ": only the digit's changed pixels flash, the box's "
                           "grey stays put"
                         : ": no flash; greys drawn here collapse to black or "
                           "white, so old strokes may leave white marks in the box");
            for (int d = 0; d <= 9; d++) {
                PT_FILL(bx, by, box, box, 12);
                const char *glyph = font8x8_basic['0' + d];
                for (int row = 0; row < 8; row++)            /* LSB = leftmost */
                    for (int col = 0; col < 8; col++)
                        if ((glyph[row] >> col) & 1)
                            PT_FILL(gx + col * scale, gy + row * scale,
                                    scale, scale, 0);
                t0 = esp_timer_get_time();
                epd_init();
                epd_display_partial_mode(fb, bx, by, box, box, modes[m]);
                ESP_LOGW(TAG, "EPD_PARTIAL_SELFTEST: %s digit %d in %lld ms",
                         names[m], d, (esp_timer_get_time() - t0) / 1000);
                vTaskDelay(pdMS_TO_TICKS(1000));
            }
        }

        /* The 1-bit pass left the box's grey as white where strokes were; the
         * driver knows that, so one grey partial must restore it evenly. */
        t0 = esp_timer_get_time();
        epd_init();
        epd_display_partial_mode(fb, bx, by, box, box, EPD_RF_GC16);
        ESP_LOGW(TAG, "EPD_PARTIAL_SELFTEST: box restored by one grey partial in "
                      "%lld ms: it should be even light grey with a clean 9",
                 (esp_timer_get_time() - t0) / 1000);
        vTaskDelay(pdMS_TO_TICKS(3000));

        PT_FILL(ax, ty, tw, th, 11);
        t0 = esp_timer_get_time();
        epd_init();
        epd_display_partial_mode(fb, ax, ty, tw, th, EPD_RF_GC16);
        ESP_LOGW(TAG, "EPD_PARTIAL_SELFTEST: bar A repainted 3 -> 11 in %lld ms. "
                      "A (left) and B (right) should now be the same grey; a "
                      "visible difference means grey partials land off the "
                      "full-paint tone. Full refresh in 30 s.",
                 (esp_timer_get_time() - t0) / 1000);
        vTaskDelay(pdMS_TO_TICKS(30000));

        t0 = esp_timer_get_time();
        epd_init();
        epd_display(fb);
        epd_sleep();
        ESP_LOGW(TAG, "EPD_PARTIAL_SELFTEST: full refresh in %lld ms; done, "
                      "halting. Press RESET to repeat.",
                 (esp_timer_get_time() - t0) / 1000);
        #undef PT_FILL
        #undef PT_PX
        free(fb);
    }
    while (1) vTaskDelay(pdMS_TO_TICKS(1000));
#endif

#ifdef OVERLAY_SELFTEST
    /* Overlay bring-up (partial-refresh boards): paint a gray-band base, then
     * run a synthetic overlay spec offline -- one invert target and one slot
     * fed by a code-drawn digits atlas -- cycling values 0-9 with DU partial
     * refreshes and per-op timings on serial. No networking. */
    ESP_LOGW(TAG, "OVERLAY_SELFTEST: partial-refresh cycle (no networking)");
    {
        /* Up to 32 small targets (cap-raise verification: a grid of tiles
         * sized to the panel, 8x4 on the E1003, 2x4 on the Sticky) plus the
         * digits slot. Built at runtime to keep the literal sane. */
        const int bpp   = epd_active_driver()->info.bpp;
        const int tcols = (EPD_WIDTH - 40) / 220 > 8 ? 8 : (EPD_WIDTH - 40) / 220;
        const int trows = (EPD_HEIGHT - 140) / 140 > 4 ? 4 : (EPD_HEIGHT - 140) / 140;
        const int ntargets = tcols * trows;
        const int slot_y = EPD_HEIGHT - 60;
        char *spec_json = malloc(8192);
        int sj = snprintf(spec_json, 8192,
            "{\"schema\":1,\"frame_digest\":\"0000000000000000\",\"targets\":[");
        for (int i = 0; i < ntargets; i++) {
            sj += snprintf(spec_json + sj, 8192 - (size_t)sj,
                "%s{\"id\":\"t%d\",\"x\":%d,\"y\":%d,\"w\":180,\"h\":120,"
                "\"echo\":\"invert\"}", i ? "," : "", i,
                40 + (i % tcols) * 220, 40 + (i / tcols) * 140);
        }
        sj += snprintf(spec_json + sj, 8192 - (size_t)sj, "],"
            "\"slots\":[{\"id\":\"s1\",\"x\":140,\"y\":%d,\"w\":200,\"h\":32,"
            "\"key\":\"v\",\"align\":\"right\",\"atlas\":\"a1\"}],"
            "\"atlases\":[{\"id\":\"a1\",\"digest\":\"0000000000000000\","
            "\"height\":32,\"url\":\"-\",\"format\":\"4bpp-gray\",\"glyphs\":{"
            "\"0\":{\"x\":0,\"w\":20},\"1\":{\"x\":20,\"w\":20},"
            "\"2\":{\"x\":40,\"w\":20},\"3\":{\"x\":60,\"w\":20},"
            "\"4\":{\"x\":80,\"w\":20},\"5\":{\"x\":100,\"w\":20},"
            "\"6\":{\"x\":120,\"w\":20},\"7\":{\"x\":140,\"w\":20},"
            "\"8\":{\"x\":160,\"w\":20},\"9\":{\"x\":180,\"w\":20}}}]}", slot_y);
        (void)sj;
        overlay_spec_t *sp = malloc(sizeof *sp);
        uint8_t *base = heap_caps_malloc(EPD_BUF_BYTES, TESSERAE_FB_CAPS);
        enum { AW = 200, AH = 32, GW = 20 };
        uint8_t *atlas = heap_caps_malloc(AW / 2 * AH, TESSERAE_FB_CAPS);
        if (!sp || !base || !atlas || !spec_json ||
            !overlay_spec_parse(spec_json, (size_t)sj,
                                EPD_WIDTH, EPD_HEIGHT, sp)) {
            ESP_LOGE(TAG, "OVERLAY_SELFTEST: setup failed");
        } else {
            /* Digits atlas: 200x32 4bpp seven-segment, black on white. */
            memset(atlas, 0xFF, AW / 2 * AH);
            static const uint8_t SEG[10] = {0x3F,0x06,0x5B,0x4F,0x66,0x6D,0x7D,0x07,0x7F,0x6F};
            for (int d = 0; d < 10; d++) {
                for (int yy = 0; yy < AH; yy++) {
                    for (int xx = 2; xx < GW - 2; xx++) {
                        uint8_t sgs = SEG[d];
                        bool topH = yy < 4, midH = yy >= 14 && yy < 18, botH = yy >= AH - 4;
                        bool lftV = xx < 6, rgtV = xx >= GW - 8;
                        bool on = (topH && (sgs & 0x01)) || (botH && (sgs & 0x08)) ||
                                  (midH && (sgs & 0x40)) ||
                                  (lftV && ((yy < 16 && (sgs & 0x20)) || (yy >= 16 && (sgs & 0x10)))) ||
                                  (rgtV && ((yy < 16 && (sgs & 0x02)) || (yy >= 16 && (sgs & 0x04))));
                        if (on) {
                            int ax = d * GW + xx;
                            uint8_t *b = &atlas[(size_t)yy * (AW / 2) + ax / 2];
                            *b = (ax & 1) ? (uint8_t)(*b & 0xF0) : (uint8_t)(*b & 0x0F);
                        }
                    }
                }
            }
            sp->atlases[0].bits = atlas;

            /* Gray ramp base, top to bottom, at the panel's own depth. */
            const int pitch = EPD_BUF_BYTES / EPD_HEIGHT;
            for (int yy = 0; yy < EPD_HEIGHT; yy++) {
                uint8_t fill;
                if (bpp == 4)      { uint8_t g = (uint8_t)((yy * 16) / EPD_HEIGHT); fill = (uint8_t)((g << 4) | g); }
                else if (bpp == 2) { uint8_t g = (uint8_t)((yy * 4) / EPD_HEIGHT);  fill = (uint8_t)(g * 0x55); }
                else               { fill = ((yy * 2) / EPD_HEIGHT) ? 0xFF : 0x00; }
                memset(base + (size_t)yy * pitch, fill, pitch);
            }
            panel_port_or_halt("OVERLAY_SELFTEST");
            epd_init();
            ESP_LOGW(TAG, "OVERLAY_SELFTEST: painting base (GC16 full)...");
            epd_display(base);

            ESP_LOGW(TAG, "OVERLAY_SELFTEST: %d targets parsed (cap %d)",
                     sp->n_targets, OVERLAY_MAX_TARGETS);

            /* Hit-test cost across 32 targets: worst case is a miss (walks
             * the whole list). Should be microseconds per lookup. */
            int64_t t0 = esp_timer_get_time();
            volatile int hits = 0;
            for (int i = 0; i < 10000; i++)
                if (overlay_hit_target(sp, (i * 37) % EPD_WIDTH,
                                       (i * 53) % EPD_HEIGHT)) hits++;
            ESP_LOGW(TAG, "OVERLAY_SELFTEST: 10000 hit-tests in %lld us (%d hits)",
                     esp_timer_get_time() - t0, hits);

            overlay_hygiene_t hy; overlay_hygiene_reset(&hy);
            /* Echo three scattered targets (first, middle, last). */
            const int tap_idx[3] = { 0, ntargets / 2, ntargets - 1 };
            for (int i = 0; i < 3; i++) {
                const int tx = 40 + (tap_idx[i] % tcols) * 220 + 10;
                const int ty = 40 + (tap_idx[i] / tcols) * 140 + 10;
                const overlay_target_t *t = overlay_hit_target(sp, tx, ty);
                if (!t) { ESP_LOGE(TAG, "OVERLAY_SELFTEST: tap %d missed!", i); continue; }
                t0 = esp_timer_get_time();
                overlay_invert_rect(base, EPD_WIDTH, EPD_HEIGHT, bpp, t->x, t->y, t->w, t->h);
                epd_display_partial(base, t->x, t->y, t->w, t->h, true);
                overlay_hygiene_tick(&hy);
                ESP_LOGW(TAG, "OVERLAY_SELFTEST: echo '%s' in %lld ms",
                         t->id, (esp_timer_get_time() - t0) / 1000);
                vTaskDelay(pdMS_TO_TICKS(400));
            }

            uint8_t *pristine = heap_caps_malloc(EPD_BUF_BYTES, TESSERAE_FB_CAPS);
            if (pristine) memcpy(pristine, base, EPD_BUF_BYTES);
            int64_t seq = -1;
            for (int d = 0; d <= 9 && pristine; d++) {
                char doc[64];
                snprintf(doc, sizeof doc, "{\"seq\":%d,\"values\":{\"v\":\"%d\"}}", d + 1, d);
                if (!overlay_values_apply(sp, doc, strlen(doc), &seq)) continue;
                overlay_slot_t *sl = &sp->slots[0];
                t0 = esp_timer_get_time();
                overlay_draw_slot(base, pristine, EPD_WIDTH, EPD_HEIGHT, bpp, sl,
                                  &sp->atlases[0]);
                bool full = overlay_hygiene_tick(&hy);
                if (full) { epd_display(base); overlay_hygiene_reset(&hy); }
                else epd_display_partial(base, sl->x, sl->y, sl->w, sl->h, true);
                ESP_LOGW(TAG, "OVERLAY_SELFTEST: slot=\"%s\" in %lld ms%s",
                         sl->value, (esp_timer_get_time() - t0) / 1000,
                         full ? " (hygiene GC16 full)" : "");
                vTaskDelay(pdMS_TO_TICKS(800));
            }
            epd_sleep();
            ESP_LOGW(TAG, "OVERLAY_SELFTEST: done; halting. Press RESET to repeat.");
        }
    }
    while (1) vTaskDelay(pdMS_TO_TICKS(1000));
#endif

#if defined(TOUCH3_SELFTEST) && defined(BOARD_HAS_TOUCH) && \
    defined(BOARD_OVERLAY_PARTIAL)
    /* Touch-v3 bring-up (E1003): render all four primitives from a synthetic
     * spec onto a blank frame, then exercise each interaction offline with DU
     * partial refreshes and per-op timings on serial. This is the on-hardware
     * validator for the geometry + feedback paths while the server's Phase-1
     * endpoints (/frame/spec, /interact, /frame/stream) do not exist yet, so
     * there is nothing to fetch. No networking.
     *
     * What to check on the glass, against the server's canvas preview:
     *   - button: rounded frame, 2 px stroke, radius 12; press inverts the rect
     *   - switch: pill track, thumb parked left (off) / right (on), mid fill on
     *   - slider: 8 px track inset 20, 36 px paper thumb, mid active fill,
     *             value_text tracking the thumb
     *   - stepper: rounded frame, soft dividers at the thirds, minus bar and
     *              plus cross, value centred
     * Latency target is <= ~500 ms per DU rect (firmware-spec §12). */
    ESP_LOGW(TAG, "TOUCH3_SELFTEST: primitive render + feedback (no networking)");
    {
        /* One atlas: digits + '%' at 28/700, the contract's "value" role. The
         * strip is INK scale (0 = paper .. 15 = ink) like a real v3 atlas, NOT
         * the panel's white-scale -- t3_draw_text inverts on the way out. */
        enum { AW = 220, AH = 32, GW = 20 };
        char *spec_json = malloc(4096);
        t3_spec_t *sp = malloc(sizeof *sp);
        uint8_t *base = heap_caps_malloc(EPD_BUF_BYTES,
                                         TESSERAE_FB_CAPS);
        uint8_t *atlas = heap_caps_malloc(AW / 2 * AH,
                                          TESSERAE_FB_CAPS);
        int sj = 0;
        if (spec_json)
            sj = snprintf(spec_json, 4096,
              "{\"layout_digest\":\"5e1f7e57\","
              "\"atlases\":[{\"id\":\"v28\",\"digest\":\"selftest\","
              " \"url\":\"-\",\"format\":\"gray4\",\"px\":28,\"weight\":700,"
              " \"strip_w\":%d,\"strip_h\":%d,\"ascent\":26,\"descent\":6,"
              " \"space_adv\":10,\"glyphs\":{"
              "  \"0\":{\"x\":0,\"w\":18,\"adv\":20},"
              "  \"1\":{\"x\":20,\"w\":18,\"adv\":20},"
              "  \"2\":{\"x\":40,\"w\":18,\"adv\":20},"
              "  \"3\":{\"x\":60,\"w\":18,\"adv\":20},"
              "  \"4\":{\"x\":80,\"w\":18,\"adv\":20},"
              "  \"5\":{\"x\":100,\"w\":18,\"adv\":20},"
              "  \"6\":{\"x\":120,\"w\":18,\"adv\":20},"
              "  \"7\":{\"x\":140,\"w\":18,\"adv\":20},"
              "  \"8\":{\"x\":160,\"w\":18,\"adv\":20},"
              "  \"9\":{\"x\":180,\"w\":18,\"adv\":20},"
              "  \"%%\":{\"x\":200,\"w\":18,\"adv\":20}}}],"
              "\"primitives\":["
              /* Icon + label exercises the bundled Phosphor path; with no font
               * built in it degrades to label-only, which is also worth
               * seeing on the glass. */
              " {\"id\":\"btn_scene\",\"type\":\"button\","
              "  \"rect\":{\"x\":120,\"y\":160,\"w\":320,\"h\":120},"
              "  \"icon\":{\"name\":\"lightbulb\",\"weight\":\"bold\",\"px\":48},"
              "  \"action\":{\"tier\":1,\"type\":\"ha\"}},"
              " {\"id\":\"sw_desk\",\"type\":\"switch\","
              "  \"rect\":{\"x\":520,\"y\":160,\"w\":320,\"h\":120},"
              "  \"value_key\":\"ha:light.desk\",\"state\":\"off\","
              "  \"action\":{\"tier\":1,\"type\":\"ha\"}},"
              " {\"id\":\"sl_bri\",\"type\":\"slider\","
              "  \"rect\":{\"x\":120,\"y\":360,\"w\":720,\"h\":140},"
              "  \"axis\":\"x\",\"min\":0,\"max\":100,\"step\":5,\"value\":40,"
              "  \"value_text\":{\"atlas\":\"v28\",\"align\":\"center\","
              "                  \"suffix\":\"%%\",\"max_chars\":4},"
              "  \"action\":{\"tier\":1,\"type\":\"ha\"}},"
              " {\"id\":\"st_vol\",\"type\":\"stepper\","
              "  \"rect\":{\"x\":120,\"y\":560,\"w\":360,\"h\":120},"
              "  \"min\":0,\"max\":30,\"step\":1,\"value\":12,"
              "  \"value_text\":{\"atlas\":\"v28\",\"align\":\"center\","
              "                  \"max_chars\":2},"
              "  \"action\":{\"tier\":1,\"type\":\"ha\"}}]}",
              AW, AH);

        if (!spec_json || !sp || !base || !atlas ||
            !t3_spec_parse(spec_json, (size_t)sj, EPD_WIDTH, EPD_HEIGHT, sp)) {
            ESP_LOGE(TAG, "TOUCH3_SELFTEST: setup failed");
        } else {
            /* Seven-segment digits + a '%' block, drawn in INK scale. */
            memset(atlas, 0x00, AW / 2 * AH);          /* 0x0 = paper */
            static const uint8_t SEG[10] = {0x3F,0x06,0x5B,0x4F,0x66,
                                            0x6D,0x7D,0x07,0x7F,0x6F};
            for (int d = 0; d < 11; d++) {
                for (int yy = 0; yy < AH; yy++) {
                    for (int xx = 2; xx < GW - 2; xx++) {
                        bool on;
                        if (d == 10) {                  /* '%': two blobs + bar */
                            on = (yy < 10 && xx < 8) || (yy >= AH - 10 && xx >= GW - 10) ||
                                 (xx + yy > GW - 4 && xx + yy < GW + 2);
                        } else {
                            uint8_t sgs = SEG[d];
                            bool topH = yy < 4, midH = yy >= 14 && yy < 18;
                            bool botH = yy >= AH - 4;
                            bool lftV = xx < 6, rgtV = xx >= GW - 8;
                            on = (topH && (sgs & 0x01)) || (botH && (sgs & 0x08)) ||
                                 (midH && (sgs & 0x40)) ||
                                 (lftV && ((yy < 16 && (sgs & 0x20)) ||
                                           (yy >= 16 && (sgs & 0x10)))) ||
                                 (rgtV && ((yy < 16 && (sgs & 0x02)) ||
                                           (yy >= 16 && (sgs & 0x04))));
                        }
                        if (!on) continue;
                        int ax = d * GW + xx;
                        if (ax >= AW) continue;
                        uint8_t *b = &atlas[(size_t)yy * (AW / 2) + ax / 2];
                        /* 0xF = full ink in the atlas's own scale. */
                        *b = (ax & 1) ? (uint8_t)(*b | 0x0F)
                                      : (uint8_t)(*b | 0xF0);
                    }
                }
            }
            sp->atlases[0].bits = atlas;

            /* Blank paper frame: this stands in for the server's image with
             * the control rects left blank. Panel scale, so 0xF = white. */
            memset(base, 0xFF, EPD_BUF_BYTES);

            panel_port_or_halt("TOUCH3_SELFTEST");
            epd_init();
            int64_t t0 = esp_timer_get_time();
            for (int i = 0; i < sp->n_prims; i++)
                t3_draw_primitive(base, EPD_WIDTH, EPD_HEIGHT, 4, sp,
                                  &sp->prims[i]);
            ESP_LOGW(TAG, "TOUCH3_SELFTEST: composed %d primitives in %lld us",
                     sp->n_prims, esp_timer_get_time() - t0);
            {   /* Report the icon path's state explicitly: a missing font is a
                 * silent label-only degrade otherwise. */
                t3_icon_ref_t probe = { .present = true, .px = 48 };
                snprintf(probe.name, sizeof probe.name, "lightbulb");
                int iw = t3_icon_width(&probe);
                ESP_LOGW(TAG, "TOUCH3_SELFTEST: icon 'lightbulb' -> %s",
                         iw ? "rendered from bundled Phosphor"
                            : "NO FONT (buttons are label-only)");
            }
            ESP_LOGW(TAG, "TOUCH3_SELFTEST: painting base (GC16 full)...");
            epd_display(base);

            /* Hit-test cost: a miss walks the whole primitive list. */
            t0 = esp_timer_get_time();
            volatile int hits = 0;
            for (int i = 0; i < 10000; i++)
                if (t3_hit(sp, (i * 37) % EPD_WIDTH,
                           (i * 53) % EPD_HEIGHT) >= 0) hits++;
            ESP_LOGW(TAG, "TOUCH3_SELFTEST: 10000 hit-tests in %lld us (%d hits)",
                     esp_timer_get_time() - t0, hits);

            /* 0. Waveform sweep. Mode numbers index the waveform table in the
             * PANEL's flash, so which index is A2 is a hardware fact, not a
             * constant -- measure rather than assume (DU's real 1.07 s already
             * disproved this driver's "~300 ms" comment). Same rect each time,
             * inverted between passes so every mode has real work to do. */
            {
                extern int it8951_bench_wave(const uint8_t *, int, int, int,
                                             int, int);
                t3_prim_t *bench = t3_prim_by_id(sp, "sw_desk");
                t3_rect_t br = t3_feedback_rect(sp, bench);
                ESP_LOGW(TAG, "TOUCH3_SELFTEST: waveform sweep on %dx%d rect",
                         br.w, br.h);
                for (int mode = 1; mode <= 7; mode++) {
                    overlay_invert_rect(base, EPD_WIDTH, EPD_HEIGHT, 4,
                                        br.x, br.y, br.w, br.h);
                    int ms = it8951_bench_wave(base, br.x, br.y, br.w, br.h,
                                               mode);
                    ESP_LOGW(TAG, "TOUCH3_SELFTEST:   mode %d -> %d ms", mode,
                             ms);
                    vTaskDelay(pdMS_TO_TICKS(250));
                }
                /* Leave the rect as it started (7 inversions = inverted). */
                overlay_invert_rect(base, EPD_WIDTH, EPD_HEIGHT, 4,
                                    br.x, br.y, br.w, br.h);
                epd_display(base);
            }

            /* 1. Button press: invert the rect, then restore. */
            t3_prim_t *bp = t3_prim_by_id(sp, "btn_scene");
            for (int i = 0; i < 2; i++) {
                t0 = esp_timer_get_time();
                if (i == 0)
                    overlay_invert_rect(base, EPD_WIDTH, EPD_HEIGHT, 4,
                                        bp->rect.x, bp->rect.y,
                                        bp->rect.w, bp->rect.h);
                else
                    t3_draw_primitive(base, EPD_WIDTH, EPD_HEIGHT, 4, sp, bp);
                epd_display_partial_mode(base, bp->rect.x, bp->rect.y,
                                         bp->rect.w, bp->rect.h, EPD_RF_DU);
                ESP_LOGW(TAG, "TOUCH3_SELFTEST: button %s in %lld ms",
                         i == 0 ? "press" : "release",
                         (esp_timer_get_time() - t0) / 1000);
                vTaskDelay(pdMS_TO_TICKS(500));
            }

            /* 2. Switch: toggle twice, refreshing only the track. */
            t3_prim_t *wp = t3_prim_by_id(sp, "sw_desk");
            for (int i = 0; i < 2; i++) {
                wp->state = !wp->state;
                t3_rect_t tr = t3_feedback_rect(sp, wp);
                t0 = esp_timer_get_time();
                t3_draw_primitive(base, EPD_WIDTH, EPD_HEIGHT, 4, sp, wp);
                epd_display_partial_mode(base, tr.x, tr.y, tr.w, tr.h,
                                         EPD_RF_DU);
                ESP_LOGW(TAG, "TOUCH3_SELFTEST: switch -> %s in %lld ms "
                              "(track %dx%d)", wp->state ? "on" : "off",
                         (esp_timer_get_time() - t0) / 1000, tr.w, tr.h);
                vTaskDelay(pdMS_TO_TICKS(500));
            }

            /* 3. Slider: sweep by simulating drag points across the track,
             * verifying the value math and the live thumb + value_text repaint. */
            t3_prim_t *slp = t3_prim_by_id(sp, "sl_bri");
            int origin = 0, len = 0;
            t3_slider_track(slp, &origin, &len);
            for (int i = 0; i <= 4; i++) {
                int fx = origin + (len * i) / 4;
                float v = t3_slider_value_at(slp, fx, slp->rect.y + slp->rect.h / 2);
                slp->value = v;
                t3_rect_t fr = t3_feedback_rect(sp, slp);
                t0 = esp_timer_get_time();
                t3_draw_primitive(base, EPD_WIDTH, EPD_HEIGHT, 4, sp, slp);
                epd_display_partial_mode(base, fr.x, fr.y, fr.w, fr.h,
                                         EPD_RF_DU);
                ESP_LOGW(TAG, "TOUCH3_SELFTEST: slider x=%d -> %d%% in %lld ms",
                         fx, (int)v, (esp_timer_get_time() - t0) / 1000);
                vTaskDelay(pdMS_TO_TICKS(400));
            }

            /* 4. Stepper: plus three times, then minus once. */
            t3_prim_t *stp = t3_prim_by_id(sp, "st_vol");
            for (int i = 0; i < 4; i++) {
                int zone = (i < 3) ? 1 : -1;
                stp->value = t3_snap(stp, stp->value +
                                     (zone > 0 ? stp->vstep : -stp->vstep));
                t0 = esp_timer_get_time();
                t3_draw_primitive(base, EPD_WIDTH, EPD_HEIGHT, 4, sp, stp);
                epd_display_partial_mode(base, stp->rect.x, stp->rect.y,
                                         stp->rect.w, stp->rect.h, EPD_RF_DU);
                ESP_LOGW(TAG, "TOUCH3_SELFTEST: stepper %s -> %d in %lld ms",
                         zone > 0 ? "+" : "-", (int)stp->value,
                         (esp_timer_get_time() - t0) / 1000);
                vTaskDelay(pdMS_TO_TICKS(400));
            }

            /* 4b. Waveform A/B. The timing sweep above cannot answer the two
             * questions that actually decide which waveform ships, so judge
             * them by eye here:
             *
             *   1. Does the switch's ON track render as GRAY? primitives.json
             *      fills it with `mid` (level 8 of 15). A 2-LEVEL waveform --
             *      both DU and A2 -- has no middle level and thresholds it to
             *      solid black, which also swallows the ink thumb sitting on
             *      top. Only a grayscale waveform can show it as intended.
             *   2. How badly does it ghost over repeated toggles?
             *
             * Mode 1 (DU) runs first as the baseline you already know. Each
             * candidate starts from a GC16 full clear so the previous mode's
             * ghosting cannot contaminate the next one's verdict, and the
             * STEPPER displays the mode number currently under test.
             *
             * OPT-IN (-DTOUCH3_WAVEFORM_AB): it costs ~110 s before the
             * interactive phase, which is pure friction now that mode 5 is
             * settled. Turn it back on when bringing up a new panel, whose
             * waveform table will differ again. */
#ifdef TOUCH3_WAVEFORM_AB
            {
                extern int it8951_bench_wave(const uint8_t *, int, int, int,
                                             int, int);
                static const int CAND[] = { 1, 3, 5, 7 };
                t3_prim_t *wp2 = t3_prim_by_id(sp, "sw_desk");
                t3_prim_t *sp2 = t3_prim_by_id(sp, "st_vol");
                t3_rect_t wr = t3_feedback_rect(sp, wp2);

                for (unsigned c = 0; c < sizeof CAND / sizeof CAND[0]; c++) {
                    int m = CAND[c];
                    /* Clean slate + label the panel with the mode number. */
                    wp2->state = false;
                    t3_draw_primitive(base, EPD_WIDTH, EPD_HEIGHT, 4, sp, wp2);
                    sp2->value = (float)m;
                    t3_draw_primitive(base, EPD_WIDTH, EPD_HEIGHT, 4, sp, sp2);
                    epd_display(base);
                    ESP_LOGW(TAG, "TOUCH3_SELFTEST: === waveform %d (stepper "
                                  "shows %d) ===", m, m);
                    vTaskDelay(pdMS_TO_TICKS(1200));

                    /* Toggle repeatedly so ghosting has a chance to build. */
                    for (int i = 0; i < 6; i++) {
                        wp2->state = !wp2->state;
                        t3_draw_primitive(base, EPD_WIDTH, EPD_HEIGHT, 4, sp,
                                          wp2);
                        int ms = it8951_bench_wave(base, wr.x, wr.y, wr.w,
                                                   wr.h, m);
                        ESP_LOGW(TAG, "TOUCH3_SELFTEST:   mode %d toggle %d "
                                      "-> %s in %d ms", m, i + 1,
                                 wp2->state ? "on" : "off", ms);
                        vTaskDelay(pdMS_TO_TICKS(600));
                    }

                    /* Leave it ON and hold, so the mid-gray track fill is on
                     * the glass to be judged. */
                    wp2->state = true;
                    t3_draw_primitive(base, EPD_WIDTH, EPD_HEIGHT, 4, sp, wp2);
                    it8951_bench_wave(base, wr.x, wr.y, wr.w, wr.h, m);
                    ESP_LOGW(TAG, "TOUCH3_SELFTEST:   mode %d: LOOK NOW -- is "
                                  "the ON track grey (not solid black), and is "
                                  "the thumb visible? ghosting?", m);
                    vTaskDelay(pdMS_TO_TICKS(5000));
                }
                /* Restore a clean panel for the interactive phase. */
                wp2->state = false;
                sp2->value = 14;
                t3_draw_primitive(base, EPD_WIDTH, EPD_HEIGHT, 4, sp, wp2);
                t3_draw_primitive(base, EPD_WIDTH, EPD_HEIGHT, 4, sp, sp2);
                epd_display(base);
                ESP_LOGW(TAG, "TOUCH3_SELFTEST: waveform A/B done");
            }
#endif /* TOUCH3_WAVEFORM_AB */

            /* 5. INTERACTIVE: drive the controls with a real finger. Runs the
             * same engine calls the production tier engine uses (hit-test ->
             * classify -> mutate -> redraw -> A2 partial), just without the
             * server report, so the controls behave exactly as they will in
             * the field and the whole thing works offline. Also confirms
             * orientation for free: a tap must change the control you touched
             * (firmware-spec §2 -- rects are already in framebuffer space).
             *
             * Loops until RESET rather than timing out, so the panel stays
             * usable for as long as you want to poke at it. */
            if (touch_init() == ESP_OK) {
                ESP_LOGW(TAG, "TOUCH3_SELFTEST: INTERACTIVE -- tap the button, "
                              "switch and stepper zones, drag the slider. "
                              "Press RESET to exit.");
                int partials = 0;
                for (;;) {
                    if (!touch_int_asserted()) {
                        vTaskDelay(pdMS_TO_TICKS(20));
                        continue;
                    }
                    touch_stroke_t st;
                    touch_capture_stroke(&st, TOUCH_FIRST_POINT_MS,
                                         TOUCH_CAP_MS);
                    if (!st.valid) continue;

                    int idx = t3_hit(sp, st.x0, st.y0);
                    if (idx < 0) {
                        ESP_LOGW(TAG, "TOUCH3_SELFTEST: tap (%d,%d) -> (miss)",
                                 st.x0, st.y0);
                        continue;
                    }
                    t3_prim_t *p = &sp->prims[idx];
                    t3_rect_t fr = t3_feedback_rect(sp, p);
                    char what[32] = "";
                    int64_t tt = esp_timer_get_time();

                    switch (p->type) {
                    case T3_BUTTON:
                        /* Momentary: invert, hold so the press registers, then
                         * restore. The hold is 400 ms rather than a token
                         * 120 ms because production has a /interact round trip
                         * in the same gap -- this keeps the two paths' timing
                         * comparable, and gives the panel time to settle before
                         * the same rect is refreshed again. */
                        overlay_invert_rect(base, EPD_WIDTH, EPD_HEIGHT, 4,
                                            p->rect.x, p->rect.y,
                                            p->rect.w, p->rect.h);
                        epd_display_partial_mode(base, p->rect.x, p->rect.y,
                                                 p->rect.w, p->rect.h,
                                                 EPD_RF_DU);
                        vTaskDelay(pdMS_TO_TICKS(400));
                        t3_draw_primitive(base, EPD_WIDTH, EPD_HEIGHT, 4, sp, p);
                        snprintf(what, sizeof what, "pressed");
                        partials++;   /* the invert above is its own partial;
                                       * the restore below counts separately */
                        break;
                    case T3_SWITCH:
                        p->state = !p->state;
                        t3_draw_primitive(base, EPD_WIDTH, EPD_HEIGHT, 4, sp, p);
                        snprintf(what, sizeof what, "-> %s",
                                 p->state ? "on" : "off");
                        break;
                    case T3_SLIDER:
                        /* Settle on the LIFT point, so a drag lands where the
                         * finger left the glass. */
                        p->value = t3_slider_value_at(p, st.x1, st.y1);
                        t3_draw_primitive(base, EPD_WIDTH, EPD_HEIGHT, 4, sp, p);
                        snprintf(what, sizeof what, "-> %d", (int)p->value);
                        break;
                    case T3_STEPPER: {
                        int zone = t3_stepper_zone(p, st.x0, st.y0);
                        if (zone == 0) {      /* centre third is inert */
                            ESP_LOGW(TAG, "TOUCH3_SELFTEST: '%s' value zone "
                                          "(no change)", p->id);
                            continue;
                        }
                        p->value = t3_snap(p, p->value + (zone > 0 ? p->vstep
                                                                  : -p->vstep));
                        t3_draw_primitive(base, EPD_WIDTH, EPD_HEIGHT, 4, sp, p);
                        snprintf(what, sizeof what, "%s -> %d",
                                 zone > 0 ? "+" : "-", (int)p->value);
                        break;
                    }
                    }

                    /* Ghosting hygiene, same rule as the tier engine: a full
                     * GC16 every T3_HYGIENE_N partials. A2 ghosts more than
                     * DU, so this is what keeps the panel clean -- watch for
                     * the flash and judge whether N=8 is right. */
                    if (++partials >= T3_HYGIENE_N) {
                        partials = 0;
                        ESP_LOGW(TAG, "TOUCH3_SELFTEST: hygiene GC16");
                        epd_display(base);
                    } else {
                        epd_display_partial_mode(base, fr.x, fr.y, fr.w, fr.h,
                                                 EPD_RF_DU);
                    }
                    ESP_LOGW(TAG, "TOUCH3_SELFTEST: %s '%s' %s in %lld ms",
                             t3_ptype_name(p->type), p->id, what,
                             (esp_timer_get_time() - tt) / 1000);
                }
            }

            epd_sleep();
            ESP_LOGW(TAG, "TOUCH3_SELFTEST: done; halting. Press RESET to repeat.");
        }
    }
    while (1) vTaskDelay(pdMS_TO_TICKS(1000));
#endif

#ifdef DECK_SD_SELFTEST
    /* Deck-cache bring-up: mount the card, run one frame-sized write ->
     * read-back -> digest-verify round trip through the REAL cache path
     * (tmp+rename, sha256 gate), report free space, halt. No networking, no
     * panel refresh. Enable with -DDECK_SD_SELFTEST (see the -sdtest env). */
    ESP_LOGW(TAG, "DECK_SD_SELFTEST: mount + write/read/verify (no networking)");
    if (!sdcard_mount()) {
        ESP_LOGE(TAG, "DECK_SD_SELFTEST: mount FAILED (no card / bad card / wiring)");
    } else {
        ESP_LOGW(TAG, "DECK_SD_SELFTEST: mounted, %llu MB free",
                 (unsigned long long)(sdcard_free_bytes() >> 20));
        {
            /* Raw block-layer benchmark (bypasses FATFS): 64 sectors (32 KB)
             * written + read at a scratch LBA far past the filesystem head.
             * Separates bus/card behaviour from filesystem overhead. */
            sdmmc_card_t *card = (sdmmc_card_t *)sdcard_handle();
            uint8_t *sec = heap_caps_malloc(64 * 512, MALLOC_CAP_DMA);
            if (card && sec) {
                for (int i = 0; i < 64 * 512; i++) sec[i] = (uint8_t)(i * 7);
                int64_t rb0 = esp_timer_get_time();
                esp_err_t we = sdmmc_write_sectors(card, sec, 4000000, 64);
                int64_t rb1 = esp_timer_get_time();
                esp_err_t re = sdmmc_read_sectors(card, sec, 4000000, 64);
                int64_t rb2 = esp_timer_get_time();
                ESP_LOGW(TAG, "DECK_SD_SELFTEST: raw 32KB write=%lldms (%s) read=%lldms (%s)",
                         (rb1 - rb0) / 1000, esp_err_to_name(we),
                         (rb2 - rb1) / 1000, esp_err_to_name(re));
                int64_t rb3 = esp_timer_get_time();
                for (int i = 0; i < 8; i++)
                    sdmmc_write_sectors(card, sec, 4000100 + i, 1);
                int64_t rb4 = esp_timer_get_time();
                ESP_LOGW(TAG, "DECK_SD_SELFTEST: raw 8x single-sector writes=%lldms total",
                         (rb4 - rb3) / 1000);
                free(sec);
            }
        }
        size_t n = EPD_BUF_BYTES;
        uint8_t *buf = heap_caps_malloc(n, TESSERAE_FB_CAPS);
        if (!buf) buf = malloc(n);
        if (!buf) {
            ESP_LOGE(TAG, "DECK_SD_SELFTEST: OOM for %u-byte test frame", (unsigned)n);
        } else {
            for (size_t i = 0; i < n; i++) buf[i] = (uint8_t)(i * 31 + (i >> 8));
            uint8_t sha[32];
            char digest[DECK_DIGEST_HEX + 1];
            deck_sha256(buf, n, sha);
            deck_digest_hex16(sha, digest);
            bool w = deck_cache_write_frame("sdtest", digest, buf, n, (uint32_t)n);
            ESP_LOGW(TAG, "DECK_SD_SELFTEST: write+verify %s (%u bytes, digest %s)",
                     w ? "OK" : "FAILED", (unsigned)n, digest);
            uint8_t *back = NULL;
            bool r = w && deck_cache_read_frame("sdtest", digest, (uint32_t)n, &back);
            bool same = r && memcmp(buf, back, n) == 0;
            ESP_LOGW(TAG, "DECK_SD_SELFTEST: read-back %s, contents %s",
                     r ? "OK" : "FAILED", same ? "MATCH" : "MISMATCH");
            free(back);
#ifdef EPD_PIN_VCC_EN
            /* E1003: repeat one pass with the IT8951 rails CUT -- the state
             * mid-wake after a panel sleep, when deck/overlay code may still
             * write to the card. Tells us whether the unpowered controller's
             * bus clamp breaks SD at this clock. */
            gpio_set_level((gpio_num_t)EPD_PIN_EN, 0);
            gpio_set_level((gpio_num_t)EPD_PIN_VCC_EN, 0);
            vTaskDelay(pdMS_TO_TICKS(50));
            bool w2 = deck_cache_write_frame("sdtest2", digest, buf, n, (uint32_t)n);
            uint8_t *back2 = NULL;
            bool r2 = w2 && deck_cache_read_frame("sdtest2", digest, (uint32_t)n, &back2);
            ESP_LOGW(TAG, "DECK_SD_SELFTEST: rails-OFF pass %s",
                     (w2 && r2) ? "OK" : "FAILED");
            free(back2);
            deck_cache_delete("sdtest2", digest);
            gpio_set_level((gpio_num_t)EPD_PIN_EN, 1);
            gpio_set_level((gpio_num_t)EPD_PIN_VCC_EN, 1);
#endif
            free(buf);
            deck_cache_delete("sdtest", digest);
            ESP_LOGW(TAG, "DECK_SD_SELFTEST: %s. Press RESET to repeat.",
                     (w && r && same) ? "ALL CHECKS PASSED" : "FAILED");
        }
        sdcard_unmount();
    }
    while (1) vTaskDelay(pdMS_TO_TICKS(1000));
#endif

    /* Battery-empty gate first (a flat cell should not pay for radio bring-up
     * or a portal), then the factory-reset hold -- both before any NVS/WiFi
     * init so the erase path is race-free. */
    battery_goodbye_check(settings_mode);
    bool maintenance_requested = maybe_factory_reset_hold(woke_btn, first_boot);
#ifdef NATIVE_UI
    /* The native UI saw the hold while it was up and restarted for it. The
     * check above has already run on a key still held: on into the factory
     * reset, or back here on its release. */
    if (native_maintenance_asked(reset_reason)) maintenance_requested = true;
#endif

#if TESSERAE_BLE_PHOTO_ENABLED
    rest_config_load();
    if (!maintenance_requested && run_manual_photo_mode(woke_by_button)) return;
#endif
    /* The cold-boot splash paints BEFORE the radio comes up. It used to run
     * right after wifi_manager_init(), so the panel controller's power-up
     * inrush landed on top of the Wi-Fi driver's start and calibration burst;
     * on the M5Paper that combination browned the ESP32 out on every cold
     * boot on battery and on a charger (bench 2026-10-25, reset_reason 9 two
     * seconds after "showing logo splash"), and a brownout reset on that
     * board drops its power latch. Painting first costs the ~1.5 s the
     * connect used to overlap with the splash, once per cold boot. Settings
     * mode skips it as before: the user is waiting on the editor. */
    bool splash_shown = false;
    if (!settings_mode) {
        splash_shown = maybe_show_splash(reset_reason, wifi_creds_present());
    }

    ESP_ERROR_CHECK(wifi_manager_init());
    rest_config_load();
#ifdef NATIVE_UI
    /* A build with the native UI runs one of two ways, as its server says
     * (config "native", kept in rest_config): drawing its own screen from here
     * on, or everything below, which is the frame firmware unchanged. A device
     * that has never been told draws frames, so setup, pairing and a server
     * that knows nothing of native screens all work as on any other build. */
    if (!maintenance_requested && !settings_mode && rest_config_get()->native_ui &&
        !native_run(woke_btn == BTN_LEFT ? -1 : woke_btn == BTN_RIGHT ? 1 : 0))
        /* Only back here when the panel did not come up (latched for
         * /status): the frame cycle below reports it and sleeps. */
        ESP_LOGW(TAG, "native UI could not start; running the frame cycle this wake");
#endif
    if (splash_shown) forget_etags_after_splash();

    if (maintenance_requested) {
        /* The entry/exit gesture belongs to the local session, not a server
         * button or cached-deck navigation action on the resumed wake cycle. */
        rest_set_button(NULL, 0);
        woke_by_button = false;
        woke_btn = BTN_NONE;
        ble_setup_result_t result = ble_setup_run(
            BLE_SETUP_MODE_MAINTENANCE, BLE_SETUP_TIMEOUT_S);
        if (apply_ble_result(result)) return;
        /* The maintenance screen replaced the last frame. Force the ordinary
         * cycle below to restore display content even when its ETag is unchanged. */
        rest_config_set_frame_etag("");
#ifdef NATIVE_UI
        /* A device that draws its own screen goes back to drawing it: a
         * restart, which finds no key held and nothing asked. */
        if (rest_config_get()->native_ui) {
            ESP_LOGI(TAG, "maintenance over; back to the native screen");
            esp_restart();
        }
#endif
    }

#if TESSERAE_BLE_PHOTO_ENABLED
    /* Exiting Maintenance without selecting Automatic retains manual mode. */
    if (run_manual_photo_mode(false)) return;
#endif

#if defined(BOARD_BTN_REFRESH_PIN)
    /* Clear Wi-Fi is an authenticated Companion action, so a display that
     * still has its server registration should return to the app first. This
     * is distinct from a new/factory-reset display, whose missing registration
     * keeps the established AP-first onboarding path below. */
    if (registered_wifi_recovery_needed() && !maintenance_requested) {
        ESP_LOGI(TAG, "registered display has no Wi-Fi; opening BLE recovery first");
        ble_setup_result_t result = ble_setup_run(
            BLE_SETUP_MODE_MAINTENANCE, BLE_SETUP_TIMEOUT_S);
        if (apply_ble_result(result)) return;
        ESP_LOGW(TAG, "BLE recovery ended without configuration; falling back to captive portal");
    }
#endif

    /* Recovered from the battery goodbye this wake: the goodbye is still on
     * the panel, so drop the cached ETag -- the server must send a full frame
     * (a 304 would leave the goodbye up). */
    if (s_battery_recovered) rest_config_set_frame_etag("");

    /* Deck cache boot: probe the SD card, advertise the capability, restore
     * nav state. Everything degrades to a no-op without a card. */
    deck_boot();
    collection_boot();

    /* An Album-only timer wake can paint a due cached photo and return to
     * sleep without starting WiFi. Manual/button/touch wakes always continue
     * through the normal server cycle. */
    if (!rest_config_get()->always_on && collection_try_local_cycle()) {
        ESP_LOGI(TAG, "offline Album wake complete; back to sleep radio-off");
        sleep_forever_or_until_timer();
        return;   /* not reached */
    }

    /* Overlay boot: restore the SD-cached overlay spec for the displayed
     * frame so a wake tap can echo before any network round trip. */
    overlay_boot();
    proto2_boot();     /* manifest for the frame on glass, from SD */
    touch3_boot();     /* v3 spec + atlases for the layout on glass, from SD */

    /* Local deck nav: a button wake whose press matches a cached link on the
     * current page paints from SD (1-2 s) and never brings the radio up. Any
     * miss keeps today's exact network behaviour -- the press's report is
     * still pending from above. */
    if (woke_by_button) {
        bool nav_fallthrough = false;
        bool nav_maintenance = false;
        if (deck_try_button(button_name(woke_btn), &s_button_event_seq,
                            &nav_fallthrough, &nav_maintenance)) {
            if (nav_maintenance) {
                enter_ble_maintenance_from_awake_window();
                return;   /* not reached */
            }
            if (!nav_fallthrough) {
                ESP_LOGI(TAG, "served locally from deck cache; back to sleep");
                sleep_forever_or_until_timer();
                return;   /* not reached */
            }
            /* A press during the local window had no cached link: its report
             * is armed; run the normal network cycle for it. */
        }
    }

    /* Stay awake after the paint for further interaction? Set at the radio-down
     * decision: a touch wake with touch_linger_s, or a button wake with
     * button_wake_s (issue #123). Always false for timer/scheduled wakes. */
    bool will_linger = false; (void)will_linger;
    /* Which window that is. A button wake keeps one window, the button's, and
     * takes taps in it as well as presses (#138): it used to run the touch
     * linger first, with the controller never started and Wi-Fi off at its
     * end, then the button window. */
    bool touch_linger  = false; (void)touch_linger;
    bool button_window = false; (void)button_window;

#if BOARD_HAS_TOUCH
    /* Touch wake (GT911, EXT0). Capture the stroke ASAP -- before the multi-second
     * WiFi connect -- while the finger may still be down, then dispatch it on the
     * frame GET exactly like a button wake (server classifies + repaints). A wake
     * is button XOR touch (different wake causes). Off unless the server enabled
     * touch_enabled; the wake source was armed on last sleep from that config. */
    /* Touch shares the button ext1 ANY_LOW mask (TP_INT is active-low); a touch
     * wake is an ext1 wake whose status latch shows the TP_INT bit and no button
     * bit (so buttons_which_woke() above returned BTN_NONE for it). */
    bool woke_by_touch = rest_config_get()->touch_enabled &&
                         (touch_woke_by_gesture() ||   /* ext0, after a gesture-mode sleep */
                          (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_EXT1 &&
                           (esp_sleep_get_ext1_wakeup_status() & TOUCH_INT_WAKE_MASK)));
    /* Kept in function scope so the WiFi-fail path can queue an unsent stroke. */
    touch_stroke_t touch_st = { .valid = false };
    uint64_t       touch_ev = 0;
    bool           touch3_tap = false;   /* touch v3 took this wake's tap */
    if (woke_by_touch) {
        if (touch_init() == ESP_OK) {
            /* The RTC wake stub may have grabbed the point ~1 ms after wake. Take
             * it now (unconditionally, so it can never replay on a later wake) and
             * fall back to it only if the live read races an already-lifted finger. */
            int  stub_rx = 0, stub_ry = 0;
            bool have_stub = touch_wakestub_take(&stub_rx, &stub_ry);
            uint8_t gesture_id = touch_wakestub_gesture();
            if (gesture_id) {
                /* Gesture-mode wake (touch_wake "gesture"): the controller
                 * reported which gesture (0xcc double tap, 0xaa/0xbb/0xab/0xba
                 * swipes) rather than a point. The finger is normally gone by
                 * now, so this wake usually paints and lingers for the taps
                 * that follow. */
                ESP_LOGI(TAG, "gesture wake: GT911 gesture id 0x%02x", gesture_id);
            }
#ifdef BOARD_TOUCH_WAKE_STUB
            ESP_LOGI(TAG, "wake stub: runs=%u stage=%u status=0x%02x captured=%d",
                     (unsigned)g_touch_wake_capture.runs,
                     (unsigned)g_touch_wake_capture.stage,
                     (unsigned)g_touch_wake_capture.status, (int)have_stub);
#endif

            touch_capture_stroke_cb(&touch_st, TOUCH_FIRST_POINT_MS,
                                    TOUCH_CAP_MS, touch3_stroke_sample, NULL);
            if (!touch_st.valid && have_stub) {
                /* Quick tap: finger gone before the ~1 s boot let us read a live
                 * point, but the stub caught it. Dispatch it as a zero-length tap. */
                int fx = 0, fy = 0;
                touch_translate_raw(stub_rx, stub_ry, &fx, &fy);
                touch_st.x0 = touch_st.x1 = fx;
                touch_st.y0 = touch_st.y1 = fy;
                touch_st.ms = 0;
                touch_st.valid = true;
                ESP_LOGI(TAG, "touch recovered from wake stub: raw (%d,%d) -> frame (%d,%d)",
                         stub_rx, stub_ry, fx, fy);
            }
            if (touch_st.valid) {
                ESP_LOGI(TAG, "touch (%d,%d)->(%d,%d) %ums",
                         touch_st.x0, touch_st.y0, touch_st.x1, touch_st.y1,
                         (unsigned)touch_st.ms);
                /* Audible confirmation, before anything else happens
                 * (#258): this wake still has a dispatch, a render and an
                 * e-ink flash ahead of it, which is precisely the wait the
                 * beep exists to cover. */
                buzzer_feedback();
                /* Touch v3 first: with a spec held for the layout on glass the
                 * device drew the controls and owns hit-testing + feedback;
                 * the /interact report queues until the radio is up. Then
                 * protocol v2 (interaction manifest), then today's v1 chain --
                 * each falls through only when the newer one holds nothing for
                 * the frame on glass. */
                bool p2_poll = false;
                if (touch3_try_touch(touch_st.x0, touch_st.y0,
                                     touch_st.x1, touch_st.y1,
                                     touch_st.ms, &p2_poll)) {
                    /* wake continues: frame GET + status deliver the result */
                    touch3_tap = true;
                } else if (proto2_try_touch(touch_st.x0, touch_st.y0,
                                     touch_st.x1, touch_st.y1,
                                     touch_st.ms, &p2_poll)) {
                    /* wake continues: frame GET + status deliver the result */
                } else {
                /* Overlay echo FIRST (sub-second feedback): if the tap hits a
                 * server-declared target rect, invert + partial-refresh it
                 * immediately. Never delays or replaces the dispatch below. */
                overlay_try_echo(touch_st.x1, touch_st.y1);
                /* Local deck nav: a tap landing in a cached link zone on the
                 * current page paints from SD and never reaches the server
                 * (the release point decides the hit). Misses fall through to
                 * today's dispatch below. */
                if (deck_try_touch(touch_st.x1, touch_st.y1)) {
                    ESP_LOGI(TAG, "touch served locally from deck cache; back to sleep");
                    sleep_forever_or_until_timer();
                    return;   /* not reached */
                }
                touch_ev = ++s_button_event_seq;   /* shares the wake-event counter */
                rest_set_touch(touch_st.x0, touch_st.y0, touch_st.x1, touch_st.y1,
                               touch_st.ms, rest_config_get()->last_frame_etag, touch_ev);
                }
            } else {
                /* Quick-tap race: the finger lifted before the ~1 s deep-sleep
                 * boot let us read a point. Do NOT force a repaint -- fall through
                 * to a normal poll (keeps If-None-Match, so an unchanged frame
                 * 304s and the slow panel is not needlessly redrawn). A press is
                 * only dispatched when we actually capture a coordinate; hold
                 * briefly, or use touch_linger for responsive follow-up taps. */
                ESP_LOGI(TAG, "touch wake, no point readable in %d ms; normal poll",
                         TOUCH_FIRST_POINT_MS);
            }
        } else {
            ESP_LOGW(TAG, "touch wake but GT911 init failed; normal poll");
        }
    }
#endif

    bool have_creds = wifi_creds_present();   /* the splash already ran, above wifi_manager_init() */

    /* The captive portal collects WiFi plus ONE transport, so a device missing
     * either is not yet usable -- send it to provisioning.
     *
     * "One transport" is the important word: a relay panel deliberately has NO
     * home server URL (the portal clears it, so the panel never burns a wake
     * timing out on a server it cannot see). Gating purely on has_server()
     * therefore bounced every relay-only panel straight back to the portal on
     * each boot, and the relay cycle further down was unreachable -- pairing
     * could never complete no matter how many times the code was entered.
     * Mirrors the condition guarding that cycle. */
    const rest_config_t *bc = rest_config_get();
    bool relay_configured = bc->relay_url[0] &&
                            (relay_ready() || relay_pairing_pending());
    if (!have_creds || (!rest_config_has_server() && !relay_configured)) {
        if (have_creds) {
            ESP_LOGW(TAG, "wifi set but no Tesserae server URL and no relay "
                          "pairing; opening portal");
            run_provisioning_then_reboot("Add your Tesserae server URL, or pair "
                                         "this panel with the cloud relay");
        } else {
            run_provisioning_then_reboot(NULL);
        }
        return;
    }

    const bool onboarded = bc->device_token[0] != '\0' || relay_ready();
    const bool retry = onboarded && (s_wifi_fail_count || s_outage_portal_fp) &&
                       !woke_by_button && !s_outage_user_reopen &&
                       esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_TIMER;
    int64_t join_start = esp_timer_get_time();
    esp_err_t err = retry ? wifi_sta_retry_stored() : wifi_sta_connect_stored();
    if (retry || err != ESP_OK)
        ESP_LOGI(TAG, "Wi-Fi %s: %s in %lld ms (misses=%lu outage retries=%lu)",
                 retry ? "timed retry" : "join", esp_err_to_name(err),
                 (long long)((esp_timer_get_time() - join_start) / 1000),
                 (unsigned long)s_wifi_fail_count, (unsigned long)s_outage_retries);
    if (err != ESP_OK) {
#if BOARD_HAS_TOUCH
        /* Couldn't send this wake's touch -- queue it (RTC) to replay once WiFi
         * is back. The displayed frame rarely changes on e-paper between wakes,
         * so the digest is usually still valid then. */
        if (touch_st.valid)
            touch_queue_push(&touch_st, touch_ev, rest_config_get()->last_frame_etag);
#endif
        /* A device that has already onboarded (holds a home-server token, or
         * is relay-paired) almost always fails here because of a transient
         * outage -- a router reboot or being briefly out of range -- not bad
         * credentials. Don't drop a working device into AP mode on the first
         * miss (that strands it off-network and burns the battery on an
         * always-on radio). Retry over a few short-sleep wakes; only after
         * WIFI_FAIL_AP_THRESHOLD consecutive misses open the portal. If that
         * portal then expires unused, the outage state below takes over:
         * timed retries with no portal until the network returns or someone
         * asks for setup (dmellok/tesserae#270). The count clears ONLY on a
         * successful connect, never here. A never-onboarded device goes
         * straight to the portal, since there the creds themselves are the
         * likely problem. */
        if (s_outage_portal_fp && s_outage_portal_fp != wifi_creds_fingerprint()) {
            ESP_LOGI(TAG, "Wi-Fi credentials changed since the portal expired; "
                          "leaving outage retry mode");
            outage_clear();
        }
        if (s_outage_portal_fp && woke_by_button) {
            ESP_LOGI(TAG, "button press during a Wi-Fi outage: opening setup");
            s_outage_user_reopen = true;
            outage_clear();
        }
        if (onboarded && s_outage_portal_fp && !s_outage_user_reopen) {
            s_outage_retries++;
            int retry_s = s_outage_retries >= WIFI_OUTAGE_BACKOFF_AFTER
                              ? WIFI_OUTAGE_RETRY_SLOW_S : WIFI_OUTAGE_RETRY_SLEEP_S;
            ESP_LOGW(TAG, "STA connect failed (%s); setup portal already offered this "
                     "outage, retry %lu in %d min (radio off)", esp_err_to_name(err),
                     (unsigned long)s_outage_retries, retry_s / 60);
            wifi_sta_stop();
            s_sleep_override_s = retry_s;
            sleep_forever_or_until_timer();
            return;
        }
        if (onboarded && !s_outage_user_reopen &&
            ++s_wifi_fail_count < WIFI_FAIL_AP_THRESHOLD) {
            ESP_LOGW(TAG, "STA connect failed (%s); onboarded, retry %lu/%d in %ds "
                     "(not opening AP)", esp_err_to_name(err),
                     (unsigned long)s_wifi_fail_count, WIFI_FAIL_AP_THRESHOLD,
                     WIFI_RETRY_SLEEP_S);
            wifi_sta_stop();
            led_blink(80, 250);              /* fast blink: no network */
            vTaskDelay(pdMS_TO_TICKS(1500));
            s_sleep_override_s = WIFI_RETRY_SLEEP_S;
            sleep_forever_or_until_timer();
            return;
        }
        ESP_LOGE(TAG, "STA connect failed (%s)%s; opening portal",
                 esp_err_to_name(err),
                 s_outage_user_reopen ? " (setup requested during an outage)"
                 : onboarded ? " after repeated retries" : " (not onboarded)");
        run_provisioning_then_reboot("Wi-Fi didn't connect");
        return;
    }
    s_wifi_fail_count = 0;   /* connected -> clear the retry streak */
    outage_clear();          /* and end any outage retry mode (#270) */
#if TESSERAE_OTA_CAPABILITY_ENABLED
    /* Confirm a first-boot image only after the agreed local checks, including
     * WiFi association, pass. Tesserae server reachability is intentionally not
     * part of the rollback gate. Then resolve a persisted pending_confirm into
     * confirmed (we are the target version) or rolled_back (the bootloader
     * reverted the slot), so the next heartbeat reports the terminal state. */
    ota_boot_confirm_if_pending();
    ota_report_resolve_boot(FW_VERSION);
#endif

    /* Double-tap reset: serve the always-on settings editor on the LAN instead
     * of running the paint cycle. Stays up until a save (then reboot) or the
     * portal timeout (then sleep). */
    if (settings_mode) {
        ESP_LOGI(TAG, "settings mode: serving LAN editor + mDNS");
        if (settings_server_run_blocking() == ESP_OK) {
            ESP_LOGI(TAG, "settings saved; rebooting to apply");
            esp_restart();
        }
        ESP_LOGI(TAG, "settings editor timed out; back to sleep");
        wifi_sta_stop();
        sleep_forever_or_until_timer();
        return;
    }

    /* Certificate validation now includes the validity window
     * (CONFIG_MBEDTLS_HAVE_TIME_DATE), so the system clock has to be right
     * before the first handshake -- and the Date header that would fix the
     * clock only arrives on the far side of that handshake. A panel whose RTC
     * never ran reads 1970 and would fail every certificate as "not yet
     * valid", for ever. So: take the RTC if it is plausible, else one bounded
     * SNTP sync, else make no TLS request this wake and keep the frame that is
     * already on the glass. Never relax the certificate check to get past it. */
    /* Only a wake that will talk TLS needs it. A plain http:// server sets the
     * clock from its first response's Date header, as it always has; gating it
     * would strand a panel with no battery-backed RTC on a network without
     * internet (no SNTP) after its first power loss. */
    {
        const rest_config_t *gc = rest_config_get();
        if (time_ready_needed(gc->server_url, gc->relay_url) &&
            !time_ready_ensure(TIME_READY_TIMEOUT_MS, NULL)) {
            wifi_sta_stop();
            sleep_forever_or_until_timer();
            return;
        }
    }

    /* ---- one Tesserae cycle over the REST API ----
     * Bootstrap a token if needed, GET the frame (ETag/304 dedup), download +
     * decode, POST status (which drives the next sleep via next_poll_s), then
     * paint with the radio down. The wall clock is set from each response's
     * HTTP Date header, so no SNTP round-trip is needed. Mirrors the pico-bin
     * do_cycle_rest ordering. */
    const rest_config_t *c = rest_config_get();
    const uint16_t pw = EPD_WIDTH, ph = EPD_HEIGHT;   /* portrait-native 1200x1600 */
    char mac[18];
    rest_config_mac(mac, sizeof mac);

    bool cfg_dirty      = false;
    bool skip_paint     = false;
    bool just_onboarded = false;
    uint8_t *frame  = NULL;
    size_t   frame_len = 0;
#if defined(TESSERAE_STREAM_FRAMES) || TESSERAE_GRAY_STREAM
    bool streamed   = false;   /* frame already on the glass (painted by the fetch) */
#endif
    char new_etag[80] = {0};
    bool deck_sync_needed = false;   /* status asked for a deck cache resync */
    char deck_srv_ver[DECK_VERSION_CAP] = {0};
    bool collection_sync_needed = false;
    char collection_id[FC_ID_CAP] = {0};
    char collection_kind[FC_KIND_CAP] = {0};
    char collection_srv_ver[FC_VERSION_CAP] = {0};
#if BOARD_OVERLAY_PARTIAL
    /* Status-borne patch doc, held until AFTER the paint: on a wake that
     * downloads a frame, the overlay buffers only exist once
     * overlay_after_paint has run -- ingesting at status time would hit the
     * no-buffer fallback and force a useless full re-download (the render
     * bin under a stable digest stays the ORIGINAL state; the patch is the
     * only carrier of the post-action pixels). Static: 1.5 KB on the main
     * task stack overflowed it (bench 2026-07-25); one wake per boot, so
     * bss zero-init gives the same per-wake semantics. */
    static char pending_patches[1536];
#endif

    /* 0. Cloud relay (docs/relay/contract.md). A remote panel never reaches the
     * home instance: it pairs through a Worker, then polls a per-device mailbox
     * and decrypts frames locally. That makes this a COMPLETE alternative to
     * everything below -- no discover/register (the token is minted by home and
     * handed over at pairing), and no overlay / deck / touch-spec features,
     * which are all home-server surfaces the relay does not proxy. So it runs
     * its own small cycle and goes straight to sleep. */
    if (c->relay_url[0] && (relay_ready() || relay_pairing_pending())) {
        if (relay_pairing_pending()) {
            switch (relay_pair_step()) {
            case RELAY_PAIR_DONE:
                ESP_LOGI(TAG, "relay pairing complete");
                splash_show_message("Paired", "Waiting for the first frame");
                break;
            case RELAY_PAIR_WAITING:
                /* Home completes pairing on ITS poll cadence, so this normally
                 * takes a few wakes. Nothing to paint; retry next wake. */
                ESP_LOGI(TAG, "relay pairing pending; retrying next wake");
                wifi_sta_stop();
                sleep_forever_or_until_timer();
                return;
            case RELAY_PAIR_EXPIRED:
                /* Single-use code, already cleared from NVS. Reopen the portal
                 * so the operator can paste a fresh one rather than leaving the
                 * panel silently dark forever. */
                wifi_sta_stop();
                run_provisioning_then_reboot("Relay pairing code expired");
                return;   /* not reached */
            default:
                ESP_LOGW(TAG, "relay pairing step failed; retrying next wake");
                wifi_sta_stop();
                sleep_forever_or_until_timer();
                return;
            }
            c = rest_config_get();
        }

        if (relay_ready()) {
            /* A press is now DELIVERED (it rides the status body below) rather
             * than merely forcing a local repaint, so the cached ETag stays:
             * home renders the press and publishes a NEW frame, which the
             * window below picks up as a 200. Clearing it here would instead
             * re-download and repaint the CURRENT image -- ~30 s of e-paper
             * that would consume most of the button window before the real
             * answer arrived. Without buttons compiled in there is nothing to
             * deliver, so keep the old force-repaint behaviour. */
#ifdef BOARD_HAS_BUTTONS
            if (woke_by_button && rest_config_get()->button_wake_s <= 0)
                rest_config_set_relay_etag("");
#else
            if (woke_by_button) rest_config_set_relay_etag("");
#endif

            relay_poll_and_paint();

            /* Telemetry on the same wake, so the Devices UI shows battery /
             * signal / firmware / last-seen for a panel it can never reach. */
            char ip[16] = {0};
            wifi_manager_get_sta_ip(ip, sizeof ip);
            relay_post_status(current_rssi(), ip, pw, ph, FW_VERSION);

            /* Adopt any settings edited on the home instance. A local device
             * picks these up from its next /status poll; a relay panel has no
             * such channel, so without this it would keep its pairing-time
             * sleep interval and button window forever. Ordered after the
             * status post because that response advertises the config etag,
             * which lets an unchanged config cost no request at all. The new
             * sleep interval applies to THIS wake's sleep below. */
            switch (relay_sync_config()) {
            case RELAY_CFG_APPLIED:
                break;                  /* already logged with the values */
            case RELAY_CFG_NONE:
                ESP_LOGI(TAG, "relay has no config published yet (204)");
                break;
            case RELAY_CFG_ERROR:
                /* Non-fatal by contract: keep the last-known config and try
                 * again next wake. */
                ESP_LOGW(TAG, "relay config sync failed; keeping current config");
                break;
            default:
                break;                  /* unchanged: nothing worth a line */
            }

#ifdef BOARD_HAS_BUTTONS
            /* Post-button window over the relay. Delivery is store-and-forward:
             * home only learns of the press on its next relay poll (up to ~30 s
             * for the first, then ~3 s for about a minute), renders, and uploads
             * the frame. So the panel must STAY AWAKE and keep polling, or the
             * answer to a press would not land until the next timer wake.
             *
             * The press is NOT resent just because no frame arrived yet -- it is
             * already sitting in the latest-only status slot, and every status
             * post this wake repeats it verbatim (see relay.c). Only a genuinely
             * new press bumps the event id. */
            if (woke_by_button && rest_config_get()->button_wake_s > 0 &&
                !relay_pairing_revoked()) {
                int32_t win_s = rest_config_get()->button_wake_s;
                ESP_LOGI(TAG, "relay button window: up to %ld s awake, polling "
                              "for the rendered frame", (long)win_s);
                buttons_poll_init();
                int64_t hard_cap = esp_timer_get_time() +
                                   BUTTON_WINDOW_CAP_S * 1000000LL;
                int64_t deadline = esp_timer_get_time() +
                                   (int64_t)win_s * 1000000;
                int64_t next_poll = 0;
                while (esp_timer_get_time() < deadline &&
                       esp_timer_get_time() < hard_cap &&
                       !relay_pairing_revoked()) {
                    button_id_t b = buttons_poll_pressed();
                    if (b != BTN_NONE) {
                        if (buttons_is_maintenance_button(b)) {
                            if (buttons_maintenance_held_for_activation()) {
                                enter_ble_maintenance_from_awake_window();
                                return;   /* not reached */
                            }
                        }
                        /* A NEW press: fresh id, and repost at once so home
                         * sees it on its very next relay poll. */
                        uint64_t ev = ++s_button_event_seq;
                        ESP_LOGI(TAG, "window press '%s' (event %llu)",
                                 button_name(b), (unsigned long long)ev);
                        rest_set_button(button_name(b), ev);
                        char wip[16] = {0};
                        wifi_manager_get_sta_ip(wip, sizeof wip);
                        relay_post_status(current_rssi(), wip, pw, ph,
                                          FW_VERSION);
                        win_s = rest_config_get()->button_wake_s;
                        if (win_s <= 0) break;
                        deadline = esp_timer_get_time() +
                                   (int64_t)win_s * 1000000;
                        next_poll = 0;          /* check for the render now */
                    }
                    if (esp_timer_get_time() >= next_poll) {
                        if (relay_poll_and_paint()) cfg_dirty = true;
                        next_poll = esp_timer_get_time() +
                                    RELAY_BUTTON_POLL_MS * 1000LL;
                    }
                    vTaskDelay(pdMS_TO_TICKS(20));
                }
                ESP_LOGI(TAG, "relay button window closed");
            }
#endif
        }

        /* A revoked pairing is terminal, not transient (see relay.h). Drop it,
         * leave the last image on the glass, and reopen setup so a fresh code
         * re-pairs cleanly -- polling a dead mailbox forever would otherwise
         * look identical to "home has published nothing". */
        if (relay_pairing_revoked()) {
            relay_forget_revoked_pairing();
            rest_set_button(NULL, 0);
            wifi_sta_stop();
            run_provisioning_then_reboot("Relay pairing was revoked");
            return;   /* not reached */
        }

        rest_set_button(NULL, 0);   /* don't leak the press into a later wake */
        if (cfg_dirty) rest_config_save();
        wifi_sta_stop();
        sleep_forever_or_until_timer();
        return;   /* not reached */
    }

    /* 1. Bootstrap a device token (discover/claim, or register with a code). */
    if (c->device_token[0] == '\0') {
        char note[80] = {0};
        bootstrap_res_t br = rest_bootstrap(pw, ph, mac, &cfg_dirty, note, sizeof note);
        /* A token from a code register is saved now, not at the end of the
         * cycle: the code is spent on the server, so a reset or a dropped
         * first frame before then would leave a panel that can never pair. */
        if (br == BOOTSTRAP_OK && cfg_dirty) {
            rest_config_save();
            cfg_dirty = false;
        }
        if (br != BOOTSTRAP_OK) {
            /* No token yet; rest_config sleep_s holds the backoff. The common
             * "waiting for admin" retry is not persisted (avoid flash wear);
             * only persist if a code register/adopt changed something. */
            if (cfg_dirty) rest_config_save();
            wifi_sta_stop();
            if (br == BOOTSTRAP_UNREACHABLE) {
                /* Genuinely can't reach Tesserae (bad URL / server down / code
                 * rejected): keep the portal up with the reason so the user can
                 * fix it. Reboots on save; deep-sleeps if the portal times out. */
                run_provisioning_then_reboot(note[0] ? note : "Can't reach the server");
                return;   /* not reached */
            }
            /* PENDING: reachable, just waiting for admin approval. Paint the
             * status only when we first enter the pending state, so the slow
             * panel isn't redrawn on every retry wake / USB dev-loop restart
             * while it stays pending. */
            if (rest_config_get_ui_state() != UI_PENDING) {
                if (note[0]) splash_show_message("Almost done", note);
                rest_config_set_ui_state(UI_PENDING);
            }
            sleep_forever_or_until_timer();
            return;
        }
        just_onboarded = true;   /* got a token this cycle */
        c = rest_config_get();
    }

    /* A manual button wake forces a repaint even if the frame is unchanged:
     * drop the cached ETag so rest_get_frame() omits If-None-Match and the
     * server returns 200 (full frame) instead of 304. In-memory only -- not
     * persisted, so the next timer wake resumes normal 304 dedup. */
    if (woke_by_button) rest_config_set_frame_etag("");
#if BOARD_HAS_TOUCH
    /* Likewise a v3 tap on a panel whose rect-only partial needs a shadow of
     * the glass that deep sleep lost (SSD1677: Sticky, PaperMono). Its press
     * feedback was skipped for want of one, and the full frame puts it back
     * so taps in the linger window that follows animate again (#43). Drivers
     * that keep their own image (IT8951) answer true here and keep the 304. */
    if (touch3_tap && !epd_partial_is_rect_safe(EPD_RF_DU))
        rest_config_set_frame_etag("");
    /* A v2 wake tap reports before the radio is up, fails and queues. Send
     * it now, ahead of the frame GET, so the server has the action before it
     * answers with a frame; left to the linger loop it arrived after this
     * wake's paint (#71). One bounded attempt; a failure stays queued. */
    proto2_flush_reports();
#endif

    /* 2. Frame metadata, with If-None-Match for the ETag/304 dedup. */
    rest_frame_out_t fo;
    rest_status_t fs = rest_get_frame(&fo, 10000);
#if defined(TESSERAE_STREAM_FRAMES) && defined(TESSERAE_BOARD_PAPERLESSPAPER_OPENPAPER_L)
    for (int attempt = 1; fs == REST_NET_ERR &&
         attempt <= OPENPAPER_L_FRAME_RETRIES; attempt++) {
        ESP_LOGW(TAG, "frame request transient failure; retry %d/%d",
                 attempt, OPENPAPER_L_FRAME_RETRIES);
        vTaskDelay(pdMS_TO_TICKS(OPENPAPER_L_RETRY_DELAY_MS));
        memset(&fo, 0, sizeof fo);
        fs = rest_get_frame(&fo, 15000);
    }
#endif
    if (fs == REST_OK) {
        snprintf(new_etag, sizeof new_etag, "%s", fo.etag);
        /* The 200 body is the freshest button_wake_s (a 304/204 has no body:
         * the NVS-cached value from the last status/register stands). */
        if (fo.button_wake_s >= 0 &&
            fo.button_wake_s != rest_config_get()->button_wake_s) {
            rest_config_set_button_wake_s(fo.button_wake_s);
            cfg_dirty = true;
        }
        char fullurl[512];
        resolve_url(c->server_url, fo.url, fullurl, sizeof fullurl);
#ifdef TESSERAE_STREAM_FRAMES
#if defined(TESSERAE_BOARD_PAPERLESSPAPER_OPENPAPER_L)
        /* WiFi scans can leave the second controller unreliable until reboot on
         * this board. Cache the full frame, then reboot into an early paint-only
         * pass before any radio starts. */
        bool cached = false;
        for (int attempt = 0; !cached &&
             attempt <= OPENPAPER_L_FRAME_RETRIES; attempt++) {
            if (attempt > 0) {
                ESP_LOGW(TAG, "cached frame fetch retry %d/%d", attempt,
                         OPENPAPER_L_FRAME_RETRIES);
                vTaskDelay(pdMS_TO_TICKS(OPENPAPER_L_RETRY_DELAY_MS));
            }
            cached = openpaper_l_cache_frame_from_url(fullurl, new_etag);
        }
        if (cached) {
            openpaper_l_post_presleep_status(pw, ph);
            openpaper_l_radio_quiet_sleep();
        } else {
            ESP_LOGE(TAG, "cached frame fetch failed for %s", fullurl);
        }
#else
        /* No RAM for a frame on this board: the download is painted as it
         * arrives, radio up (see stream_fetch_and_paint). By the time this
         * returns true the frame is on the glass; the bookkeeping that the
         * buffered path does after its paint runs below on `streamed`. */
        if (stream_fetch_and_paint(fullurl)) {
            streamed = true;
        } else {
            ESP_LOGE(TAG, "streamed frame failed for %s", fullurl);
        }
#endif
#else
        fetched_image_t img;
#if TESSERAE_GRAY_STREAM
        /* A grey frame is painted by this call (radio up, as on the streamed
         * tier); a mono one comes back buffered and takes the path below. */
        gray_fetch_t gf = frame_fetch_gray_aware(fullurl, true, &img);
        if (gf == GRAY_FETCH_PAINTED) {
            streamed = true;   /* nothing to decode */
        } else if (gf == GRAY_FETCH_BUFFERED) {
#else
#ifdef TESSERAE_BOARD_PAPERLESSPAPER_OPENPAPER_7
        memory_diag("before fetch");
#endif
        if (image_fetch(fullurl, &img) == ESP_OK) {
#endif
            if (image_decode_to_frame(&img, fullurl, &frame, &frame_len) != ESP_OK) frame = NULL;
            free(img.data);
            /* Radio is up and the new frame's digest is known: fetch the
             * overlay spec + atlases for it (404 = dormant, no-op). */
            if (frame != NULL) {
                overlay_frame_downloaded(new_etag);
                proto2_frame_downloaded(new_etag, fo.manifest_digest,
                                        fo.manifest_url);
                touch3_frame_downloaded(new_etag, fo.layout_digest);
#ifdef EPD_S6_WAVEFORM
                /* Experimental: stage an offered waveform table while the
                 * radio is still up (waveform_run.h). */
                waveform_run_frame_meta(fo.waveform, c->server_url);
#endif
            }
        } else {
            ESP_LOGE(TAG, "frame fetch failed for %s", fullurl);
        }
#endif
    } else if (fs == REST_NOT_MODIFIED) {
        ESP_LOGI(TAG, "frame unchanged (304); skipping paint");
        skip_paint = true;
        /* The touch spec normally rides a frame download, so a page whose image
         * never changes would never be re-checked: turning controls on
         * server-side would go unnoticed forever. Re-ask while we hold none.
         * Gaining controls means the frame on glass was composed without them,
         * so drop the cached ETag to force a 200 + repaint on the next poll. */
#if BOARD_TOUCH3
        if (!touch3_active()) {
            touch3_poll_spec();
            if (touch3_take_repaint()) {
                ESP_LOGI(TAG, "touch spec gained controls; forcing a repaint");
                rest_config_set_frame_etag("");
                cfg_dirty = true;
                if (fetch_and_paint_current(rest_config_get()->server_url)) {
                    skip_paint = true;   /* that call already painted */
                }
            }
        }
#endif
    } else if (fs == REST_NO_CONTENT) {
        ESP_LOGI(TAG, "no frame rendered yet (204); skipping paint");
        skip_paint = true;
    } else if (fs == REST_UNAUTH || fs == REST_FORBIDDEN) {
        ESP_LOGW(TAG, "frame auth failed (%d); wiping token to re-register", fs);
        rest_config_set_device_token("");
        cfg_dirty = true;
    } else {
        ESP_LOGW(TAG, "frame request failed (%d); keeping last image", fs);
    }

    /* 3. Status heartbeat (only while we still hold a token). next_poll_s from
     * the response drives this cycle's deep sleep. */
    if (rest_config_get()->device_token[0] != '\0') {
        char ip[16] = {0};
        wifi_manager_get_sta_ip(ip, sizeof ip);
        int32_t  interval = rest_config_get()->sleep_s;
        time_t   now      = time(NULL);
        uint32_t sleep_until = (now > EPOCH_REASONABLE_MIN &&
                                now < EPOCH_REASONABLE_MAX && interval > 0)
                                   ? (uint32_t)(now + interval) : 0;
        rest_status_out_t so;
#ifdef TESSERAE_BOARD_PAPERLESSPAPER_OPENPAPER_7
        memory_diag("before status");
#endif
        rest_status_t ss = rest_post_status(current_rssi(), ip, pw, ph,
                                            interval, sleep_until, FW_VERSION, &so, 8000);
        if (ss == REST_OK) {
            /* The server asked for the log: send it now, over the link we
             * already have and before the radio goes down for the paint. It
             * carries the previous wake's tail, paint included. */
            if (so.logs_upload) log_capture_upload();
#ifdef EPD_S6_WAVEFORM
            waveform_run_status(so.wf_enabled, so.wf_want_set);
#endif
            /* A confirmed / rolled_back resolved at boot went out with this
             * heartbeat; its OTA log follows. */
            ota_log_flush_if_due();
#if defined(BOARD_LED_PIN) || defined(BOARD_LED_M5PM1)
            if (rest_config_update_status_led(so.status_led_enabled)) cfg_dirty = true;
#endif
            if (so.sleep_interval_s > 0 && so.sleep_interval_s != rest_config_get()->sleep_s) {
                rest_config_set_sleep_s(so.sleep_interval_s);
                cfg_dirty = true;
            }
            if (so.next_poll_s > 0) rest_config_set_sleep_s(so.next_poll_s);  /* drives this sleep */
            /* wake_at is the same instant as next_poll_s, absolute. One-shot,
             * RAM only; the sleep path converts it to a delta at sleep entry
             * so the paint below doesn't push the wake late (wake_align.h). */
            wake_align_set_target(so.wake_at);
            if (so.button_wake_s >= 0 &&
                so.button_wake_s != rest_config_get()->button_wake_s) {
                rest_config_set_button_wake_s(so.button_wake_s);
                cfg_dirty = true;
                ESP_LOGI(TAG, "button wake window config: %lds",
                         (long)rest_config_get()->button_wake_s);
            }
#if BOARD_HAS_TOUCH
            /* Touch config arrives in the same "config" object as sleep_interval_s.
             * -1 means the field was absent; keep the current value then. */
#ifdef TESSERAE_BOARD_SEEED_STICKY
            if (rest_config_update_skip_sd(so.skip_sd_card)) cfg_dirty = true;
#endif
            if (so.touch_enabled >= 0 || so.touch_linger_s >= 0 || so.touch_wake_mode >= 0) {
                const rest_config_t *tc = rest_config_get();
                bool    en  = (so.touch_enabled  >= 0) ? (so.touch_enabled != 0) : tc->touch_enabled;
                int32_t lin = (so.touch_linger_s >= 0) ? so.touch_linger_s       : tc->touch_linger_s;
                uint8_t mode = so.touch_wake_mode >= 0 ? (uint8_t)so.touch_wake_mode : tc->touch_wake_mode;
                if (en != tc->touch_enabled || lin != tc->touch_linger_s || mode != tc->touch_wake_mode) {
                    rest_config_set_touch(en, lin, mode);
                    cfg_dirty = true;
                    ESP_LOGI(TAG, "touch config: enabled=%d linger=%lds wake=%s",
                             en, (long)lin, mode == TOUCH_WAKE_BUTTON ? "button" :
                             mode == TOUCH_WAKE_GESTURE ? "gesture" : "tap");
                }
            }
#endif
#ifdef BOARD_BUZZER_PIN
            /* Buzzer config, same channel and the same absent-means-keep rule
             * as the touch fields above (#258). */
            if (so.beep_enabled >= 0 || so.beep_volume >= 0 || so.beep_pattern[0]) {
                const rest_config_t *bc = rest_config_get();
                bool    en  = (so.beep_enabled >= 0) ? (so.beep_enabled != 0) : bc->beep_enabled;
                int32_t vol = (so.beep_volume  >= 0) ? so.beep_volume        : bc->beep_volume;
                const char *pat = so.beep_pattern[0] ? so.beep_pattern : bc->beep_pattern;
                if (en != bc->beep_enabled || vol != bc->beep_volume ||
                    strcmp(pat, bc->beep_pattern) != 0) {
                    rest_config_set_beep(en, pat, vol);
                    cfg_dirty = true;
                    ESP_LOGI(TAG, "beep config: enabled=%d tone=%s volume=%ld",
                             en, rest_config_get()->beep_pattern,
                             (long)rest_config_get()->beep_volume);
                }
            }
#endif
#ifdef BOARD_FRONTLIGHT_M5PM1
            /* Frontlight percent, same channel and absent-means-keep rule. The
             * PMIC runs the PWM itself, so applying it once here is enough:
             * it stays lit through our deep sleep until set back to 0. */
            if (so.frontlight_pct >= 0 &&
                so.frontlight_pct != rest_config_get()->frontlight_pct) {
                rest_config_set_frontlight(so.frontlight_pct);
                cfg_dirty = true;
                m5pm1_frontlight_set(rest_config_get()->frontlight_pct);
                ESP_LOGI(TAG, "frontlight config: %ld%%",
                         (long)rest_config_get()->frontlight_pct);
            }
#endif
#if BOARD_OVERLAY_PARTIAL
            /* overlay_values may ride the status response; patches too, but
             * those are deferred until after the paint (see pending_patches). */
            if (so.overlay_values[0]) {
                overlay_ingest_values(so.overlay_values, strlen(so.overlay_values));
                proto2_ingest_values(so.overlay_values, strlen(so.overlay_values));
                /* v3 reconcile also rides the polled envelope, so a battery
                 * device (no SSE) still corrects its drawn state on each wake. */
                touch3_ingest_values(so.overlay_values, strlen(so.overlay_values));
            }
            proto2_note_clock(so.server_time, so.local_hh, so.local_mm);
            if (so.sync_obj[0])
                proto2_note_sync(so.sync_obj, strlen(so.sync_obj));
            if (so.overlay_patches[0])
                snprintf(pending_patches, sizeof pending_patches, "%s",
                         so.overlay_patches);
            /* A touch wake hit-tests and feeds back before the radio is up, so
             * its /interact report queued. The radio is up now: drain it here
             * rather than relying on a linger window existing (battery mode has
             * none -- firmware-spec §11 wake -> report -> sleep). */
            touch3_flush_reports();
#endif
            /* Deck resync signal: decided here, executed at the tail of the
             * wake (after painting + reporting, radio still up). */
            if (so.deck_present) {
                snprintf(deck_srv_ver, sizeof deck_srv_ver, "%s", so.deck_version);
                deck_sync_needed = deck_sync_pending(true, deck_srv_ver);
            }
            if (so.collection_present) {
                snprintf(collection_id, sizeof collection_id, "%s",
                         so.collection_id);
                snprintf(collection_kind, sizeof collection_kind, "%s",
                         so.collection_kind);
                snprintf(collection_srv_ver, sizeof collection_srv_ver, "%s",
                         so.collection_version);
            }
            collection_sync_needed = collection_sync_pending(
                so.collection_present, collection_id, collection_kind,
                collection_srv_ver);
            collection_network_polled(effective_sleep_s());
#if TESSERAE_OTA_CAPABILITY_ENABLED
            if (so.ota_present) {
                if (so.ota_reason == OTA_VERIFY_OK) {
                    char attempt[8];
                    snprintf(attempt, sizeof attempt, "%02x%02x%02x",
                             so.ota_manifest.sha256[0], so.ota_manifest.sha256[1],
                             so.ota_manifest.sha256[2]);
                    ota_report_set(OTA_REPORT_DOWNLOADING, "",
                                   so.ota_manifest.fw_version, attempt);
                    /* Release this wake's frame before the download. An
                     * applied install reboots without painting it anyway, and
                     * on a PSRAM-less board (OpenPaper 7: 192000 bytes of a
                     * ~295 KB heap) holding it leaves no room for the TLS
                     * session the download needs. The ETag is only stored at
                     * paint time, so a failed install just refetches the frame
                     * on the next wake. */
                    free(frame);
                    frame = NULL;
                    ota_install_result_t install =
                        ota_install_apply(&so.ota_manifest);
                    if (install == OTA_INSTALL_APPLIED) {
                        /* Persist BEFORE the reboot: the next boot resolves
                         * pending_confirm into confirmed or rolled_back. */
                        ota_report_set(OTA_REPORT_PENDING_CONFIRM, "",
                                       so.ota_manifest.fw_version, attempt);
                        if (cfg_dirty) rest_config_save();
                        free(frame);
                        frame = NULL;
                        ESP_LOGI(TAG, "rebooting into verified OTA image");
                        /* The download, the checks and the slot switch, while
                         * the link is still up. If it doesn't go, the next
                         * boot's confirmed/rolled_back log carries the tail. */
                        ota_log_flush_if_due();
                        esp_restart();
                    }
                    ota_report_install_failure(&so.ota_manifest, install, attempt);
                    ESP_LOGW(TAG, "OTA install failed: %s",
                             ota_install_result_name(install));
                    ota_log_flush_if_due();
                } else {
                    /* Verify-time refusals are `rejected`; the verifier's
                     * reason names are the contract vocabulary. The manifest
                     * is only populated for post-parse refusals (kind
                     * mismatch / already current). */
                    ota_report_set(OTA_REPORT_REJECTED,
                                   ota_verify_reason_name(so.ota_reason),
                                   so.ota_manifest.fw_version, NULL);
                    ESP_LOGW(TAG, "OTA descriptor rejected: %s",
                             ota_verify_reason_name(so.ota_reason));
                }
            }
#endif
        } else {
            ESP_LOGW(TAG, "status post failed (%d)", ss);
            if (ss == REST_UNAUTH || ss == REST_FORBIDDEN) {
                rest_config_set_device_token(""); cfg_dirty = true;
            }
        }
    }

#if BOARD_HAS_TOUCH
    /* WiFi is up and we hold a token: replay any strokes queued from earlier
     * wakes whose connect had failed (dispatched, not painted). */
    if (rest_config_get()->device_token[0] != '\0' && touch_queue_count() > 0)
        touch_queue_flush();
#endif

    /* 4. Radio down before the slow (~30 s) refresh -- the biggest battery
     * saving in the render path (~80 mA otherwise). A touch wake with a linger
     * window, or a button wake with a button_wake_s window (issue #123), keeps
     * WiFi up instead so repeated interactions stay responsive: re-fetching a
     * page needs the radio, and a few seconds of it is cheaper than a full
     * reconnect per press. Timer/scheduled wakes never linger. */
#if BOARD_HAS_TOUCH
    touch_linger = woke_by_touch && rest_config_get()->touch_linger_s > 0;
#endif
    /* A v3 switch / bound-button tap: its confirmed state only arrives on a
     * later values poll (the /interact reply carries none), so linger for it
     * even when the configured window is 0. */
    bool v3_state_linger = touch3_take_linger();
    touch_linger = touch_linger || v3_state_linger;
#ifdef BOARD_HAS_BUTTONS
    button_window = woke_by_button && rest_config_get()->button_wake_s > 0;
    if (button_window) touch_linger = false;   /* one window: the button's */
#endif
    will_linger = touch_linger || button_window;
    /* A pending deck sync keeps the radio up through the paint so the sync
     * tail can run afterwards (contract: sync after painting + reporting). */
    if (!will_linger && !deck_sync_needed && !collection_sync_needed &&
        !proto2_sync_pending())
        wifi_sta_stop();

#if defined(TESSERAE_STREAM_FRAMES) || TESSERAE_GRAY_STREAM
    if (streamed) {
        /* Painted during the fetch; only the after-paint bookkeeping is left. */
        if (new_etag[0]) { rest_config_set_frame_etag(new_etag); cfg_dirty = true; }
        rest_config_set_ui_state(UI_CONNECTED);
        proto2_frame_painted(new_etag);
        touch3_after_paint(new_etag);
        deck_network_painted();
        const char *album_digest = fc_digest_valid(new_etag) ? new_etag : NULL;
        if (new_etag[0] && !album_digest)
            ESP_LOGW(TAG, "frame ETag is not an Album digest; resuming without slot inference");
        collection_network_painted(album_digest);
    } else
#endif
    if (frame != NULL && !panel_port_ready()) {
        /* The panel never came up (logged and latched for /status). Nothing
         * reached the glass, so the ETag is not stored and the next wake
         * fetches this frame again; this one still goes to sleep as usual. */
        led_set(false);
        free(frame);
    } else if (frame != NULL) {
#ifdef TESSERAE_BOARD_PAPERLESSPAPER_OPENPAPER_7
        memory_diag("before paint");
#endif
        ESP_LOGI(TAG, "painting downloaded frame (~30 s)...");
        led_set(false);
        epd_init();
        touch3_compose(frame);   /* draw v3 controls into their blank rects */
        bool paint_failed = false;
        {
            int64_t t0 = esp_timer_get_time();
            uint32_t ls0 = epd_light_sleep_count();
            uint32_t pf0 = diag_run_paint_failures();
            /* Experimental custom waveform, only for an opted-in device with
             * a usable offer; otherwise, and on any doubt, the stock one. */
            if (!waveform_run_paint(frame, frame_len))
                epd_display_frame(frame, frame_len);
            epd_sleep();
            paint_failed = diag_run_paint_failures() != pf0;
            if (!paint_failed) waveform_run_painted(new_etag);
            ESP_LOGI(TAG, "paint done in %lld ms (%lu light-sleep naps)%s",
                     (esp_timer_get_time() - t0) / 1000,
                     (unsigned long)(epd_light_sleep_count() - ls0),
                     paint_failed ? "; driver reported a failure" : "");
        }
        /* A paint the driver reported as failed leaves the old image on the
         * glass. Storing its ETag anyway made the next wake 304 and look
         * healthy while the panel stayed stale (server #327), so hold it back
         * once and let the next wake fetch and paint the frame again. Only
         * once per frame: a driver whose timeout fires on paints that do land
         * must not turn every wake into a repaint. */
        bool keep_etag = true;
        if (paint_failed && new_etag[0] &&
            strcmp(s_failed_paint_etag, new_etag) != 0) {
            snprintf(s_failed_paint_etag, sizeof s_failed_paint_etag, "%s", new_etag);
            ESP_LOGW(TAG, "paint failed; not storing ETag so the next wake repaints %s",
                     new_etag);
            keep_etag = false;
        }
        if (new_etag[0] && keep_etag) { rest_config_set_frame_etag(new_etag); cfg_dirty = true; }
        rest_config_set_ui_state(UI_CONNECTED);   /* a real frame is up now */
        overlay_after_paint(frame, new_etag);      /* keep base copy + SD patches */
        proto2_frame_painted(new_etag);   /* server-wins: full frame clears the ledger */
        touch3_after_paint(new_etag);
        free(frame);   /* AFTER after_paint: it memcpys the frame into its buffers */
#ifdef TESSERAE_BOARD_PAPERLESSPAPER_OPENPAPER_7
        memory_diag("frame freed");
#endif
        deck_network_painted();   /* SD-paint report no longer describes the display */
        /* Tesserae currently uses the 16-lower-hex frame content digest as its
         * ETag. Only infer an Album slot while that equivalence is explicit;
         * weak/quoted/future ETags still interrupt, but cannot corrupt shuffle
         * bookkeeping through a silent format coupling. */
        const char *album_digest = fc_digest_valid(new_etag) ? new_etag : NULL;
        if (new_etag[0] && !album_digest)
            ESP_LOGW(TAG, "frame ETag is not an Album digest; resuming without slot inference");
        collection_network_painted(album_digest);
    } else if (just_onboarded) {
        /* Onboarding completed but the server has no frame ready yet -- confirm
         * the successful connect once, on the transition, so setup has clear
         * closure (the frame lands on a later wake) without redrawing each loop. */
        if (rest_config_get_ui_state() != UI_CONNECTED) {
            ESP_LOGI(TAG, "onboarded, no frame yet; painting connected splash");
            splash_show_message("Connected!", "Waiting for your first frame");
            rest_config_set_ui_state(UI_CONNECTED);
        }
    } else if (skip_paint) {
        /* 304/204: nothing changed, leave the current image */
    } else if (rest_config_get()->last_frame_etag[0] != '\0') {
        ESP_LOGI(TAG, "no frame this cycle; keeping last image");
    } else {
        ESP_LOGI(TAG, "no frame yet; leaving panel as-is");
    }

#if BOARD_OVERLAY_PARTIAL
    /* Deferred status-borne patch doc: buffers are live now on a paint wake
     * (partial-refreshes the patched rects on top of the just-painted base).
     * On a 304 wake with only the sparse SD restore, the ingest falls back
     * to clearing the ETag; the next wake's full download converges. */
    if (pending_patches[0])
        overlay_ingest_patches(pending_patches, strlen(pending_patches));
#endif

    /* Deck cache sync tail (contract: AFTER painting and reporting): the
     * radio was kept up for this; fetch the manifest, diff, fetch missing
     * frames, delete orphans. Then finish the deferred radio-down. */
    if (deck_sync_needed) {
        deck_sync_tail(true, deck_srv_ver);
        if (!will_linger && !collection_sync_needed && !proto2_sync_pending())
            wifi_sta_stop();
    }
    if (collection_sync_needed) {
        collection_sync_tail(true, collection_id, collection_kind,
                             collection_srv_ver);
        if (!will_linger && !proto2_sync_pending()) wifi_sta_stop();
    }
    /* proto2 bundle resync (contract: after painting + reporting). */
    if (proto2_sync_pending()) {
        proto2_sync_tail();
        if (!will_linger) wifi_sta_stop();
    }

#if BOARD_HAS_TOUCH
    /* Touch linger: stay awake touch_linger_s after the interaction, polling the
     * GT911 INT and firing further touch GETs at full responsiveness (no deep
     * sleep + boot + reconnect between rapid touches). WiFi is still up here.
     * The window resets on each interaction; it ends when idle for the window.
     * A button wake does not come here: its window takes taps too (below). */
    if (touch_linger) {
        int linger_s = rest_config_get()->touch_linger_s;
#if BOARD_OVERLAY_PARTIAL
        /* Schema 2: the post-action patch lands a couple of seconds after
         * the tap's HA call round-trips; a short linger would sleep through
         * it and the digest never changes to wake us later. */
        if (linger_s < 10) linger_s = 10;
#endif
        /* Same floor for a v3 state-bound tap: some integrations report the
         * new state a few seconds after the service call returns. */
        if (v3_state_linger && linger_s < 10) linger_s = 10;
        ESP_LOGI(TAG, "touch linger: up to %d s awake for further touches", linger_s);
        int64_t deadline = esp_timer_get_time() + (int64_t)linger_s * 1000000;
        while (esp_timer_get_time() < deadline) {
            if (!touch_int_asserted()) {
                if (awake_touch_idle(&deadline)) cfg_dirty = true;
                vTaskDelay(pdMS_TO_TICKS(20));
                continue;
            }
            if (!awake_touch_take(&cfg_dirty, "linger")) {
                vTaskDelay(pdMS_TO_TICKS(20));
                continue;
            }
            deadline = esp_timer_get_time() + (int64_t)linger_s * 1000000;   /* reset */
        }
        rest_set_touch(0, 0, 0, 0, 0, NULL, 0);   /* clear pending touch */
        wifi_sta_stop();
    }
#endif

#ifdef BOARD_HAS_BUTTONS
    /* Post-button stay-awake window (issue #123): after a button wake's paint,
     * stay awake with WiFi up for button_wake_s, polling for further presses.
     * Each press re-fetches ?button=...&button_event_id=<n> with a fresh event
     * id, paints,
     * and RESETS the countdown, so continuous scrolling keeps it awake. The
     * window elapsing resumes the normal sleep_interval_s cadence. A hard cap
     * bounds total awake time client-side (a faulty bouncing button otherwise
     * could re-trigger indefinitely; a merely held/stuck one fires only one
     * edge in buttons_poll_pressed()).
     *
     * On a touch board the window takes taps as well (#138), handled as in the
     * touch linger, and a tap resets the countdown like a press. A button wake
     * never started the touch controller, so it starts here. */
    if (button_window) {
        int32_t win_s = rest_config_get()->button_wake_s;
        bool win_touch = false; (void)win_touch;
#if BOARD_HAS_TOUCH
        win_touch = rest_config_get()->touch_enabled && touch_init() == ESP_OK;
        /* A tap whose state arrives later wants 10 s to see it land (same
         * floors as the touch linger). */
#if BOARD_OVERLAY_PARTIAL
        const int32_t tap_floor_s = 10;
#else
        const int32_t tap_floor_s = 0;
#endif
        if (v3_state_linger && win_s < 10) win_s = 10;
#endif
        ESP_LOGI(TAG, "button wake window: up to %ld s awake for further presses%s",
                 (long)win_s, win_touch ? " and taps" : "");
        buttons_poll_init();
        int64_t hard_cap = esp_timer_get_time() + BUTTON_WINDOW_CAP_S * 1000000LL;
        int64_t deadline = esp_timer_get_time() + (int64_t)win_s * 1000000;
        while (esp_timer_get_time() < deadline && esp_timer_get_time() < hard_cap) {
#if BOARD_HAS_TOUCH
            if (win_touch && touch_int_asserted()) {
                /* The last press's report must not ride the tap's frame poll. */
                rest_set_button(NULL, 0);
                if (awake_touch_take(&cfg_dirty, "window")) {
                    win_s = rest_config_get()->button_wake_s;
                    if (win_s <= 0) break;
                    int32_t tap_s = win_s;
                    if (tap_s < tap_floor_s) tap_s = tap_floor_s;
                    if (touch3_take_linger() && tap_s < 10) tap_s = 10;
                    deadline = esp_timer_get_time() + (int64_t)tap_s * 1000000;
                } else {
                    vTaskDelay(pdMS_TO_TICKS(20));
                }
                continue;
            }
#endif
            button_id_t b = buttons_poll_pressed();
            if (b == BTN_NONE) {
#if BOARD_HAS_TOUCH
                if (win_touch && awake_touch_idle(&deadline)) cfg_dirty = true;
#endif
                vTaskDelay(pdMS_TO_TICKS(20));
                continue;
            }
            if (buttons_is_maintenance_button(b)) {
                if (buttons_maintenance_held_for_activation()) {
                    enter_ble_maintenance_from_awake_window();
                    return;   /* not reached */
                }
            }
            uint64_t ev = ++s_button_event_seq;
            ESP_LOGI(TAG, "window press '%s' (event %llu)", button_name(b),
                     (unsigned long long)ev);
#if BOARD_HAS_TOUCH
            /* Nor a tap's report this press's. */
            if (win_touch) rest_set_touch(0, 0, 0, 0, 0, NULL, 0);
#endif
            rest_set_button(button_name(b), ev);
            buzzer_feedback();
            /* Like the wake press: a manual press forces a repaint (200, not 304). */
            rest_config_set_frame_etag("");
            if (fetch_and_paint_current(rest_config_get()->server_url)) cfg_dirty = true;
            /* Adopt the freshest window value (the /frame 200 body may have just
             * changed it); 0 now means the admin turned the window off. */
            win_s = rest_config_get()->button_wake_s;
            if (win_s <= 0) break;
            deadline = esp_timer_get_time() + (int64_t)win_s * 1000000;
        }
        rest_set_button(NULL, 0);   /* clear so it doesn't leak into later requests */
#if BOARD_HAS_TOUCH
        if (win_touch) rest_set_touch(0, 0, 0, 0, 0, NULL, 0);
#endif
        wifi_sta_stop();
    }
#endif

    /* 5. Persist any config changes, then sleep (interval from rest_config). */
    if (cfg_dirty) {
        ESP_LOGI(TAG, "config %s", rest_config_save() == ESP_OK ? "saved" : "SAVE FAILED");
    }
    sleep_forever_or_until_timer();
}
