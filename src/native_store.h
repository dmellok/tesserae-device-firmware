/* Native UI: the scene, kept in flash.
 *
 * One document in a partition of its own ("scene", in partitions_native.csv),
 * written only when the server's scene differs from the one kept, so a start
 * without the server, and every wake from sleep, has the screen at once. A
 * device whose table has no such partition (it took this firmware over the
 * air, with the stock table) keeps it in the same stretch of flash, claimed
 * when the firmware starts; only a flash too small for that keeps nothing.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The kept scene as a malloc'd, NUL-terminated string, or NULL. `crc` gets
 * its checksum, the same one native_store_crc() gives the text. */
char *native_store_load(uint32_t *crc);

/* Keep a scene. Returns false if there is no room or no partition. */
bool native_store_save(const char *json, size_t len);

uint32_t native_store_crc(const char *json, size_t len);

/* True when this device's flash has the partition a scene is kept in. Said on
 * the heartbeat, so the server can tell the owner of a device that has not. */
bool native_store_available(void);
