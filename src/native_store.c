/* Native UI: the scene, kept in flash. See native_store.h. */
#include "native_store.h"

#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_rom_crc.h"

static const char *TAG = "native_store";

#define MAGIC 0x314E5354u /* "TSN1" */

typedef struct { uint32_t magic, len, crc; } header_t;

static const esp_partition_t *partition(void)
{
    return esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "scene");
}

bool native_store_available(void) { return partition() != NULL; }

uint32_t native_store_crc(const char *json, size_t len) { return esp_rom_crc32_le(0, (const uint8_t *)json, len); }

char *native_store_load(uint32_t *crc)
{
    const esp_partition_t *p = partition();
    header_t h;
    if (!p || esp_partition_read(p, 0, &h, sizeof h) != ESP_OK) return NULL;
    if (h.magic != MAGIC || h.len == 0 || h.len > p->size - sizeof h) return NULL;
    char *json = heap_caps_malloc(h.len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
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
