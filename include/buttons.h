/*
 * buttons.h -- board-agnostic front-button support (header-only).
 *
 * A board header defines any subset of these RTC-capable GPIOs (active-low by
 * default; define BOARD_BUTTON_ACTIVE_HIGH for active-high keys):
 *
 *     #define BOARD_BTN_REFRESH_PIN  <gpio>   // middle / "green" -> refresh
 *     #define BOARD_BTN_LEFT_PIN     <gpio>   // -> rotate to previous
 *     #define BOARD_BTN_RIGHT_PIN    <gpio>   // -> rotate to next
 *
 * All defined pins are ORed into ONE ext1 deep-sleep wake mask. On the next
 * boot buttons_which_woke() reports which
 * one triggered, so the cycle can tell the server ("refresh"/"left"/"right"); the
 * server maps those to refresh / rotate_prev / rotate_next (mapping is
 * configurable server-side, so the labels are just conventions).
 *
 * Header-only and all-static-inline so it drops into main.c with no build-system
 * change, and compiles out to nothing on boards that define no buttons.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "app_config.h"   /* -> board.h : BOARD_BTN_*_PIN */

#if defined(BOARD_BTN_REFRESH_PIN) || defined(BOARD_BTN_LEFT_PIN) || defined(BOARD_BTN_RIGHT_PIN)
#define BOARD_HAS_BUTTONS 1
#endif

typedef enum {
    BTN_NONE = 0,
    BTN_REFRESH,
    BTN_LEFT,
    BTN_RIGHT,
#ifdef BOARD_X4_ADC_KEYS
    BTN_BACK, BTN_CONFIRM, BTN_UP, BTN_DOWN,
#endif
} button_id_t;

/* The names are conventions the server maps to actions, so a one-key board may
 * report whichever name has the default binding it wants (see xteink_x4.h). */
#ifndef BOARD_BTN_REFRESH_WIRE_NAME
#define BOARD_BTN_REFRESH_WIRE_NAME  "refresh"
#endif

/* Wire name the server expects, or NULL for BTN_NONE. */
static inline const char *button_name(button_id_t b)
{
    switch (b) {
        case BTN_REFRESH: return BOARD_BTN_REFRESH_WIRE_NAME;
        case BTN_LEFT:    return "left";
        case BTN_RIGHT:   return "right";
#ifdef BOARD_X4_ADC_KEYS
        case BTN_BACK:    return "back";
        case BTN_CONFIRM: return "refresh";
        case BTN_UP:      return "up";
        case BTN_DOWN:    return "down";
#endif
        default:          return NULL;
    }
}

#ifdef BOARD_HAS_BUTTONS

#ifdef BOARD_BUTTON_ACTIVE_HIGH
#  define BOARD_BUTTON_PRESSED_LEVEL 1
#else
#  define BOARD_BUTTON_PRESSED_LEVEL 0
#endif

#include "driver/gpio.h"
#include "esp_sleep.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "soc/soc_caps.h"

/* "Wake on any button low", three backends:
 *
 *  - S3 / S2 / C6: ext1 ANY_LOW over the whole button mask. All buttons wake.
 *  - C3 (RISC-V): no ext1, no RTC IO -- a plain GPIO-LOW mask (GPIO0-5),
 *    configured inside esp_deep_sleep_start(). All buttons wake.
 *  - classic ESP32: ext1 exists but its hardware has no ANY_LOW mode (only
 *    ALL_LOW / ANY_HIGH -- IDF 5.5 does not even declare ANY_LOW for this
 *    target), and the part has no deep-sleep GPIO wake at all. ext0 is the
 *    only usable path and it takes ONE pin, so only the refresh button wakes
 *    from deep sleep here; left/right work while awake. The mask argument is
 *    ignored -- BTN_WAKE_IS_EXT0 tells buttons_which_woke() to read the ext0
 *    wake cause instead of an ext1 / GPIO status word. */
#if SOC_PM_SUPPORT_EXT1_WAKEUP && !CONFIG_IDF_TARGET_ESP32
#  include "driver/rtc_io.h"
#  ifdef BOARD_BUTTON_ACTIVE_HIGH
#    define BTN_IDLE_HIGH(g)  do { rtc_gpio_pulldown_en(g); rtc_gpio_pullup_dis(g); } while (0)
#    define BTN_ENABLE_WAKE(m) esp_sleep_enable_ext1_wakeup((m), ESP_EXT1_WAKEUP_ANY_HIGH)
#  else
#    define BTN_IDLE_HIGH(g)  do { rtc_gpio_pullup_en(g); rtc_gpio_pulldown_dis(g); } while (0)
#    define BTN_ENABLE_WAKE(m) esp_sleep_enable_ext1_wakeup((m), ESP_EXT1_WAKEUP_ANY_LOW)
#  endif
#elif SOC_PM_SUPPORT_EXT1_WAKEUP  /* classic ESP32: ext0 on the refresh pin only */
#  define BTN_WAKE_IS_EXT0 1
   /* No rtc_gpio_pullup_en here: a classic-ESP32 button board wiring the keys
    * to GPIO34-39 (the M5Paper does) hits input-only pads with no internal
    * pulls -- the call just logs "GPIO number error". Those boards must have
    * external pull-ups, and ext0 only watches the level, so this is a no-op. */
#  define BTN_IDLE_HIGH(g)  ((void)(g))
#  ifdef BOARD_BTN_REFRESH_PIN
#    define BTN_ENABLE_WAKE(m) do { (void)(m); \
        esp_sleep_enable_ext0_wakeup((gpio_num_t)BOARD_BTN_REFRESH_PIN, 0); } while (0)
#  else
#    define BTN_ENABLE_WAKE(m) ((void)(m))   /* no refresh pin -> no button wake */
#  endif
#else
#  define BTN_IDLE_HIGH(g)  ((void)(g))
#  define BTN_ENABLE_WAKE(m) esp_deep_sleep_enable_gpio_wakeup((m), ESP_GPIO_WAKEUP_GPIO_LOW)
#endif

#ifdef BOARD_BTN_REFRESH_PIN
#  define BUTTONS__REFRESH_BIT (1ULL << BOARD_BTN_REFRESH_PIN)
#else
#  define BUTTONS__REFRESH_BIT 0ULL
#endif
#ifdef BOARD_BTN_LEFT_PIN
#  define BUTTONS__LEFT_BIT (1ULL << BOARD_BTN_LEFT_PIN)
#else
#  define BUTTONS__LEFT_BIT 0ULL
#endif
#ifdef BOARD_BTN_RIGHT_PIN
#  define BUTTONS__RIGHT_BIT (1ULL << BOARD_BTN_RIGHT_PIN)
#else
#  define BUTTONS__RIGHT_BIT 0ULL
#endif
#define BUTTON_WAKE_MASK (BUTTONS__REFRESH_BIT | BUTTONS__LEFT_BIT | BUTTONS__RIGHT_BIT)

/* Client-side hard cap on one post-button stay-awake window (issue #123), on
 * top of the server's 0-60 s bound on button_wake_s itself: repeated presses
 * keep resetting the countdown, so this bounds the total. */
#define BUTTON_WINDOW_CAP_S 300

/* How often the post-button window re-polls the RELAY frame mailbox.
 *
 * A relay press is store-and-forward: home notices it on its next relay poll
 * (up to ~30 s for the first press, then ~3 s for about a minute), renders,
 * and uploads. Matching home's fast cadence keeps the panel's latency dominated
 * by that pipeline rather than by our own polling gap, and each poll is a
 * conditional GET that 304s cheaply until the new frame actually exists.
 *
 * The REST path needs no equivalent: it re-fetches synchronously per press. */
#define RELAY_BUTTON_POLL_MS 3000

/* Arm every defined button as an ext1 wake source. Active-low buttons get RTC
 * pull-ups; active-high buttons get RTC pull-downs. Call on the sleep path. */
static inline void buttons_arm_ext1(void)
{
#ifdef BOARD_BTN_REFRESH_PIN
    BTN_IDLE_HIGH((gpio_num_t)BOARD_BTN_REFRESH_PIN);
#endif
#ifdef BOARD_BTN_LEFT_PIN
    BTN_IDLE_HIGH((gpio_num_t)BOARD_BTN_LEFT_PIN);
#endif
#ifdef BOARD_BTN_RIGHT_PIN
    BTN_IDLE_HIGH((gpio_num_t)BOARD_BTN_RIGHT_PIN);
#endif
    BTN_ENABLE_WAKE(BUTTON_WAKE_MASK);
}

/* As buttons_arm_ext1(), but also folds extra RTC-GPIO pins into the same ext1
 * mask (e.g. a touch INT). This is the reliable wake path on the reTerminal
 * hardware (ext0 did not fire on the touch INT). */
static inline void buttons_arm_ext1_with(uint64_t extra_low_mask)
{
#ifdef BOARD_BTN_REFRESH_PIN
    BTN_IDLE_HIGH((gpio_num_t)BOARD_BTN_REFRESH_PIN);
#endif
#ifdef BOARD_BTN_LEFT_PIN
    BTN_IDLE_HIGH((gpio_num_t)BOARD_BTN_LEFT_PIN);
#endif
#ifdef BOARD_BTN_RIGHT_PIN
    BTN_IDLE_HIGH((gpio_num_t)BOARD_BTN_RIGHT_PIN);
#endif
    for (int g = 0; g < 22; g++) {   /* RTC GPIOs 0..21 on the ESP32-S3 */
        if (extra_low_mask & (1ULL << g)) BTN_IDLE_HIGH((gpio_num_t)g);
    }
    BTN_ENABLE_WAKE(BUTTON_WAKE_MASK | extra_low_mask);
}

/* Configure every defined button as a plain digital input with a pull-up, for
 * live polling while awake (the post-button stay-awake window, issue #123). The
 * RTC config armed at the last sleep does not carry over to the digital GPIO
 * matrix, so this must run before buttons_poll_pressed(). */
static inline void buttons_poll_init(void)
{
    gpio_config_t io = {
        .pin_bit_mask = BUTTON_WAKE_MASK,
        .mode         = GPIO_MODE_INPUT,
        /* On the ext0 (classic ESP32) boards the keys are on input-only pads
         * with no internal pulls and their own external ones; asking for a
         * pull-up there just logs an error. Elsewhere keep the internal pull. */
#if defined(BTN_WAKE_IS_EXT0) || defined(BOARD_BUTTON_ACTIVE_HIGH)
        .pull_up_en   = GPIO_PULLUP_DISABLE,
#else
        .pull_up_en   = GPIO_PULLUP_ENABLE,
#endif
#ifdef BOARD_BUTTON_ACTIVE_HIGH
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
#else
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
#endif
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);
}

#ifdef BOARD_X4_ADC_KEYS
#include "x4_keys.h"
#endif

/* Edge-detecting poll: reports a button once, on its idle->pressed transition
 * (a NEW press), and not again until it is released -- so a held or stuck button
 * fires a single event. Call every ~20 ms; that cadence is also the debounce
 * (mechanical bounce settles well inside one period, and the seconds-long
 * fetch+paint after a hit swallows any release bounce). */
static inline button_id_t buttons_poll_pressed(void)
{
#ifdef BOARD_BTN_REFRESH_PIN
    {
        static bool down;
        bool p = gpio_get_level((gpio_num_t)BOARD_BTN_REFRESH_PIN) == BOARD_BUTTON_PRESSED_LEVEL;
        if (p && !down) { down = true; return BTN_REFRESH; }
        if (!p) down = false;
    }
#endif
#ifdef BOARD_BTN_LEFT_PIN
    {
        static bool down;
        bool p = gpio_get_level((gpio_num_t)BOARD_BTN_LEFT_PIN) == BOARD_BUTTON_PRESSED_LEVEL;
        if (p && !down) { down = true; return BTN_LEFT; }
        if (!p) down = false;
    }
#endif
#ifdef BOARD_BTN_RIGHT_PIN
    {
        static bool down;
        bool p = gpio_get_level((gpio_num_t)BOARD_BTN_RIGHT_PIN) == BOARD_BUTTON_PRESSED_LEVEL;
        if (p && !down) { down = true; return BTN_RIGHT; }
        if (!p) down = false;
    }
#endif
#ifdef BOARD_X4_ADC_KEYS
    return x4_keys_poll();
#else
    return BTN_NONE;
#endif
}

/* The currently supported BLE gesture is the Seeed-family Refresh button. */
static inline bool buttons_is_maintenance_button(button_id_t b)
{
#ifdef BOARD_BTN_REFRESH_PIN
    return b == BTN_REFRESH;
#else
    (void)b;
    return false;
#endif
}

static inline bool buttons_maintenance_is_pressed(void)
{
#ifdef BOARD_BTN_REFRESH_PIN
    return gpio_get_level((gpio_num_t)BOARD_BTN_REFRESH_PIN) == BOARD_BUTTON_PRESSED_LEVEL;
#else
    return false;
#endif
}

static inline bool buttons_maintenance_held_for_activation(void)
{
#ifdef BOARD_BTN_REFRESH_PIN
    int held_ms = 0;
    while (buttons_maintenance_is_pressed() &&
           held_ms < BLE_MAINTENANCE_HOLD_S * 1000) {
        vTaskDelay(pdMS_TO_TICKS(20));
        held_ms += 20;
    }
    return held_ms >= BLE_MAINTENANCE_HOLD_S * 1000;
#else
    return false;
#endif
}

/* Resolve a Refresh edge before dispatching it during an awake interaction
 * window. A short press returns only after release and remains an ordinary
 * refresh; a continuous hold reaches the same maintenance threshold used by
 * the deep-sleep wake path. Other buttons never call this helper and retain
 * their immediate edge-triggered behaviour. */
static inline bool buttons_refresh_held_for_maintenance(void)
{
    return buttons_maintenance_held_for_activation();
}

/* Which button (if any) woke us from deep sleep. Reads the ext1 status latch.
 * Returns BTN_NONE when ext1 fired but no button bit is set -- e.g. a touch INT
 * sharing the mask -- so the caller distinguishes touch from button itself. */
static inline button_id_t buttons_which_woke(void)
{
#if defined(BTN_WAKE_IS_EXT0)
    /* classic ESP32: ext0 wakes only on the refresh pin (see the backend
     * selection above), so the cause alone identifies the button. */
    return esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_EXT0 ? BTN_REFRESH : BTN_NONE;
#else
#  if SOC_PM_SUPPORT_EXT1_WAKEUP
    if (esp_sleep_get_wakeup_cause() != ESP_SLEEP_WAKEUP_EXT1) return BTN_NONE;
    uint64_t st = esp_sleep_get_ext1_wakeup_status();
#  else
    if (esp_sleep_get_wakeup_cause() != ESP_SLEEP_WAKEUP_GPIO) return BTN_NONE;
    uint64_t st = esp_sleep_get_gpio_wakeup_status();
#  endif
#ifdef BOARD_BUTTON_ACTIVE_HIGH
    st &= BUTTON_WAKE_MASK;
#endif
    if (st & BUTTONS__REFRESH_BIT) return BTN_REFRESH;
    if (st & BUTTONS__LEFT_BIT)    return BTN_LEFT;
    if (st & BUTTONS__RIGHT_BIT)   return BTN_RIGHT;
    return BTN_NONE;   /* ext1 fired but not a button (e.g. touch INT) */
#endif
}

#else  /* !BOARD_HAS_BUTTONS */

static inline void        buttons_arm_ext1(void) { }
static inline void        buttons_arm_ext1_with(uint64_t m) { (void)m; }
static inline button_id_t buttons_which_woke(void) { return BTN_NONE; }
static inline void        buttons_poll_init(void) { }
static inline button_id_t buttons_poll_pressed(void) { return BTN_NONE; }
static inline bool        buttons_refresh_held_for_maintenance(void) { return false; }
static inline bool        buttons_is_maintenance_button(button_id_t b) { (void)b; return false; }
static inline bool        buttons_maintenance_is_pressed(void) { return false; }
static inline bool        buttons_maintenance_held_for_activation(void) { return false; }

#endif /* BOARD_HAS_BUTTONS */
