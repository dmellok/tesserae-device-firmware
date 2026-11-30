/*
 * HTTP(S) image downloader.
 *
 * Streams the response body into a PSRAM-allocated buffer (returned to
 * the caller, who must free() it). Uses the mbedTLS root-CA bundle, so
 * any public HTTPS URL works without per-host certs.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

typedef struct {
    uint8_t *data;       /* PSRAM allocation; caller must free() */
    size_t   len;
    char     content_type[64];  /* e.g. "image/jpeg", "application/octet-stream" */
} fetched_image_t;

/* Refuse anything larger than this. A panel-native raw frame is 960KB;
 * a generous JPEG cap of ~4MB leaves headroom while preventing a runaway
 * download from OOM'ing us. */
#define IMAGE_FETCH_MAX_BYTES  (4 * 1024 * 1024)

/* On success, fills `out` (caller frees out->data). On failure leaves
 * out->data == NULL. */
esp_err_t image_fetch(const char *url, fetched_image_t *out);

/* As image_fetch(), adding an Authorization: Bearer header when bearer_token
 * is non-empty (deck frame endpoint). Returns ESP_ERR_NOT_FOUND on a 404 --
 * the deck contract's "stale manifest, re-fetch it" signal. */
esp_err_t image_fetch_auth(const char *url, const char *bearer_token,
                           fetched_image_t *out);

/* As image_fetch_auth(), plus conditional-GET support for the cloud relay:
 * sends If-None-Match when etag_in is non-empty, reports the raw HTTP status
 * in *status, and copies the response ETag (quotes stripped) into etag_out.
 *
 * The relay leans on all three: 304 means "unchanged, keep the current image"
 * and 204 "no frame yet", neither of which is an error, and the returned ETag
 * is what the next poll sends back. Those statuses come back ESP_OK with
 * out->data == NULL, so the caller branches on *status rather than on err.
 * etag_out may be NULL if the caller does not track it. */
esp_err_t image_fetch_conditional(const char *url, const char *bearer_token,
                                  const char *etag_in,
                                  char *etag_out, size_t etag_out_cap,
                                  int *status, fetched_image_t *out);

/* Streamed variant for boards that cannot hold a frame: the body is handed to
 * `sink` in arrival order, chunk by chunk, and never buffered here. The sink
 * gets the response Content-Length (-1 when chunked / unknown) with every
 * call so it can refuse a wrong-sized frame before the first byte reaches
 * the panel; returning anything but ESP_OK aborts the download, and the call
 * then returns ESP_ERR_INVALID_RESPONSE. Only 2xx bodies reach the sink.
 * *received (optional) is the byte count delivered. */
typedef esp_err_t (*image_sink_fn)(void *user, const uint8_t *data, size_t len,
                                   int64_t content_length);
esp_err_t image_fetch_to_sink(const char *url, const char *bearer_token,
                              image_sink_fn sink, void *user, size_t *received);

/* As image_fetch_auth(), except that a body whose Content-Length is exactly
 * split_len is handed to `sink` chunk by chunk instead of being buffered, and
 * *split is set. Every other body is buffered into `out` as usual, so one
 * request serves a board that can hold one of its frame sizes and not the
 * other (dual-depth with no PSRAM: a mono frame fits, a grey one does not).
 * The choice is made from the declared length, before the first byte moves.
 * A split body leaves out->data NULL; a sink that returns anything but ESP_OK
 * aborts the download and the call returns ESP_ERR_INVALID_RESPONSE, with
 * *split still true. The sink must check the byte count it was given: a short
 * body can still end in ESP_OK. */
esp_err_t image_fetch_split(const char *url, const char *bearer_token,
                            fetched_image_t *out, size_t split_len,
                            image_sink_fn sink, void *user, bool *split);
