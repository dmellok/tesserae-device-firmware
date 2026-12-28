#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* One raw RFC 1951 stream, one complete packed frame. The caller bounds
 * both buffers using the panel geometry before allocating either. */
bool ble_photo_inflate(const uint8_t *wire, size_t wire_size, uint8_t *frame, size_t frame_size);
