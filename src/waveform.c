/* waveform.c: see waveform.h. */
#include "waveform.h"

#include <string.h>

#include "cJSON.h"

static bool is_digest(const char *s)
{
    if (!s || strlen(s) != WF_DIGEST_HEX) return false;
    for (const char *p = s; *p; p++)
        if (!((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f'))) return false;
    return true;
}

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool copy_str(const cJSON *o, const char *key, char *out, size_t cap)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    if (!cJSON_IsString(v) || !v->valuestring) return false;
    const size_t n = strlen(v->valuestring);
    if (n == 0 || n >= cap) return false;
    memcpy(out, v->valuestring, n + 1);
    return true;
}

static bool parse(const cJSON *o, wf_offer_t *out)
{
    if (!cJSON_IsObject(o)) return false;
    const cJSON *schema = cJSON_GetObjectItemCaseSensitive(o, "schema");
    if (!cJSON_IsNumber(schema) || schema->valueint != WF_SCHEMA) return false;

    char mode[16] = {0};
    if (!copy_str(o, "mode", mode, sizeof mode)) return false;
    if (strcmp(mode, "fast_full") == 0)    out->mode = WF_MODE_FAST_FULL;
    else if (strcmp(mode, "partial") == 0) out->mode = WF_MODE_PARTIAL;
    else return false;

    if (!copy_str(o, "table", out->table, sizeof out->table) || !is_digest(out->table)) return false;
    if (!copy_str(o, "base_set", out->base_set, sizeof out->base_set) || !is_digest(out->base_set))
        return false;
    if (!copy_str(o, "table_url", out->table_url, sizeof out->table_url)) return false;

    char pwr[16] = {0};
    if (!copy_str(o, "pwr", pwr, sizeof pwr) || strlen(pwr) != 12) return false;
    for (int i = 0; i < 6; i++) {
        const int hi = hex_nibble(pwr[2 * i]), lo = hex_nibble(pwr[2 * i + 1]);
        if (hi < 0 || lo < 0) return false;
        out->pwr[i] = (uint8_t)((hi << 4) | lo);
    }

    const cJSON *vdcs = cJSON_GetObjectItemCaseSensitive(o, "vdcs");
    if (!cJSON_IsNumber(vdcs) || vdcs->valueint < 0 || vdcs->valueint > 255) return false;
    out->vdcs = (uint8_t)vdcs->valueint;

    const cJSON *budget = cJSON_GetObjectItemCaseSensitive(o, "budget");
    if (!cJSON_IsNumber(budget) || budget->valueint < 1) return false;
    out->budget = budget->valueint;

    if (out->mode == WF_MODE_PARTIAL) {
        if (!copy_str(o, "frame_url", out->frame_url, sizeof out->frame_url)) return false;
        if (!copy_str(o, "over", out->over, sizeof out->over)) return false;
    }
    return true;
}

bool wf_offer_parse(const char *json, size_t len, wf_offer_t *out)
{
    memset(out, 0, sizeof *out);
    if (!json || !len) return false;
    cJSON *o = cJSON_ParseWithLength(json, len);
    const bool ok = o && parse(o, out);
    cJSON_Delete(o);
    if (!ok) memset(out, 0, sizeof *out);
    return ok;
}

wf_decision_t wf_decide(const wf_offer_t *offer, const wf_state_t *st)
{
    if (!offer || offer->mode == WF_MODE_NONE) return WF_STOCK_NO_OFFER;
    /* A refresh that did not finish leaves the glass and the charge history
     * unknown: only a stock refresh clears that. */
    if (st->dirty) return WF_STOCK_DIRTY;
    if (!st->have_set) return WF_STOCK_NO_SET;
    if (strcmp(st->set, offer->base_set) != 0) return WF_STOCK_SET_MISMATCH;
    if (!st->have_temp || st->temp_x2 < WF_TEMP_MIN_X2 || st->temp_x2 > WF_TEMP_MAX_X2)
        return WF_STOCK_TEMPERATURE;
    const int budget = offer->budget < WF_BUDGET_CAP ? offer->budget : WF_BUDGET_CAP;
    if (st->count >= budget) return WF_STOCK_BUDGET;
    if (offer->mode == WF_MODE_PARTIAL &&
        (st->glass[0] == '\0' || strcmp(st->glass, offer->over) != 0))
        return WF_STOCK_GLASS;
    return WF_USE;
}

const char *wf_decision_name(wf_decision_t d)
{
    switch (d) {
    case WF_USE:                return "custom";
    case WF_STOCK_NO_OFFER:     return "no_offer";
    case WF_STOCK_NO_SET:       return "no_set";
    case WF_STOCK_SET_MISMATCH: return "set_mismatch";
    case WF_STOCK_TEMPERATURE:  return "temperature";
    case WF_STOCK_BUDGET:       return "budget";
    case WF_STOCK_DIRTY:        return "unfinished";
    case WF_STOCK_GLASS:        return "glass";
    }
    return "?";
}

int wf_temp_x2(const uint8_t raw[2])
{
    return (int)(int8_t)raw[0] * 2 + ((raw[1] & 0x80) ? 1 : 0);
}
