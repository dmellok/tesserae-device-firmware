#include "ble_photo_deflate.h"

#if defined(ESP_PLATFORM) && TESSERAE_BLE_PHOTO_ENABLED
#include "esp_heap_caps.h"
#include "miniz.h"
#include <stdlib.h>

bool ble_photo_inflate(const uint8_t *wire, size_t wire_size, uint8_t *frame, size_t frame_size)
{
    if (!wire || !frame || !wire_size || wire_size >= frame_size) return false;
    /* The ROM decoder's work area is much larger than the BLE worker stack.
     * Both payloads and the decoder live in PSRAM, only for this transfer. */
    tinfl_decompressor *state = heap_caps_calloc(1, sizeof *state, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!state) return false;
    tinfl_init(state);
    size_t in = wire_size, out = frame_size;
    tinfl_status result = tinfl_decompress(state, wire, &in, frame, frame, &out,
                                            TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
    free(state);
    return result == TINFL_STATUS_DONE && in == wire_size && out == frame_size;
}
#endif
