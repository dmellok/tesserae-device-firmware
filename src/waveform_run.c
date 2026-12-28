/* waveform_run.c: see waveform_run.h. */
#include "waveform_run.h"

#ifdef EPD_S6_WAVEFORM

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "mbedtls/sha256.h"

#include "epd_driver.h"
#include "image_fetcher.h"
#include "net_rest.h"
#include "panel/drivers/spectra6_spi_single.h"
#include "s6_lut.h"
#include "waveform.h"

static const char *TAG = "waveform";

/* State that must outlive deep sleep. RTC_NOINIT keeps it across sleep and a
 * software restart; after a power loss it is garbage, the magic does not
 * match, and the device starts over needing a stock refresh. That is the
 * rule: when the history is lost, the next refresh is a stock one. */
#define WF_RTC_MAGIC 0x57463031u   /* "WF01" */
typedef struct {
    uint32_t magic;
    uint8_t  count;                         /* custom refreshes since a stock one */
    uint8_t  dirty;                         /* a custom refresh was started and not finished */
    uint8_t  have_set;
    uint8_t  last;                          /* wf_decision_t of the last paint */
    int16_t  temp_x2;
    uint8_t  have_temp;
    char     set_digest[WF_DIGEST_HEX + 1];
    char     glass[WF_ETAG_CAP];
    uint8_t  set[S6_LUT_BYTES];             /* the panel's stock set, for upload */
} wf_rtc_t;
RTC_NOINIT_ATTR static wf_rtc_t s_rtc;

/* This wake only. */
static bool       s_enabled;
static wf_offer_t s_offer;
static uint8_t    s_table[S6_LUT_BYTES];
static bool       s_have_table;
static uint8_t   *s_hold_frame;             /* partial: the hold-coded frame */

static wf_rtc_t *rtc(void)
{
    if (s_rtc.magic != WF_RTC_MAGIC) {
        memset(&s_rtc, 0, sizeof s_rtc);
        s_rtc.magic = WF_RTC_MAGIC;
        s_rtc.dirty = 1;                    /* history unknown: stock first */
        s_rtc.last = WF_STOCK_DIRTY;
    }
    return &s_rtc;
}

static void digest16(const uint8_t *data, size_t len, char out[WF_DIGEST_HEX + 1])
{
    uint8_t h[32] = {0};
    mbedtls_sha256(data, len, h, 0);
    for (int i = 0; i < WF_DIGEST_HEX / 2; i++) snprintf(out + 2 * i, 3, "%02x", h[i]);
}

static void state_now(wf_state_t *st)
{
    const wf_rtc_t *r = rtc();
    memset(st, 0, sizeof *st);
    st->have_set = r->have_set;
    memcpy(st->set, r->set_digest, sizeof st->set);
    st->have_temp = r->have_temp;
    st->temp_x2 = r->temp_x2;
    st->count = r->count;
    st->dirty = r->dirty;
    memcpy(st->glass, r->glass, sizeof st->glass);
}

static void absolute_url(const char *server_url, const char *url, char *out, size_t cap)
{
    if (strncmp(url, "http://", 7) == 0 || strncmp(url, "https://", 8) == 0)
        snprintf(out, cap, "%s", url);
    else
        snprintf(out, cap, "%s%s", server_url, url);
}

static void drop_offer(void)
{
    memset(&s_offer, 0, sizeof s_offer);
    s_have_table = false;
    free(s_hold_frame);
    s_hold_frame = NULL;
}

void waveform_run_frame_meta(const char *offer_json, const char *server_url)
{
    /* Only the status response following this frame can authorise a paint. */
    s_enabled = false;
    drop_offer();
    if (!offer_json || !offer_json[0]) return;
    if (!wf_offer_parse(offer_json, strlen(offer_json), &s_offer)) {
        ESP_LOGW(TAG, "offer ignored: not understood");
        return;
    }
    /* Decide on what was true at the last paint. The set and the temperature
     * are read again at paint time and can still turn this into a stock
     * refresh; this only avoids downloads that could never be used. */
    wf_state_t st;
    state_now(&st);
    const wf_decision_t d = wf_decide(&s_offer, &st);
    if (d != WF_USE) {
        ESP_LOGI(TAG, "offer not usable now (%s)", wf_decision_name(d));
        rtc()->last = (uint8_t)d;
        drop_offer();
        return;
    }

    char url[WF_URL_CAP + 180];
    fetched_image_t img = {0};
    absolute_url(server_url, s_offer.table_url, url, sizeof url);
    if (image_fetch_auth(url, rest_bearer_token(), &img) != ESP_OK || img.len != S6_LUT_BYTES) {
        ESP_LOGW(TAG, "table fetch failed");
        free(img.data);
        drop_offer();
        return;
    }
    char got[WF_DIGEST_HEX + 1];
    digest16(img.data, img.len, got);
    if (strcmp(got, s_offer.table) != 0) {
        ESP_LOGW(TAG, "table does not match its digest");
        free(img.data);
        drop_offer();
        return;
    }
    memcpy(s_table, img.data, S6_LUT_BYTES);
    free(img.data);
    s_have_table = true;

    if (s_offer.mode == WF_MODE_PARTIAL) {
        fetched_image_t hold = {0};
        absolute_url(server_url, s_offer.frame_url, url, sizeof url);
        if (image_fetch_auth(url, rest_bearer_token(), &hold) != ESP_OK ||
            hold.len != (size_t)EPD_BUF_BYTES) {
            ESP_LOGW(TAG, "partial frame fetch failed");
            free(hold.data);
            drop_offer();
            return;
        }
        /* Only the six colour codes and the hold code may appear. */
        for (size_t i = 0; i < hold.len; i++) {
            const uint8_t hi = hold.data[i] >> 4, lo = hold.data[i] & 0x0F;
            if (hi > 6 || lo > 6) {
                ESP_LOGW(TAG, "partial frame carries a code this panel has no slot for");
                free(hold.data);
                drop_offer();
                return;
            }
        }
        s_hold_frame = hold.data;
    }
    ESP_LOGI(TAG, "offer staged: %s, table %s", s_offer.mode == WF_MODE_PARTIAL ? "partial" : "fast full",
             s_offer.table);
}

void waveform_run_status(bool enabled, const char *want_set)
{
    s_enabled = enabled;
    const wf_rtc_t *r = rtc();
    if (!enabled || !want_set || !want_set[0]) return;
    if (!r->have_set || strcmp(want_set, r->set_digest) != 0) return;
    const rest_status_t st = rest_post_waveform_set(r->set, S6_LUT_BYTES, r->set_digest, 8000);
    ESP_LOGI(TAG, "stock set %s upload: %s", r->set_digest, st == REST_OK ? "ok" : "failed");
}

/* Read the controller temperature and the stock set it loaded at reset.
 * Both reads come before any table upload, as the research requires. */
static void read_panel(void)
{
    wf_rtc_t *r = rtc();
    uint8_t t[2] = {0};
    r->have_temp = s6s_wf_read_temp_raw(t) ? 1 : 0;
    r->temp_x2 = (int16_t)wf_temp_x2(t);

    static uint8_t raw[S6S_WF_READ_BYTES];
    const int off = s6s_wf_read_stock(raw);
    if (off < 0) {
        r->have_set = 0;
        r->set_digest[0] = '\0';
        ESP_LOGW(TAG, "stock set read-back failed");
        return;
    }
    char d[WF_DIGEST_HEX + 1];
    digest16(raw + off, S6_LUT_BYTES, d);
    if (!r->have_set || strcmp(d, r->set_digest) != 0) {
        ESP_LOGI(TAG, "stock set is now %s (controller at %d.%d C)", d, r->temp_x2 / 2,
                 (r->temp_x2 & 1) ? 5 : 0);
        memcpy(r->set, raw + off, S6_LUT_BYTES);
        memcpy(r->set_digest, d, sizeof r->set_digest);
    }
    r->have_set = 1;
}

bool waveform_run_paint(const uint8_t *frame, size_t len)
{
    /* A staged table is not permission. A missing or disabled /status
     * response must leave the panel on its stock waveform. */
    if (!s_enabled) return false;
    if (len != (size_t)EPD_BUF_BYTES) return false;
    wf_rtc_t *r = rtc();
    read_panel();
    if (!s_have_table) { r->last = WF_STOCK_NO_OFFER; return false; }

    wf_state_t st;
    state_now(&st);
    const wf_decision_t d = wf_decide(&s_offer, &st);
    r->last = (uint8_t)d;
    if (d != WF_USE) {
        ESP_LOGI(TAG, "stock refresh (%s)", wf_decision_name(d));
        return false;
    }

    /* The envelope is this panel's own stock values and nothing else. */
    s6s_wf_regs_t regs;
    memcpy(regs.pwr, s_offer.pwr, sizeof regs.pwr);
    regs.vdcs = s_offer.vdcs;
    s6_gate_params_t gate = {
        .pwr_prefix = {0x3f, 0x00},
        .max_frames = 2500,
        .own_stock = r->set,
    };
    s6_lut_header_rails(r->set, gate.rail_min);
    s6_lut_header_rails(r->set, gate.rail_max);
    gate.vdcs_min = gate.vdcs_max = s6_lut_header_vcom(r->set);

    const uint8_t *image = (s_offer.mode == WF_MODE_PARTIAL) ? s_hold_frame : frame;
    r->dirty = 1;
    uint32_t busy_ms = 0;
    s6_gate_t verdict = S6_GATE_OK;
    const s6s_wf_result_t res = s6s_wf_display(s_table, &regs, &gate, image, &verdict, &busy_ms);
    if (res == S6S_WF_OK) {
        r->dirty = 0;
        if (r->count < 255) r->count++;
        ESP_LOGI(TAG, "custom refresh %u of this run done in %u ms", (unsigned)r->count,
                 (unsigned)busy_ms);
        return true;
    }
    if (res == S6S_WF_REFUSED) {
        /* Nothing reached the panel. */
        r->dirty = 0;
        ESP_LOGW(TAG, "table refused by the gate (%s); stock refresh", s6_gate_name(verdict));
        return false;
    }
    /* Something was sent and did not finish. Bring the controller back to a
     * known state; the stock refresh that follows clears `dirty`. */
    ESP_LOGE(TAG, "custom refresh failed (%d); stock refresh", (int)res);
    epd_init();
    return false;
}

void waveform_run_painted(const char *etag)
{
    wf_rtc_t *r = rtc();
    snprintf(r->glass, sizeof r->glass, "%s", etag ? etag : "");
}

void waveform_run_stock_painted(void)
{
    wf_rtc_t *r = rtc();
    r->count = 0;
    r->dirty = 0;
    r->glass[0] = '\0';
}

void waveform_run_add_status(cJSON *o)
{
    const wf_rtc_t *r = rtc();
    cJSON *w = cJSON_AddObjectToObject(o, "waveform");
    if (!w) return;
    cJSON_AddNumberToObject(w, "schema", WF_SCHEMA);
    cJSON_AddStringToObject(w, "class", "s6-800");
    cJSON_AddNumberToObject(w, "budget_cap", WF_BUDGET_CAP);
    if (r->have_set) cJSON_AddStringToObject(w, "set", r->set_digest);
    if (r->have_temp) cJSON_AddNumberToObject(w, "temp_c", r->temp_x2 / 2.0);
    cJSON_AddNumberToObject(w, "count", r->count);
    cJSON_AddStringToObject(w, "last", wf_decision_name((wf_decision_t)r->last));
}

#endif /* EPD_S6_WAVEFORM */
