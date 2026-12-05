/* Native UI: the scene, kept in flash. See native_store.h. */
#include "native_store.h"

#include <stdlib.h>
#include <string.h>

#include "esp_flash.h"
#include "app_config.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_rom_crc.h"

static const char *TAG = "native_store";

#define MAGIC 0x314E5354u /* "TSN1" */

typedef struct { uint32_t magic, len, crc; } header_t;

/* Where the scene is kept when the table does not say: the place
 * partitions_native.csv gives it, straight after the stock table's last entry. */
#define SCENE_OFFSET 0x830000u
#define SCENE_SIZE 0x40000u
#define SCENE_SUBTYPE 0x40

/* The table's own "scene" partition; or, on a device that took this firmware
 * over the air and so kept the stock table, the same stretch of flash claimed
 * now. An update cannot rewrite the table, but nothing in the stock table
 * reaches this far, so the room is there to be used. It is claimed only when
 * the chip is large enough and no partition of the table touches it. */
static const esp_partition_t *partition(void)
{
    static const esp_partition_t *found;
    static bool looked;
    if (looked) return found;
    looked = true;
    found = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "scene");
    if (found) return found;

    uint32_t chip_bytes = 0;
    if (esp_flash_get_size(esp_flash_default_chip, &chip_bytes) != ESP_OK || chip_bytes < SCENE_OFFSET + SCENE_SIZE) {
        ESP_LOGW(TAG, "no scene partition, and the flash is too small to claim one: scenes are not kept");
        return NULL;
    }
    esp_partition_iterator_t it = esp_partition_find(ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, NULL);
    for (; it; it = esp_partition_next(it)) {
        const esp_partition_t *p = esp_partition_get(it);
        if (p->flash_chip == esp_flash_default_chip && p->address < SCENE_OFFSET + SCENE_SIZE &&
            p->address + p->size > SCENE_OFFSET) {
            ESP_LOGW(TAG, "no scene partition, and \"%s\" is where one would go: scenes are not kept", p->label);
            esp_partition_iterator_release(it);
            return NULL;
        }
    }
    const esp_err_t err = esp_partition_register_external(esp_flash_default_chip, SCENE_OFFSET, SCENE_SIZE, "scene",
                                                          ESP_PARTITION_TYPE_DATA, SCENE_SUBTYPE, &found);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "could not claim room for the scene: %s", esp_err_to_name(err));
        found = NULL;
    } else {
        ESP_LOGI(TAG, "the table has no scene partition: claimed 0x%x at 0x%x for it", (unsigned)SCENE_SIZE,
                 (unsigned)SCENE_OFFSET);
    }
    return found;
}

bool native_store_available(void) { return partition() != NULL; }

uint32_t native_store_crc(const char *json, size_t len) { return esp_rom_crc32_le(0, (const uint8_t *)json, len); }

char *native_store_load(uint32_t *crc)
{
    const esp_partition_t *p = partition();
    header_t h;
    if (!p || esp_partition_read(p, 0, &h, sizeof h) != ESP_OK) return NULL;
    if (h.magic != MAGIC || h.len == 0 || h.len > p->size - sizeof h) return NULL;
    char *json = heap_caps_malloc(h.len + 1, TESSERAE_FB_CAPS);
    if (!json) return NULL;
    if (esp_partition_read(p, sizeof h, json, h.len) != ESP_OK || native_store_crc(json, h.len) != h.crc) {
        ESP_LOGW(TAG, "the kept scene does not check out; ignored");
        free(json);
        return NULL;
    }
    json[h.len] = '\0';
    if (crc) *crc = h.crc;
    return json;
}

bool native_store_save(const char *json, size_t len)
{
    const esp_partition_t *p = partition();
    if (!p) return false;
    if (len + sizeof(header_t) > p->size) {
        ESP_LOGW(TAG, "scene of %u bytes does not fit the %u kept for it", (unsigned)len, (unsigned)p->size);
        return false;
    }
    const header_t h = {.magic = MAGIC, .len = (uint32_t)len, .crc = native_store_crc(json, len)};
    const size_t sector = 4096, span = ((len + sizeof h + sector - 1) / sector) * sector;
    if (esp_partition_erase_range(p, 0, span) != ESP_OK) return false;
    /* The text first and the header last: a write cut short leaves no header,
     * and so no scene, rather than half of one. */
    if (esp_partition_write(p, sizeof h, json, len) != ESP_OK) return false;
    if (esp_partition_write(p, 0, &h, sizeof h) != ESP_OK) return false;
    ESP_LOGI(TAG, "kept a scene of %u bytes", (unsigned)len);
    return true;
}
