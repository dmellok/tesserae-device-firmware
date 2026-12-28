/* The GSL3680 on the original Guition sometimes returns four zeroes at
 * the Seeed driver's single check, 30 ms after loading the touch firmware.
 * Keep the normal I2C handle for every operation. Only the boot marker
 * needs a longer wait. The adapter outlives the driver's stored IO handle. */
#pragma once
#include <stdint.h>
#include <string.h>

typedef struct {
    esp_lcd_panel_io_t base;
    esp_lcd_panel_io_handle_t bus;
} guition_touch_io_t;

static esp_err_t guition_rx(esp_lcd_panel_io_t *io, int cmd, void *dst, size_t size)
{
    guition_touch_io_t *touch = (guition_touch_io_t *)io;
    static const uint8_t ready[] = {0x5a, 0x5a, 0x5a, 0x5a};
    if (cmd != 0xb0 || size != sizeof ready)
        return esp_lcd_panel_io_rx_param(touch->bus, cmd, dst, size);

    /* The driver already waited 30 ms. Check at 10 ms intervals up to
     * 300 ms total. Never turn an invalid marker into a successful read. */
    for (unsigned n = 0; n <= 27; n++) {
        if (n) vTaskDelay(pdMS_TO_TICKS(10));
        esp_err_t err = esp_lcd_panel_io_rx_param(touch->bus, cmd, dst, size);
        if (err != ESP_OK) return err;
        if (memcmp(dst, ready, sizeof ready) == 0) {
            if (n) ESP_LOGI("guition-v1", "touch ready after %u more polls", n);
            return ESP_OK;
        }
    }
    return ESP_ERR_TIMEOUT;
}

static esp_err_t guition_tx(esp_lcd_panel_io_t *io, int cmd, const void *src, size_t size)
{
    guition_touch_io_t *touch = (guition_touch_io_t *)io;
    return esp_lcd_panel_io_tx_param(touch->bus, cmd, src, size);
}

static esp_err_t guition_touch_open(esp_lcd_panel_io_handle_t bus,
                                   const esp_lcd_touch_config_t *config,
                                   esp_lcd_touch_handle_t *out)
{
    static guition_touch_io_t io = {.base = {.rx_param = guition_rx, .tx_param = guition_tx}};
    io.bus = bus;
    for (unsigned attempt = 0; ; attempt++) {
        esp_err_t err = esp_lcd_touch_new_i2c_gsl3670(&io.base, config, out);
        if (err == ESP_OK) return err;
        /* On failure the driver frees its object but still assigns *out. */
        *out = NULL;
        if (attempt || (err != ESP_ERR_TIMEOUT && err != ESP_FAIL)) return err;
        ESP_LOGW("guition-v1", "touch firmware did not start, resetting once");
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}
