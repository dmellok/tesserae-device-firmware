#include "image_fetcher.h"
#include "app_config.h"
#include "memory_diag.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"

static const char *TAG = "fetch";

typedef struct {
    fetched_image_t *out;
    size_t cap;          /* current buffer capacity */
    size_t content_len;  /* Content-Length from the response, 0 if not sent */
    bool   oom;          /* set if any realloc fails */
    char  *etag;         /* optional: response ETag, quotes stripped */
    size_t etag_cap;
    /* image_fetch_split(): a body of exactly split_len goes to split_sink
     * instead of the buffer. */
    size_t        split_len;
    image_sink_fn split_sink;
    void         *split_user;
    bool          splitting;     /* this body is going to the sink */
    bool          sink_failed;   /* the sink refused; stop reading */
} dl_ctx_t;

/* Copy an ETag header value, dropping the surrounding quotes and any weak
 * validator prefix, so callers can round-trip it into If-None-Match without
 * caring how the origin formatted it. */
static void copy_etag(dl_ctx_t *ctx, const char *value)
{
    if (!ctx->etag || !ctx->etag_cap || !value) return;
    if (strncasecmp(value, "W/", 2) == 0) value += 2;
    size_t n = strlen(value);
    if (n >= 2 && value[0] == '"' && value[n - 1] == '"') { value++; n -= 2; }
    if (n >= ctx->etag_cap) n = ctx->etag_cap - 1;
    memcpy(ctx->etag, value, n);
    ctx->etag[n] = '\0';
}

static esp_err_t on_http(esp_http_client_event_t *e)
{
    dl_ctx_t *ctx = e->user_data;

    switch (e->event_id) {
    case HTTP_EVENT_ON_HEADER:
        if (strcasecmp(e->header_key, "Content-Type") == 0) {
            strncpy(ctx->out->content_type, e->header_value,
                    sizeof(ctx->out->content_type) - 1);
        } else if (strcasecmp(e->header_key, "ETag") == 0) {
            copy_etag(ctx, e->header_value);
        } else if (strcasecmp(e->header_key, "Content-Length") == 0) {
            char *end = NULL;
            unsigned long n = strtoul(e->header_value, &end, 10);
            if (end && end != e->header_value && n > 0 && n <= IMAGE_FETCH_MAX_BYTES) {
                ctx->content_len = (size_t)n;
            }
        }
        break;

    case HTTP_EVENT_ON_DATA: {
        if (ctx->oom || ctx->sink_failed) return ESP_FAIL;

        /* A body of the split length never touches the buffer. Decided on the
         * first chunk, from the length the server declared, and only for a
         * 2xx: an error page must not reach the panel. */
        if (ctx->split_sink && !ctx->splitting && !ctx->cap &&
            ctx->content_len == ctx->split_len) {
            int status = esp_http_client_get_status_code(e->client);
            if (status >= 200 && status < 300) ctx->splitting = true;
        }
        if (ctx->splitting) {
            if (ctx->split_sink(ctx->split_user, e->data, (size_t)e->data_len,
                                (int64_t)ctx->content_len) != ESP_OK) {
                ctx->sink_failed = true;
                return ESP_FAIL;
            }
            break;
        }

        size_t need = ctx->out->len + e->data_len;
        if (need > IMAGE_FETCH_MAX_BYTES) {
            ESP_LOGE(TAG, "response would exceed %u-byte cap",
                     (unsigned)IMAGE_FETCH_MAX_BYTES);
            ctx->oom = true;
            return ESP_FAIL;
        }

        /* The server says how big the body is: allocate exactly that, once.
         * Doubling past it can ask for twice the frame (a 96000-byte
         * four-grey frame asked for 128K on a C3 with no PSRAM, #59). */
        if (need > ctx->cap && !ctx->cap && ctx->content_len >= need) {
            uint8_t *exact = heap_caps_malloc(ctx->content_len, TESSERAE_FB_CAPS);
            if (exact) {
                ctx->out->data = exact;
                ctx->cap = ctx->content_len;
            }
        }

        /* No length (or it was wrong): grow geometrically; start at 64KB. */
        if (need > ctx->cap) {
            size_t new_cap = ctx->cap ? ctx->cap : 65536;
#if !CONFIG_SPIRAM
            /* No PSRAM: the frame is the biggest thing this heap will ever
             * hold, and doubling 64K -> 128K -> 256K keeps the old block alive
             * beside the new one during each realloc. Size the first block to
             * exactly one frame instead: a raw frame then fits in one
             * allocation with no copy, and anything larger still grows. */
            if (!ctx->cap && (size_t)EPD_BUF_BYTES > new_cap) new_cap = EPD_BUF_BYTES;
#endif
            while (new_cap < need) new_cap *= 2;
            if (new_cap > IMAGE_FETCH_MAX_BYTES) new_cap = IMAGE_FETCH_MAX_BYTES;

            uint8_t *grown = heap_caps_realloc(ctx->out->data, new_cap, TESSERAE_FB_CAPS);
            if (!grown && new_cap > need) {
                /* The doubled block didn't fit; try just what this chunk needs. */
                new_cap = need;
                grown = heap_caps_realloc(ctx->out->data, new_cap, TESSERAE_FB_CAPS);
            }
            if (!grown) {
                /* Say what the heap looked like: "does not fit" and "is
                 * fragmented" need different fixes and read the same without
                 * these two numbers. */
                ESP_LOGE(TAG, "frame buffer realloc(%u) failed "
                         "(body %u B, free %u B, largest block %u B)",
                         (unsigned)new_cap, (unsigned)ctx->content_len,
                         (unsigned)heap_caps_get_free_size(TESSERAE_FB_CAPS),
                         (unsigned)heap_caps_get_largest_free_block(TESSERAE_FB_CAPS));
                ctx->oom = true;
                return ESP_FAIL;
            }
            ctx->out->data = grown;
            ctx->cap = new_cap;
        }
        memcpy(ctx->out->data + ctx->out->len, e->data, e->data_len);
        ctx->out->len = need;
        break;
    }

    default:
        break;
    }
    return ESP_OK;
}

esp_err_t image_fetch_conditional(const char *url, const char *bearer_token,
                                  const char *etag_in,
                                  char *etag_out, size_t etag_out_cap,
                                  int *status_out, fetched_image_t *out)
{
    if (!url || !out) return ESP_ERR_INVALID_ARG;
    memset(out, 0, sizeof(*out));
    if (etag_out && etag_out_cap) etag_out[0] = '\0';
    if (status_out) *status_out = 0;

    dl_ctx_t ctx = { .out = out, .cap = 0, .oom = false,
                     .etag = etag_out, .etag_cap = etag_out_cap };

    esp_http_client_config_t cfg = {
        .url = url,
        .event_handler = on_http,
        .user_data = &ctx,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 30000,
        .buffer_size = 4096,
        .buffer_size_tx = 1024,
    };
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (!cli) return ESP_FAIL;

    if (bearer_token && bearer_token[0]) {
        char auth[300];
        snprintf(auth, sizeof auth, "Bearer %s", bearer_token);
        esp_http_client_set_header(cli, "Authorization", auth);
    }
    if (etag_in && etag_in[0]) {
        char inm[96];
        snprintf(inm, sizeof inm, "\"%s\"", etag_in);
        esp_http_client_set_header(cli, "If-None-Match", inm);
    }

    esp_err_t err = esp_http_client_perform(cli);
    int status = esp_http_client_get_status_code(cli);
    esp_http_client_cleanup(cli);
    if (status_out) *status_out = status;

    if (ctx.oom) {
        free(out->data);
        memset(out, 0, sizeof(*out));
        return ESP_ERR_NO_MEM;
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "perform failed: %s", esp_err_to_name(err));
        free(out->data);
        memset(out, 0, sizeof(*out));
        return err;
    }
    /* 304/204 are normal relay outcomes ("unchanged" / "nothing yet"), not
     * errors: report ESP_OK with an empty body and let the caller branch on
     * the status code. */
    if (status == 304 || status == 204) {
        free(out->data);
        memset(out, 0, sizeof(*out));
        return ESP_OK;
    }
    if (status < 200 || status >= 300) {
        ESP_LOGE(TAG, "http status %d", status);
        free(out->data);
        memset(out, 0, sizeof(*out));
        return (status == 404) ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }
    ESP_LOGI(TAG, "downloaded %u bytes (type=%s)",
             (unsigned)out->len, out->content_type[0] ? out->content_type : "?");
    return ESP_OK;
}

esp_err_t image_fetch_split(const char *url, const char *bearer_token,
                            fetched_image_t *out, size_t split_len,
                            image_sink_fn sink, void *user, bool *split)
{
    if (!url || !out) return ESP_ERR_INVALID_ARG;
    memset(out, 0, sizeof(*out));
    if (split) *split = false;

    dl_ctx_t ctx = { .out = out, .cap = 0, .oom = false,
                     .split_len = split_len, .split_sink = sink,
                     .split_user = user };

    esp_http_client_config_t cfg = {
        .url = url,
        .event_handler = on_http,
        .user_data = &ctx,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 30000,
        .buffer_size = 4096,
        .buffer_size_tx = 1024,
    };
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (!cli) return ESP_FAIL;

    if (bearer_token && bearer_token[0]) {
        char auth[300];
        snprintf(auth, sizeof auth, "Bearer %s", bearer_token);
        esp_http_client_set_header(cli, "Authorization", auth);
    }

    esp_err_t err = esp_http_client_perform(cli);
    int status = esp_http_client_get_status_code(cli);
    esp_http_client_cleanup(cli);

    if (split) *split = ctx.splitting;
    if (ctx.sink_failed) return ESP_ERR_INVALID_RESPONSE;
    if (ctx.oom) {
        if (out->data) free(out->data);
        memset(out, 0, sizeof(*out));
        return ESP_ERR_NO_MEM;
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "perform failed: %s", esp_err_to_name(err));
        if (out->data) free(out->data);
        memset(out, 0, sizeof(*out));
        return err;
    }
    if (status < 200 || status >= 300) {
        ESP_LOGE(TAG, "http status %d", status);
        if (out->data) free(out->data);
        memset(out, 0, sizeof(*out));
        /* 404 is a contract signal on deck frame URLs (stale manifest ->
         * caller re-fetches the manifest), so keep it distinguishable. */
        return (status == 404) ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }

    if (ctx.splitting) {
        ESP_LOGI(TAG, "streamed a %u-byte body", (unsigned)ctx.content_len);
        return ESP_OK;
    }
    ESP_LOGI(TAG, "downloaded %u bytes (type=%s)",
             (unsigned)out->len, out->content_type[0] ? out->content_type : "?");
    return ESP_OK;
}

esp_err_t image_fetch_auth(const char *url, const char *bearer_token,
                           fetched_image_t *out)
{
    return image_fetch_split(url, bearer_token, out, 0, NULL, NULL, NULL);
}

#ifdef TESSERAE_BOARD_PAPERLESSPAPER_OPENPAPER_7
/* The OpenPaper 7 has no PSRAM. Reserve its one raw frame before the
 * HTTP client and TCP receive buffers can split the largest free block.
 * The decoder takes ownership on success, without a second copy. */
static esp_err_t op7_receive(void *user, const uint8_t *data, size_t len,
                             int64_t content_length)
{
    fetched_image_t *out = user;
    if ((content_length >= 0 && content_length != EPD_BUF_BYTES) ||
        len > EPD_BUF_BYTES - out->len)
        return ESP_ERR_INVALID_SIZE;
    memcpy(out->data + out->len, data, len);
    out->len += len;
    return ESP_OK;
}

static esp_err_t op7_fetch(const char *url, fetched_image_t *out)
{
    memset(out, 0, sizeof(*out));
    out->data = heap_caps_malloc(EPD_BUF_BYTES, TESSERAE_FB_CAPS);
    if (!out->data) {
        ESP_LOGW(TAG, "frame reservation failed, trying normal fetch");
        return image_fetch_auth(url, NULL, out);
    }
    esp_err_t err = image_fetch_to_sink(url, NULL, op7_receive, out, NULL);
    if (err == ESP_OK && out->len != EPD_BUF_BYTES) err = ESP_ERR_INVALID_SIZE;
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "op7 fetch failed: %s after %u bytes",
                 esp_err_to_name(err), (unsigned)out->len);
        free(out->data);
        memset(out, 0, sizeof(*out));
    }
    return err;
}
#endif

esp_err_t image_fetch(const char *url, fetched_image_t *out)
{
#ifdef TESSERAE_BOARD_PAPERLESSPAPER_OPENPAPER_7
    if (!out) return ESP_ERR_INVALID_ARG;
    if (!url) {
        memset(out, 0, sizeof(*out));
        return ESP_ERR_INVALID_ARG;
    }
    /* Leave room for the TLS handshake on HTTPS connections. */
    if (strncasecmp(url, "http://", 7) == 0) return op7_fetch(url, out);
#endif
    return image_fetch_auth(url, NULL, out);
}

/* ---------- streamed download (no buffer) ---------- */

typedef struct {
    image_sink_fn sink;
    void         *user;
    size_t        received;
    bool          failed;    /* sink refused; stop reading */
} sink_ctx_t;

static esp_err_t on_http_sink(esp_http_client_event_t *e)
{
    sink_ctx_t *ctx = e->user_data;
    if (e->event_id != HTTP_EVENT_ON_DATA) return ESP_OK;
    if (ctx->failed) return ESP_FAIL;
    /* Only hand a 2xx body to the sink: an error page must not reach the
     * panel. esp_http_client has parsed the status line by the first byte. */
    int status = esp_http_client_get_status_code(e->client);
    if (status < 200 || status >= 300) return ESP_OK;
    int64_t content_length = esp_http_client_get_content_length(e->client);
    if (ctx->sink(ctx->user, e->data, (size_t)e->data_len, content_length) != ESP_OK) {
        ctx->failed = true;
        return ESP_FAIL;
    }
    ctx->received += (size_t)e->data_len;
    return ESP_OK;
}

esp_err_t image_fetch_to_sink(const char *url, const char *bearer_token,
                              image_sink_fn sink, void *user, size_t *received)
{
    if (!url || !sink) return ESP_ERR_INVALID_ARG;
    if (received) *received = 0;

    sink_ctx_t ctx = { .sink = sink, .user = user };

    esp_http_client_config_t cfg = {
        .url = url,
        .event_handler = on_http_sink,
        .user_data = &ctx,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 30000,
        .buffer_size = 4096,
        .buffer_size_tx = 1024,
    };
#ifdef TESSERAE_BOARD_PAPERLESSPAPER_OPENPAPER_7
    if (sink == op7_receive) cfg.buffer_size = 2048;
#endif
    esp_http_client_handle_t cli = esp_http_client_init(&cfg);
    if (!cli) return ESP_FAIL;

    if (bearer_token && bearer_token[0]) {
        char auth[300];
        snprintf(auth, sizeof auth, "Bearer %s", bearer_token);
        esp_http_client_set_header(cli, "Authorization", auth);
    }

#ifdef TESSERAE_BOARD_PAPERLESSPAPER_OPENPAPER_7
    if (sink == op7_receive) memory_diag("HTTP ready");
#endif
    esp_err_t err = esp_http_client_perform(cli);
#ifdef TESSERAE_BOARD_PAPERLESSPAPER_OPENPAPER_7
    if (sink == op7_receive) memory_diag("HTTP complete");
#endif
    int status = esp_http_client_get_status_code(cli);
    esp_http_client_cleanup(cli);
    if (received) *received = ctx.received;

    if (ctx.failed) return ESP_ERR_INVALID_RESPONSE;
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "perform failed: %s", esp_err_to_name(err));
        return err;
    }
    if (status < 200 || status >= 300) {
        ESP_LOGE(TAG, "http status %d", status);
        return (status == 404) ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }
    ESP_LOGI(TAG, "streamed %u bytes", (unsigned)ctx.received);
    return ESP_OK;
}
