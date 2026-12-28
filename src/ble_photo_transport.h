#pragma once

#include "cJSON.h"
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/* Keep max_window at four. Only an explicit Write Command opt-in allows
 * grouping ACKs, independently of the optional lossless encoding. */
#define BLE_PHOTO_WWR_WINDOW 16

typedef struct {
    uint32_t wire_bytes;
    unsigned ack_every;
    unsigned pending;
} ble_photo_transport_t;

static inline bool ble_photo_transport_parse(ble_photo_transport_t *out, const cJSON *begin,
                                              uint32_t frame_bytes, bool extended_queue)
{
    const cJSON *encoding = cJSON_GetObjectItemCaseSensitive(begin, "encoding");
    const cJSON *wire = cJSON_GetObjectItemCaseSensitive(begin, "wire_bytes");
    const cJSON *window = cJSON_GetObjectItemCaseSensitive(begin, "wwr_window");
    if (window && (!extended_queue || !cJSON_IsNumber(window) ||
                   window->valuedouble != BLE_PHOTO_WWR_WINDOW)) return false;

    uint32_t bytes = frame_bytes;
    if (encoding || wire) {
        if (!cJSON_IsString(encoding) || strcmp(encoding->valuestring, "deflate-raw") != 0 ||
            !cJSON_IsNumber(wire) ||
            !(wire->valuedouble >= 1 && wire->valuedouble < frame_bytes)) return false;
        bytes = (uint32_t)wire->valuedouble;
        if ((double)bytes != wire->valuedouble) return false;
    }

    *out = (ble_photo_transport_t){ .wire_bytes = bytes, .ack_every = window ? 4 : 1 };
    return true;
}

/* A duplicate or gap leaves the offset unchanged. Always answer those and
 * the last packet immediately, even when the group is only partially full. */
static inline bool ble_photo_ack_due(ble_photo_transport_t *transport, size_t before, size_t after)
{
    if (after > before && after < transport->wire_bytes &&
        ++transport->pending < transport->ack_every) return false;
    transport->pending = 0;
    return true;
}
