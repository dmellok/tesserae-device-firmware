/*
 * rest_config.h: NVS-backed configuration for the Tesserae REST transport.
 *
 * Replaces the MQTT config (mqtt_config.[ch]). Holds the server origin, the
 * device bearer token, an optional one-shot pairing code, the canonical device
 * id (adopted from the server, which matches devices by MAC), the cached frame
 * ETag (for If-None-Match dedup across wakes), and the deep-sleep interval.
 *
 * Modelled on tesserae-device-pico-bin's config_t: the whole config is loaded
 * into a RAM cache at boot; mutators update the cache; rest_config_save()
 * persists it. Stored under NVS namespace "rest"; WiFi creds stay in "wifi".
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "app_config.h"   /* BOARD_HAS_TOUCH gates the touch config below */
#include "deck.h"         /* DECK_ID_CAP / DECK_VERSION_CAP for nav state */
#include "frame_collection.h"

typedef struct {
    char    server_url[160];      /* e.g. http://tesserae.local:8765 (no trailing slash) */
    char    device_token[256];    /* bearer token, set after discover/register */
    char    pairing_code[16];     /* set pre-register, cleared on success */
    char    device_id[33];        /* canonical id (server-assigned, MAC-matched) */
    char    last_frame_etag[80];  /* cached across wakes for If-None-Match */
    int32_t sleep_s;              /* deep-sleep interval, seconds */
#if defined(BOARD_LED_PIN) || defined(BOARD_LED_M5PM1)
    bool    status_led_off;         /* default false, so older installs retain the indicator */
#endif
    int32_t button_wake_s;        /* server config: stay awake N s after a button
                                     press listening for more (0-60, 0 = off) */
#if BOARD_HAS_TOUCH
#ifdef TESSERAE_BOARD_SEEED_STICKY
    bool    skip_sd_card;
#endif
    bool    touch_enabled;        /* server config: enable awake touch (default false) */
    int32_t touch_linger_s;       /* server config: stay awake N s after a touch (0-60) */
    uint8_t touch_wake_mode;      /* TOUCH_WAKE_* below, independent of awake input */
#endif
#ifdef BOARD_FRONTLIGHT_M5PM1
    int32_t frontlight_pct;       /* server config: panel frontlight, 0-100 (0 = off) */
#endif
#ifdef BOARD_BUZZER_PIN
    /* Buzzer feedback (#258). The server sends the notes, not a tone name:
     * "freq:ms" steps, comma separated, 0 Hz meaning a rest. Sized for the
     * eight notes the contract allows. */
    bool    beep_enabled;         /* server config: sound the piezo on an input */
    char    beep_pattern[96];     /* server config: e.g. "1800:30,2600:40" */
    int32_t beep_volume;          /* server config: drive strength, 0-100 percent */
#endif
    /* Deck cache nav state (SD-card decks; deck.h). The RTC copy in main.c is
     * authoritative across deep sleeps; this NVS mirror survives RESET. */
    char    deck_id[DECK_ID_CAP];
    char    deck_page[DECK_ID_CAP];            /* current page id */
    char    deck_synced_ver[DECK_VERSION_CAP]; /* manifest version fully on card */
    char    deck_srv_ver[DECK_VERSION_CAP];    /* last server-announced version */
    bool    deck_sd_painted;      /* displayed frame came from the SD cache */
    /* Producer-neutral frame collection state. Versions move independently:
     * local playback is allowed only while synced_ver == srv_ver. */
    char    collection_id[FC_ID_CAP];
    char    collection_synced_ver[FC_VERSION_CAP];
    char    collection_srv_ver[FC_VERSION_CAP];
    char    tz[40];               /* IANA timezone (server config; proto2 status body) */
    bool    native_ui;            /* server config: the device draws its own screen
                                   * (native_run.h); false = fetched frames */
    bool    always_on;            /* server config: kiosk mode (no deep sleep on
                                   * this device; SSE push viable). Admin choice
                                   * -- the firmware adds only a low-battery
                                   * escape hatch. */
    int32_t awake_poll_s;         /* server config: poll cadence WHILE awake, in
                                   * seconds. Distinct from sleep_s, which stays
                                   * the deep-sleep cadence and is what we fall
                                   * back to the moment always_on goes false.
                                   * Server bounds it to 5..300; we re-clamp
                                   * (AWAKE_POLL_MIN_S..MAX) because trusting a
                                   * config blob unconditionally is one bad
                                   * write away from a tight poll loop. */
    /* ---- cloud relay (docs/relay/contract.md) ----
     * A relay panel never reaches the home instance: it polls a per-device
     * mailbox on a Worker and decrypts frames locally. These coexist with the
     * direct-REST fields above rather than replacing them -- a device is either
     * paired to a relay or talking to a home server, and relay_ready() decides.
     */
    char    relay_url[160];       /* base origin, e.g. https://relay.tesserae.ink */
    char    relay_code[24];       /* one-shot pairing code; cleared once paired */
    char    relay_install[64];    /* install_id (path segment for the mailbox) */
    char    relay_device[64];     /* relay-side device id (path segment) */
    char    relay_token[256];     /* device token, minted by home, via the relay */
    char    relay_etag[80];       /* If-None-Match across wakes (relay frames) */
    char    relay_config_etag[80];/* If-None-Match for the config mailbox. Kept
                                   * apart from relay_etag: frames and config
                                   * are independent documents with their own
                                   * etags, and sharing one would make each
                                   * refetch the other. */
    /* Secrets. relay_key is the derived AES-256-GCM frame key and is the only
     * long-lived one; relay_priv is the panel's X25519 private key, kept ONLY
     * while pairing spans wakes and wiped once the key exists. */
    uint8_t relay_key[32];
    bool    relay_have_key;
    uint8_t relay_priv[32];
    bool    relay_have_priv;
} rest_config_t;

/* Load config from NVS into the RAM cache. Never fails; missing keys default
 * (sleep_s -> SLEEP_INTERVAL_S, others empty / compile-time defaults). */
void rest_config_load(void);

/* The in-RAM cache; never NULL (call rest_config_load() first). */
const rest_config_t *rest_config_get(void);

/* Persist the RAM cache to NVS. Call only when something changed (flash wear).
 * Radio may be up (NVS on ESP32 is safe with WiFi, unlike the pico's flash). */
esp_err_t rest_config_save(void);

/* Effective device id: the cached device_id if set (server-assigned), else a
 * stable default "<TESSERAE_DEVICE_MODEL>_<mac-suffix>" (e.g.
 * reTerminal_E1004_859878). Cached; never NULL. */
const char *rest_config_device_id(void);

/* The base MAC as "aa:bb:cc:dd:ee:ff" (lowercase). The server matches the
 * device by this, independent of device_id. */
void rest_config_mac(char *out, size_t cap);

/* True if a REST server URL is configured (i.e. the device is provisioned). */
bool rest_config_has_server(void);

/* Mutators: update the RAM cache. NULL leaves a field unchanged; "" clears it.
 * Call rest_config_save() to persist. */
void rest_config_set_server(const char *url);
void rest_config_set_pairing(const char *code);

/* ---- cloud relay mutators (see relay.h for the state machine) ---- */

/* Operator input: where to pair and with which code. Either may be NULL to
 * leave it alone; setting a code is what arms pairing on the next wake. */
void rest_config_set_relay(const char *url, const char *code);

/* Pairing in progress: remember the panel's X25519 private key so the poll can
 * span deep sleeps. */
void rest_config_set_relay_priv(const uint8_t priv[32]);

/* Pairing complete: adopt the mailbox identity + token and the derived frame
 * key, clear the one-shot code, and wipe the private key (the frame key is the
 * only secret worth keeping). */
void rest_config_set_relay_paired(const char *install_id, const char *device_id,
                                  const char *token, const uint8_t key[32]);

/* Cached ETag for the relay frame mailbox (separate from last_frame_etag so a
 * device that has talked to both never crosses the two streams). */
void rest_config_set_relay_etag(const char *etag);

/* Cached ETag for the relay CONFIG mailbox (docs/relay/contract.md, "Device
 * config"). Stored only after a config document has been decrypted, parsed and
 * applied, so a failure mid-way is retried next wake rather than skipped by a
 * 304 forever. */
void rest_config_set_relay_config_etag(const char *etag);

/* Forget everything relay-side (failed/expired pairing, or an operator reset). */
void rest_config_clear_relay(void);

/* True once the device can poll its mailbox: URL, ids, token and key present. */
bool rest_config_relay_ready(void);
void rest_config_set_device_id(const char *id);
void rest_config_set_device_token(const char *token);
void rest_config_set_frame_etag(const char *etag);
void rest_config_set_sleep_s(int32_t s);

/* Post-button stay-awake window (issue #123), delivered in the /frame 200 body
 * and the register/status "config" objects. Clamped to 0-60 s. Persist with
 * rest_config_save. */
#if defined(BOARD_LED_PIN) || defined(BOARD_LED_M5PM1)
bool rest_config_update_status_led(int enabled);
#endif
void rest_config_set_button_wake_s(int32_t s);

#if BOARD_HAS_TOUCH
/* Touch config, delivered in the status response's "config" object (like
 * sleep_interval_s). Linger is clamped to 0-60 s. Persist with rest_config_save. */
/* Keep the old NVS tap/gesture byte values on upgrade. */
enum { TOUCH_WAKE_TAP = 0, TOUCH_WAKE_GESTURE = 1, TOUCH_WAKE_BUTTON = 2 };
void rest_config_set_touch(bool enabled, int32_t linger_s, uint8_t wake_mode);
#ifdef TESSERAE_BOARD_SEEED_STICKY
bool rest_config_update_skip_sd(int skip);
#endif
#endif
#ifdef BOARD_BUZZER_PIN
/* Buzzer feedback (#258). An empty/NULL pattern leaves the stored one alone,
 * so a config block that omits it cannot blank the tone. */
void rest_config_set_beep(bool enabled, const char *pattern, int32_t volume);
#endif
#ifdef BOARD_FRONTLIGHT_M5PM1
/* Frontlight brightness from server config, clamped to 0-100. Cache mutator;
 * persist with rest_config_save(). Applying it to the PMIC is the caller's. */
void rest_config_set_frontlight(int32_t pct);
#endif

/* Deck nav state mutators (NULL leaves a field unchanged; "" clears). RAM
 * cache updates like every other mutator -- persist with rest_config_save(). */
void rest_config_set_deck_nav(const char *deck_id, const char *page_id);
void rest_config_set_deck_synced_ver(const char *version);
void rest_config_set_deck_srv_ver(const char *version);
void rest_config_set_deck_sd_painted(bool painted);

/* Collection sync state. Persist only at assignment/version boundaries; the
 * per-frame shuffle cursor lives in RTC RAM to avoid flash wear. */
void rest_config_set_collection_id(const char *id);
void rest_config_set_collection_synced_ver(const char *version);
void rest_config_set_collection_srv_ver(const char *version);

/* IANA timezone string from server config (proto2: echoed on every /status).
 * Cache mutator like the rest; persist with rest_config_save(). */
void rest_config_set_tz(const char *tz);

/* Kiosk (always-on) flag from server config. Persist with rest_config_save. */
void rest_config_set_always_on(bool on);
/* Server config "native": draw the screen on the device (a build with the
 * native UI) instead of fetching frames. Persisted; read at boot. */
void rest_config_set_native_ui(bool on);

/* Awake poll cadence from server config, in seconds. Clamped to
 * AWAKE_POLL_MIN_S..AWAKE_POLL_MAX_S; anything outside that is ignored and the
 * previous value kept, so a malformed config cannot spin the poll loop.
 * Persist with rest_config_save(). */
void rest_config_set_awake_poll_s(int32_t seconds);

/* Persisted onboarding-splash state (0 = none/fresh, board-defined otherwise),
 * used to repaint connect-status splashes only when the state changes. */
uint8_t rest_config_get_ui_state(void);
void    rest_config_set_ui_state(uint8_t v);
