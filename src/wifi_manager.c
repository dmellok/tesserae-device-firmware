#include "wifi_manager.h"
#include "memory_diag.h"
#include "panel/busy_sleep.h"
#include "app_config.h"

#include <stdio.h>
#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#if CONFIG_ESP_HOSTED_ENABLED || CONFIG_ESP_HOSTED_HOST
#include "esp_hosted.h"
#endif
#if CONFIG_ESP_HOSTED_ENABLED
#include "esp_private/esp_cache_private.h"
#include "esp_heap_caps.h"
#include "esp_hosted_os_abstraction.h"
#include "soc/soc_caps.h"
#endif
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"

#if CONFIG_BT_ENABLED
#include "esp_bt.h"
#endif

static const char *TAG = "wifi";

static EventGroupHandle_t s_events;
#define BIT_CONNECTED  BIT0
#define BIT_FAIL       BIT1
#define BIT_IP6_ROUT   BIT2   /* have a ROUTABLE (global/ULA) IPv6 address */

static int s_retries = 0;
static int s_max_retries = WIFI_CONNECT_RETRIES;   /* lowered for the fast attempt */
static esp_netif_t *s_sta_netif = NULL;
static bool s_inited = false;

/* Only auto-connect on STA_START during an intentional wifi_sta_connect_stored()
 * call. Provisioning brings the STA up just to scan (see provisioning.c
 * do_wifi_scan); auto-connecting there would put the STA in a "connecting"
 * state that blocks the scan. */
static bool s_autoconnect = false;

/* Provisioning may create WIFI_STA_DEF before handing the radio to BLE. Reuse
 * that netif instead of creating a second default STA, which ESP-IDF rejects
 * as a duplicate interface key. */
static esp_netif_t *ensure_sta_netif(void)
{
    if (s_sta_netif) return s_sta_netif;

    s_sta_netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (!s_sta_netif) s_sta_netif = esp_netif_create_default_wifi_sta();
    return s_sta_netif;
}

/* ESP-IDF station disconnect reasons worth naming in a field log. The numeric
 * code is the specification; the name is what makes a serial log answerable
 * without a lookup table. Keyed on the WIFI_REASON_* constants so an IDF update
 * that moves or drops one fails the build instead of mislabelling a log. */
static const char *disc_reason_str(uint8_t r)
{
    switch (r) {
    case WIFI_REASON_AUTH_EXPIRE:                 return "auth expired";
    case WIFI_REASON_AUTH_LEAVE:                  return "deauth";
    case WIFI_REASON_DISASSOC_DUE_TO_INACTIVITY:  return "assoc expired";
    case WIFI_REASON_ASSOC_LEAVE:                 return "assoc leave";
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:      return "4-way handshake timeout";
    case WIFI_REASON_802_1X_AUTH_FAILED:          return "802.1X auth failed";
    case WIFI_REASON_BEACON_TIMEOUT:              return "beacon timeout";
    case WIFI_REASON_NO_AP_FOUND:                 return "no AP found";
    case WIFI_REASON_AUTH_FAIL:                   return "auth failed (bad password?)";
    case WIFI_REASON_ASSOC_FAIL:                  return "assoc failed";
    case WIFI_REASON_HANDSHAKE_TIMEOUT:           return "handshake timeout";
    case WIFI_REASON_CONNECTION_FAIL:             return "connection failed";
    /* The three below are what a mismatch with our own connect config looks
     * like: connect_once() sets threshold.authmode, so an AP that only offers
     * something weaker is seen and then passed over. */
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
        return "no AP with compatible security";
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
        return "no AP within the auth-mode threshold";
    case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
        return "no AP within the RSSI threshold";
    default:                                      return "other";
    }
}

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (s_autoconnect) esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        /* The reason code is the difference between "the AP is not on the air"
         * (201), "it rejected our key" (202) and "it vanished mid-session"
         * (200). Without it the log cannot tell a missing SSID from a wrong
         * password, and a field report of "it won't connect" is not actionable. */
        const wifi_event_sta_disconnected_t *d =
            (const wifi_event_sta_disconnected_t *)data;
        if (!s_autoconnect) {
            /* not our connect attempt (e.g. a scan tore the STA down) */
            ESP_LOGD(TAG, "disconnected during teardown, reason=%d (%s)",
                     d->reason, disc_reason_str(d->reason));
        } else if (s_retries < s_max_retries) {
            s_retries++;
            ESP_LOGW(TAG, "disconnect reason=%d (%s); retry %d/%d",
                     d->reason, disc_reason_str(d->reason), s_retries, s_max_retries);
            esp_wifi_connect();
        } else {
            ESP_LOGW(TAG, "disconnect reason=%d (%s); out of retries",
                     d->reason, disc_reason_str(d->reason));
            xEventGroupSetBits(s_events, BIT_FAIL);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = (ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "got ip: " IPSTR, IP2STR(&e->ip_info.ip));
        s_retries = 0;
        /* IPv6 (issue #2): a link-local address is the precondition for SLAAC
         * (CONFIG_LWIP_IPV6_AUTOCONFIG) forming a routable v6 address from
         * router advertisements. Created here, NOT in STA_CONNECTED: this
         * handler was registered before the default netif's action handlers,
         * so at STA_CONNECTED the netif is not yet up and the call fails.
         * By got-IP the netif is guaranteed up. IPv4 behaviour is unchanged. */
        esp_err_t ip6err = esp_netif_create_ip6_linklocal(
            s_sta_netif ? s_sta_netif
                        : esp_netif_get_handle_from_ifkey("WIFI_STA_DEF"));
        if (ip6err != ESP_OK)
            ESP_LOGW(TAG, "ip6 linklocal: %s", esp_err_to_name(ip6err));
        xEventGroupSetBits(s_events, BIT_CONNECTED);
    } else if (base == IP_EVENT && id == IP_EVENT_GOT_IP6) {
        ip_event_got_ip6_t *e = (ip_event_got_ip6_t *)data;
        esp_ip6_addr_type_t type = esp_netif_ip6_get_addr_type(&e->ip6_info.ip);
        ESP_LOGI(TAG, "got ip6: " IPV6STR " (%s)", IPV62STR(e->ip6_info.ip),
                 type == ESP_IP6_ADDR_IS_GLOBAL       ? "global" :
                 type == ESP_IP6_ADDR_IS_UNIQUE_LOCAL ? "unique-local" :
                 type == ESP_IP6_ADDR_IS_LINK_LOCAL   ? "link-local" : "other");
        if (type == ESP_IP6_ADDR_IS_GLOBAL || type == ESP_IP6_ADDR_IS_UNIQUE_LOCAL)
            xEventGroupSetBits(s_events, BIT_IP6_ROUT);
    }
}

bool wifi_manager_wait_ip6_routable(uint32_t timeout_ms)
{
    if (s_events == NULL) return false;
    /* Do not clear on exit: once routable, later callers return immediately. */
    EventBits_t bits = xEventGroupWaitBits(s_events, BIT_IP6_ROUT, pdFALSE,
                                           pdFALSE, pdMS_TO_TICKS(timeout_ms));
    return (bits & BIT_IP6_ROUT) != 0;
}

#if CONFIG_ESP_HOSTED_ENABLED
/* The link to the Wi-Fi chip takes what the chip sends in one buffer, and
 * grows that buffer to the largest burst it has seen. ESP-Hosted asks for it
 * from the chip's own memory only, and stops the board (an assert) when no
 * block that long is left there: a page that reads several things at once (a
 * camera, a cover, the stream of values) sends bursts longer than the block
 * the chip's own memory has whole after a while. This chip's SD interface can
 * read into the external memory as well, so a buffer that does not fit in
 * the chip's own is given there, on a cache line. */
#ifndef WIFI_LINK_BUFFER_OUTSIDE_ONLY
#define WIFI_LINK_BUFFER_OUTSIDE_ONLY 0   /* 1 to try the external memory alone, on the bench */
#endif
static void *link_buffer(size_t size, size_t align)
{
    void *p = WIFI_LINK_BUFFER_OUTSIDE_ONLY
                  ? NULL
                  : heap_caps_aligned_alloc(align, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
#if SOC_SDMMC_PSRAM_DMA_CAPABLE && CONFIG_SPIRAM
    if (!p) {
        size_t line = 0;
        if (esp_cache_get_alignment(MALLOC_CAP_SPIRAM, &line) != ESP_OK || line < align) line = align;
        if (line < 64) line = 64;
        p = heap_caps_aligned_alloc(line, (size + line - 1) / line * line, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        static bool said;
        if (p && !said) {
            said = true;
            ESP_LOGW(TAG, "the Wi-Fi link's buffer of %u bytes is in the external memory: the chip's own had no block that long",
                     (unsigned)size);
        }
    }
#endif
    return p;
}
#endif

esp_err_t wifi_manager_init(void)
{
    if (s_inited) return ESP_OK;

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

#if CONFIG_ESP_HOSTED_ENABLED || CONFIG_ESP_HOSTED_HOST
    /* A chip with no radio of its own (the ESP32-P4): Wi-Fi is another chip,
     * reached through ESP-Hosted, and the link to it comes up first. */
#if CONFIG_ESP_HOSTED_ENABLED
    /* The allocator hook belongs to the ESP-Hosted 2.x API. A build on 3.x
     * (the original Guition panel) goes without it, so the long-burst stop
     * that link_buffer answers is not ruled out there. */
    g_hosted_osi_funcs._h_malloc_align = link_buffer;
#endif
    ESP_ERROR_CHECK(esp_hosted_init());
    err = esp_hosted_connect_to_slave();
    if (err != ESP_OK) ESP_LOGE(TAG, "the Wi-Fi chip did not answer: %s", esp_err_to_name(err));
#endif
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
#ifdef TESSERAE_BOARD_PAPERLESSPAPER_OPENPAPER_7
    /* Reserve room for the frame while keeping the receive window covered. */
    if (cfg.rx_ba_win <= 6) cfg.static_rx_buf_num = 6;
    ESP_LOGD(TAG, "wifi static_rx=%d ba_win=%d", cfg.static_rx_buf_num, cfg.rx_ba_win);
#endif
    memory_diag("before wifi init");
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    memory_diag("after wifi init");

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &on_event, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &on_event, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_GOT_IP6, &on_event, NULL, NULL));

    s_inited = true;
    return ESP_OK;
}

bool wifi_creds_present(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS_WIFI, NVS_READONLY, &h) == ESP_OK) {
        size_t len = 0;
        esp_err_t err = nvs_get_str(h, NVS_KEY_SSID, NULL, &len);
        nvs_close(h);
        if (err == ESP_OK && len > 1) return true;
    }
    /* Fallback: secrets.h compile-time default counts as "have creds" too,
     * so a dev board boots straight into STA without round-tripping the
     * captive portal. */
    return WIFI_DEFAULT_SSID[0] != '\0';
}

bool wifi_creds_get_ssid(char *out, size_t out_sz)
{
    if (!out || out_sz == 0) return false;
    out[0] = '\0';

    nvs_handle_t h;
    if (nvs_open(NVS_NS_WIFI, NVS_READONLY, &h) == ESP_OK) {
        size_t len = out_sz;
        esp_err_t err = nvs_get_str(h, NVS_KEY_SSID, out, &len);
        nvs_close(h);
        if (err == ESP_OK && out[0]) return true;
    }
    if (WIFI_DEFAULT_SSID[0] != '\0') {
        strncpy(out, WIFI_DEFAULT_SSID, out_sz - 1);
        out[out_sz - 1] = '\0';
        return true;
    }
    return false;
}

bool wifi_manager_get_sta_ip(char *out, size_t out_sz)
{
    if (!out || out_sz == 0) return false;
    out[0] = '\0';

    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (!netif) return false;
    esp_netif_ip_info_t ip;
    if (esp_netif_get_ip_info(netif, &ip) != ESP_OK || ip.ip.addr == 0) return false;
    snprintf(out, out_sz, IPSTR, IP2STR(&ip.ip));
    return true;
}

int wifi_manager_get_rssi(void)
{
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK) return 0;
    return ap.rssi;
}

esp_err_t wifi_creds_save(const char *ssid, const char *pass)
{
    if (!ssid || !*ssid) return ESP_ERR_INVALID_ARG;

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS_WIFI, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;

    err = nvs_set_str(h, NVS_KEY_SSID, ssid);
    if (err == ESP_OK) {
        if (pass) {
            err = nvs_set_str(h, NVS_KEY_PASS, pass);
        } else {
            /* pass == NULL: keep the stored password (the always-on portal
             * sends a blank field to mean "leave unchanged"). If none is
             * stored yet, write empty so the key always exists. */
            size_t l = 0;
            if (nvs_get_str(h, NVS_KEY_PASS, NULL, &l) == ESP_ERR_NVS_NOT_FOUND) {
                err = nvs_set_str(h, NVS_KEY_PASS, "");
            }
        }
    }
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

esp_err_t wifi_creds_clear(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS_WIFI, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    esp_err_t first = ESP_OK;
    const char *keys[] = {NVS_KEY_SSID, NVS_KEY_PASS, NVS_KEY_BSSID, NVS_KEY_CHAN};
    for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++) {
        err = nvs_erase_key(h, keys[i]);
        if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND && first == ESP_OK) first = err;
    }
    if (first == ESP_OK) first = nvs_commit(h);
    nvs_close(h);
    return first;
}

bool wifi_bt_coex_active(void)
{
#if CONFIG_BT_ENABLED
    return esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_ENABLED;
#else
    return false;
#endif
}

esp_err_t wifi_scan_networks(wifi_network_t *out, size_t cap, size_t *count)
{
    if (count) *count = 0;
    if (!out || cap == 0) return ESP_ERR_INVALID_ARG;
    if (!ensure_sta_netif()) return ESP_ERR_NO_MEM;

    s_autoconnect = false;
    esp_wifi_stop();
    epd_light_sleep_set_wifi(false);
    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err != ESP_OK) return err;
    err = esp_wifi_start();
    epd_light_sleep_set_wifi(true);
    if (err != ESP_OK) return err;

    /* This is the scan Companion drives over BLE, so the controller is up and
     * the driver insists on its own dwell (see wifi_bt_coex_active). Leaving
     * scan_time zeroed selects that default. */
    wifi_scan_config_t cfg = { .scan_type = WIFI_SCAN_TYPE_ACTIVE };
    if (!wifi_bt_coex_active()) {
        cfg.scan_time.active.min = 30;
        cfg.scan_time.active.max = 80;
    }
    err = ESP_ERR_WIFI_STATE;
    for (int attempt = 0; attempt < 15 && err == ESP_ERR_WIFI_STATE; attempt++) {
        err = esp_wifi_scan_start(&cfg, true);
        if (err == ESP_ERR_WIFI_STATE) vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (err != ESP_OK) {
        esp_wifi_stop();
        epd_light_sleep_set_wifi(false);
        return err;
    }

    uint16_t requested = (uint16_t)(cap > WIFI_SCAN_MAX_NETWORKS
                                    ? WIFI_SCAN_MAX_NETWORKS : cap);
    wifi_ap_record_t records[WIFI_SCAN_MAX_NETWORKS];
    uint16_t found = requested;
    err = esp_wifi_scan_get_ap_records(&found, records);
    size_t used = 0;
    if (err == ESP_OK) {
        for (uint16_t i = 0; i < found && used < cap; i++) {
            const char *ssid = (const char *)records[i].ssid;
            if (!ssid[0]) continue;
            bool duplicate = false;
            for (size_t j = 0; j < used; j++) {
                if (strcmp(out[j].ssid, ssid) == 0) { duplicate = true; break; }
            }
            if (duplicate) continue;
            strncpy(out[used].ssid, ssid, sizeof out[used].ssid - 1);
            out[used].ssid[sizeof out[used].ssid - 1] = '\0';
            out[used].rssi = records[i].rssi;
            out[used].secure = records[i].authmode != WIFI_AUTH_OPEN;
            used++;
        }
    }
    esp_wifi_stop();
    epd_light_sleep_set_wifi(false);
    if (count) *count = used;
    return err;
}

static esp_err_t load_creds(char *ssid, size_t ssid_sz, char *pass, size_t pass_sz)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS_WIFI, NVS_READONLY, &h) == ESP_OK) {
        size_t l = ssid_sz;
        esp_err_t err = nvs_get_str(h, NVS_KEY_SSID, ssid, &l);
        if (err == ESP_OK) {
            l = pass_sz;
            err = nvs_get_str(h, NVS_KEY_PASS, pass, &l);
            if (err == ESP_ERR_NVS_NOT_FOUND) { pass[0] = '\0'; err = ESP_OK; }
            nvs_close(h);
            return err;
        }
        nvs_close(h);
    }
    /* NVS unset -- try the compile-time default from secrets.h. */
    if (WIFI_DEFAULT_SSID[0] != '\0') {
        strncpy(ssid, WIFI_DEFAULT_SSID, ssid_sz - 1);
        ssid[ssid_sz - 1] = '\0';
        strncpy(pass, WIFI_DEFAULT_PASS, pass_sz - 1);
        pass[pass_sz - 1] = '\0';
        return ESP_OK;
    }
    return ESP_ERR_NVS_NOT_FOUND;
}

uint32_t wifi_creds_fingerprint(void)
{
    char ssid[33] = {0};
    char pass[65] = {0};
    if (load_creds(ssid, sizeof(ssid), pass, sizeof(pass)) != ESP_OK || !ssid[0])
        return 0;
    uint32_t h = 2166136261u;
    for (const char *c = ssid; *c; c++) h = (h ^ (uint8_t)*c) * 16777619u;
    h = (h ^ 0xFFu) * 16777619u;   /* separator: "ab"+"c" != "a"+"bc" */
    for (const char *c = pass; *c; c++) h = (h ^ (uint8_t)*c) * 16777619u;
    memset(pass, 0, sizeof(pass));
    return h ? h : 1u;
}

/* Fast-connect hint: the BSSID + channel of the AP we last associated with.
 * Reusing them lets esp_wifi skip the ~1-2 s all-channel scan on a wake. */
static void save_ap_hint(void)
{
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK) return;
    nvs_handle_t h;
    if (nvs_open(NVS_NS_WIFI, NVS_READWRITE, &h) != ESP_OK) return;
    /* Skip the write if unchanged, to spare flash wear across wakes. */
    uint8_t cur_bssid[6]; size_t l = sizeof cur_bssid; uint8_t cur_chan = 0;
    bool same = (nvs_get_blob(h, NVS_KEY_BSSID, cur_bssid, &l) == ESP_OK && l == 6 &&
                 memcmp(cur_bssid, ap.bssid, 6) == 0 &&
                 nvs_get_u8(h, NVS_KEY_CHAN, &cur_chan) == ESP_OK && cur_chan == ap.primary);
    if (!same) {
        nvs_set_blob(h, NVS_KEY_BSSID, ap.bssid, 6);
        nvs_set_u8(h, NVS_KEY_CHAN, ap.primary);
        nvs_commit(h);
    }
    nvs_close(h);
}

static bool load_ap_hint(uint8_t bssid[6], uint8_t *chan)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS_WIFI, NVS_READONLY, &h) != ESP_OK) return false;
    size_t l = 6;
    bool ok = (nvs_get_blob(h, NVS_KEY_BSSID, bssid, &l) == ESP_OK && l == 6 &&
               nvs_get_u8(h, NVS_KEY_CHAN, chan) == ESP_OK && *chan >= 1 && *chan <= 14);
    nvs_close(h);
    return ok;
}

static void clear_ap_hint(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS_WIFI, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_erase_key(h, NVS_KEY_BSSID);
    nvs_erase_key(h, NVS_KEY_CHAN);
    nvs_commit(h);
    nvs_close(h);
}

/* One STA connect attempt. If bssid != NULL, targets that BSSID/channel directly
 * (fast, no scan). max_retries bounds the disconnect-retry loop. */
static esp_err_t connect_once(const char *ssid, const char *pass,
                              const uint8_t *bssid, uint8_t chan, int max_retries,
                              wifi_cancel_fn cancelled)
{
    if (cancelled && cancelled()) return ESP_ERR_INVALID_STATE;
    if (s_events) vEventGroupDelete(s_events);
    s_events = xEventGroupCreate();
    if (!s_events) return ESP_ERR_NO_MEM;
    s_retries = 0;
    s_max_retries = max_retries;
    s_autoconnect = true;   /* enable STA_START -> connect for this attempt */

    if (!ensure_sta_netif()) return ESP_ERR_NO_MEM;

    wifi_config_t wc = {0};
    /* sta.ssid is 32 raw bytes with no terminator required: a full-length
     * name (ten Chinese characters and a digit, say) keeps its last byte. */
    memcpy(wc.sta.ssid, ssid, strnlen(ssid, sizeof(wc.sta.ssid)));
    strncpy((char *)wc.sta.password, pass, sizeof(wc.sta.password) - 1);
    wc.sta.threshold.authmode = pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    if (bssid) {
        memcpy(wc.sta.bssid, bssid, 6);
        wc.sta.bssid_set = true;
        wc.sta.channel   = chan;
    }

    /* The driver says it is stopping only while the board restarts:
     * esp_restart() stops Wi-Fi first, the disconnect that makes sends a task
     * that keeps the board online back here, and the abort below turned the
     * restart into a crash, with a core dump and a failure report sent as a
     * panic (seen on a Waveshare ESP32-S3-Touch-LCD-4, 10 Dec 2026). There is
     * nothing to connect then. Anything else still aborts, as before: a board
     * that cannot start its Wi-Fi comes right by starting again. */
#define WIFI_STEP(call) do { \
        esp_err_t step_ = (call); \
        if (step_ == ESP_ERR_WIFI_STOP_STATE) { \
            s_autoconnect = false; \
            ESP_LOGW(TAG, "Wi-Fi is stopping: not connecting"); \
            return step_; \
        } \
        ESP_ERROR_CHECK(step_); \
    } while (0)
    WIFI_STEP(esp_wifi_set_mode(WIFI_MODE_STA));
    WIFI_STEP(esp_wifi_set_config(WIFI_IF_STA, &wc));
    WIFI_STEP(esp_wifi_start());
#ifdef WIFI_TX_POWER_DBM
    /* ESP-IDF takes quarter dBm and chooses a supported radio step. */
    _Static_assert(WIFI_TX_POWER_DBM >= 2 && WIFI_TX_POWER_DBM <= 21,
                   "WIFI_TX_POWER_DBM must be between 2 and 21 dBm");
    esp_err_t power_err = esp_wifi_set_max_tx_power((int8_t)(4 * WIFI_TX_POWER_DBM));
    if (power_err != ESP_OK)
        ESP_LOGW(TAG, "could not set Wi-Fi transmit power: %s", esp_err_to_name(power_err));
#endif
#undef WIFI_STEP
    epd_light_sleep_set_wifi(true);

    ESP_LOGI(TAG, "connecting to '%s'%s", ssid, bssid ? " (fast)" : "");
    int64_t deadline = esp_timer_get_time() +
        (int64_t)WIFI_CONNECT_TIMEOUT_MS * (max_retries + 1) * 1000;
    while (esp_timer_get_time() < deadline) {
        if (cancelled && cancelled()) {
            wifi_sta_stop();
            return ESP_ERR_INVALID_STATE;
        }
        EventBits_t bits = xEventGroupWaitBits(
            s_events, BIT_CONNECTED | BIT_FAIL, pdTRUE, pdFALSE, pdMS_TO_TICKS(100));
        if (bits & BIT_CONNECTED) return ESP_OK;
        if (bits & BIT_FAIL) return ESP_FAIL;
    }
    return ESP_ERR_TIMEOUT;
}

esp_err_t wifi_sta_connect_credentials(const char *ssid, const char *pass)
{
    return wifi_sta_connect_credentials_cancellable(ssid, pass, NULL);
}

esp_err_t wifi_sta_connect_credentials_cancellable(const char *ssid, const char *pass,
                                                   wifi_cancel_fn cancelled)
{
    if (!ssid || !ssid[0] || !pass) return ESP_ERR_INVALID_ARG;
    wifi_sta_stop();
    return connect_once(ssid, pass, NULL, 0, 1, cancelled);
}

/* After the first missed wake the AP may be gone for hours. Scan all
 * channels without spending another timeout on a cached BSSID, and allow
 * one retry for a lost packet. Subsequent wakes still try indefinitely. */
esp_err_t wifi_sta_retry_stored(void)
{
    char ssid[33] = {0};
    char pass[65] = {0};
    esp_err_t err = load_creds(ssid, sizeof(ssid), pass, sizeof(pass));
    if (err != ESP_OK) return err;
    err = connect_once(ssid, pass, NULL, 0, 1, NULL);
    if (err == ESP_OK) save_ap_hint();
    return err;
}

esp_err_t wifi_sta_connect_stored(void)
{
    return wifi_sta_connect_stored_cancellable(NULL);
}

esp_err_t wifi_sta_connect_stored_cancellable(wifi_cancel_fn cancelled)
{
    char ssid[33] = {0};
    char pass[65] = {0};
    esp_err_t err = load_creds(ssid, sizeof(ssid), pass, sizeof(pass));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "no stored creds: %s", esp_err_to_name(err));
        return err;
    }

    /* Fast path: target the last AP's BSSID/channel to skip the scan. A stale
     * hint (AP moved channel / roamed) fails fast, then we clear it and fall back
     * to a normal full-scan connect. */
    uint8_t bssid[6], chan;
    if (load_ap_hint(bssid, &chan)) {
        err = connect_once(ssid, pass, bssid, chan, WIFI_FAST_CONNECT_RETRIES, cancelled);
        if (cancelled && cancelled()) { wifi_sta_stop(); return ESP_ERR_INVALID_STATE; }
        if (err == ESP_OK) { save_ap_hint(); return ESP_OK; }
        ESP_LOGW(TAG, "fast connect failed; clearing hint + full scan");
        clear_ap_hint();
        wifi_sta_stop();   /* tear down before the fallback attempt */
    }

    err = connect_once(ssid, pass, NULL, 0, WIFI_CONNECT_RETRIES, cancelled);
    if (cancelled && cancelled()) { wifi_sta_stop(); return ESP_ERR_INVALID_STATE; }
    if (err == ESP_OK) save_ap_hint();
    return err;
}

void wifi_sta_stop(void)
{
    s_autoconnect = false;   /* stop the disconnect handler from retrying */
    /* Give the deauthentication frame time to leave the radio before the driver
     * is stopped. esp_wifi_disconnect() queues it and esp_wifi_stop() follows
     * at once, so it may never be transmitted; an AP that did not hear it keeps
     * the client entry and the pairwise key until its own inactivity timeout,
     * and a re-association inside that window can be answered with silence
     * (reason 2, auth expired). The wait is a precaution: it has not been
     * confirmed that the frame is lost without it, or that this cures that
     * loop. Taken only when a station is associated, so the failed-connect and
     * already-stopped paths pay nothing. */
    wifi_ap_record_t ap;
    bool associated = (esp_wifi_sta_get_ap_info(&ap) == ESP_OK);
    esp_wifi_disconnect();
    if (associated) vTaskDelay(pdMS_TO_TICKS(40));
    esp_wifi_stop();
    epd_light_sleep_set_wifi(false);
}
