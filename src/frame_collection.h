/*
 * frame_collection.h: pure frame-cache collection contract + album playback.
 *
 * This is the firmware half of docs/dev/frame-cache.md in the Tesserae server.
 * It has no ESP-IDF dependencies so the exact server JSON, cache diff, interval
 * policy and shuffle bag run in host tests before they touch SD or the panel.
 *
 * Slice 1 deliberately retains at most 32 cache:true frames. The server may
 * describe a larger total and mark overflow entries cache:false; those entries
 * count toward total_frames but are not retained for offline playback.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FC_MAX_FRAMES       32
#define FC_ID_CAP           64
#define FC_KIND_CAP         16
#define FC_FRAME_ID_CAP     64
#define FC_VERSION_CAP      32
#define FC_DIGEST_HEX       16
#define FC_URL_CAP          192
#define FC_CURSOR_CAP       96

typedef enum {
    FC_MODE_SEQUENTIAL = 0,
    FC_MODE_SHUFFLE,
} fc_play_mode_t;

typedef enum {
    FC_REPEAT_LOOP = 0,
    FC_REPEAT_RESHUFFLE,
    FC_REPEAT_ONCE,
} fc_repeat_t;

typedef struct {
    char     frame_id[FC_FRAME_ID_CAP];
    int32_t  position;
    char     digest[FC_DIGEST_HEX + 1];
    uint32_t bytes;
    int32_t  ttl_s;
    char     url[FC_URL_CAP];
} fc_frame_t;

typedef struct {
    fc_play_mode_t mode;
    fc_repeat_t    repeat;
    int32_t        interval_s;   /* server request; board code clamps it */
} fc_album_playback_t;

typedef struct {
    int      schema;
    char     collection_id[FC_ID_CAP];
    char     kind[FC_KIND_CAP];
    char     version[FC_VERSION_CAP];
    int32_t  total_frames;       /* includes cache:false entries */
    char     cursor[FC_CURSOR_CAP];
    char     next_cursor[FC_CURSOR_CAP];
    int      n_frames;           /* retained cache:true entries, <= 32 */
    fc_frame_t frames[FC_MAX_FRAMES];
    fc_album_playback_t album;
} fc_manifest_t;

/* Parse schema-1 kind:album collection JSON. Strict for every cache:true frame;
 * cache:false entries are counted but not retained. Unknown additive fields are
 * ignored. More than FC_MAX_FRAMES cache:true entries fails the whole parse.
 * Retained frames are sorted by their producer-supplied position. */
bool fc_manifest_parse(const char *json, size_t len, fc_manifest_t *out);

/* Lookup retained frames. */
const fc_frame_t *fc_find_frame_id(const fc_manifest_t *m, const char *frame_id);
const fc_frame_t *fc_find_digest(const fc_manifest_t *m, const char *digest);

/* Cache differ over content digests. Emits missing manifest digests and cached
 * digests no longer referenced. truncated is set when either supplied output
 * cap is insufficient, so a caller cannot mistake an incomplete plan for a
 * successful sync. */
int fc_sync_plan(const fc_manifest_t *m,
                 const char have[][FC_DIGEST_HEX + 1], int n_have,
                 char fetch[][FC_DIGEST_HEX + 1], int max_fetch,
                 char orphan[][FC_DIGEST_HEX + 1], int max_orphan,
                 int *n_orphan, bool *truncated);

bool fc_digest_valid(const char *s);

/* Pure album traversal state. Keep this in RTC RAM on-device: it changes every
 * frame and must not cause an NVS write. Reset whenever manifest.version moves. */
typedef struct {
    char     version[FC_VERSION_CAP];
    int16_t  current_index;      /* -1 before the first frame */
    uint32_t used_mask;          /* shuffle bag, one bit per retained frame */
    uint32_t rng_state;
    bool     done;               /* repeat:once exhausted */
} fc_play_state_t;

void fc_play_reset(fc_play_state_t *s, const char *version, uint32_t seed);

/* Select the next retained frame index to paint. False means repeat:once has
 * completed (the current frame remains on glass). For shuffle, both loop and
 * reshuffle start a fresh bag; the previous frame is excluded from the first
 * draw of a new bag when at least two frames exist. */
bool fc_play_next(const fc_manifest_t *m, fc_play_state_t *s, int *out_index);

/* Clamp a producer-requested interval. Non-positive requests use default_s;
 * malformed caller bounds also fall back to default_s. */
int32_t fc_interval_clamp(int32_t requested_s, int32_t min_s,
                          int32_t max_s, int32_t default_s);

/* Preserve an existing Album playback deadline across a network interruption.
 * When no deadline exists, schedule one interval from now. Returning a past
 * deadline is intentional: the wake loop will repaint locally on its next
 * minimum-delay wake rather than allowing network frames to starve the Album. */
int64_t fc_interrupt_resume_at(int64_t scheduled_at, int64_t now,
                               int32_t interval_s);

/* Manifest fetch policy.
 *
 * The server renders an album's frames the first time its manifest is asked
 * for, which can take longer than a request should be held. A current server
 * waits about 8 s and then answers 503 with Retry-After while it carries on
 * rendering; an older one holds the request until every frame is rendered
 * (and keeps rendering if the client hangs up). 15 s, the timeout this
 * request used to have, lost to the older server on a five-photo album for a
 * 1872x1404 panel (#88, dmellok/tesserae#247).
 *
 * FC_MANIFEST_TIMEOUT_MS is the per-request timeout. FC_MANIFEST_WAIT_MAX_MS
 * is the latest point in a wake, measured from the first request, at which
 * another attempt may still start, so a wake spends at most that plus one
 * timeout on the manifest. Past it the sync is left to the next wake, by
 * which time the server has finished. */
#define FC_MANIFEST_TIMEOUT_MS    30000u
#define FC_MANIFEST_WAIT_MAX_MS   45000u
#define FC_MANIFEST_MAX_ATTEMPTS  4
#define FC_MANIFEST_RENDERING_HTTP 503

/* What to do after a manifest request that brought no manifest: the
 * milliseconds to wait before asking again, or -1 to give up for this wake.
 *
 *   http_status    status of the response, 0 when there was none (timeout,
 *                  connection lost)
 *   retry_after_s  the response's Retry-After, 0 when absent
 *   attempt        which request this was, from 1
 *   spent_ms       time since the first request was sent
 *
 * A 503 is waited out for Retry-After (5 s when the header is missing) as
 * long as the next attempt would start inside FC_MANIFEST_WAIT_MAX_MS. A
 * request with no response is retried once, after 2 s. Anything else (401,
 * 404, 500, a malformed 200) is not retried: asking again would not change
 * the answer. */
int32_t fc_manifest_retry_delay_ms(int http_status, int retry_after_s,
                                   int attempt, uint32_t spent_ms);
