/* Host test. Simulate the synchronous register calls made by the pinned
 * touch component, including its non-NULL output on error. */
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef int esp_err_t;
enum { ESP_OK, ESP_ERR_TIMEOUT, ESP_FAIL, ESP_ERR_NO_MEM };
typedef struct io esp_lcd_panel_io_t, *esp_lcd_panel_io_handle_t;
typedef void *esp_lcd_touch_handle_t;
typedef int esp_lcd_touch_config_t;
struct io {
    int (*rx_param)(struct io *, int, void *, size_t);
    int (*tx_param)(struct io *, int, const void *, size_t);
};
static struct io bus;
static unsigned reads, resets, elapsed, ready_on;
static int failure;
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define pdMS_TO_TICKS(ms) (ms)
static void vTaskDelay(unsigned ms) { elapsed += ms; }
static int esp_lcd_panel_io_rx_param(struct io *p, int cmd, void *dst, size_t size)
{
    assert(p == &bus);
    reads++;
    if (cmd != 0xb0 || size != 4) return ESP_FAIL;
    if (failure) return failure;
    memset(dst, 0x5a, size);
    if (reads < ready_on) ((uint8_t *)dst)[3] = 0;
    return ESP_OK;
}
static int esp_lcd_panel_io_tx_param(struct io *p, int cmd, const void *src, size_t size)
{
    assert(p == &bus && cmd == 0x80 && size == 1 && *(const uint8_t *)src == 1);
    return ESP_OK;
}
static int esp_lcd_touch_new_i2c_gsl3670(struct io *p, const int *cfg, void **out)
{
    assert(cfg != NULL);
    ++resets;
    *out = p;
    uint8_t value[4] = {0};
    return p->rx_param(p, 0xb0, value, sizeof value);
}

#include "panel/drivers/guition_v1_touch.h"

static void run(unsigned ready, int error, int expected, unsigned calls, unsigned polls, unsigned ms)
{
    int cfg = 0;
    void *out = NULL;
    reads = resets = elapsed = 0;
    ready_on = ready;
    failure = error;
    assert(guition_touch_open(&bus, &cfg, &out) == expected);
    assert(resets == calls && reads == polls && elapsed == ms);
    assert((out != NULL) == (expected == ESP_OK));
    if (out) {
        struct io *p = out;
        uint8_t sample = 1;
        assert(p->tx_param(p, 0x80, &sample, 1) == ESP_OK);
        assert(p->rx_param(p, 0x80, &sample, 1) == ESP_FAIL);
        assert(p->rx_param(p, 0xb0, &sample, 1) == ESP_FAIL);
        assert(reads == polls + 2 && elapsed == ms);
    }
}

int main(void)
{
    run(1, 0, ESP_OK, 1, 1, 0);
    run(28, 0, ESP_OK, 1, 28, 270);
    run(29, 0, ESP_OK, 2, 29, 370);
    run(57, 0, ESP_ERR_TIMEOUT, 2, 56, 640);
    run(1, ESP_FAIL, ESP_FAIL, 2, 2, 100);
    run(1, ESP_ERR_NO_MEM, ESP_ERR_NO_MEM, 1, 1, 0);
    puts("Guition V1 touch startup checks passed");
    return 0;
}
