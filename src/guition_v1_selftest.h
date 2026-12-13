/* USB display/touch test for the original JC8012P4A1. Entered before
 * settings, pairing and the network, including on an already configured unit. */
#pragma once
#include <stdlib.h>
#include "epd_driver.h"
#include "lit_glass.h"
#include "esp_chip_info.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#ifdef GUITION_C6_LINK_TEST
#include "esp_event.h"
#include "esp_hosted.h"
#include "esp_netif.h"

/* Query the running C6 over SDIO without applying any network settings.
 * The screen remains usable if the link takes time to come up. */
static void guition_link_test(void *arg)
{
    (void)arg;
    const char *tag = "guition-v1";
    esp_err_t err = esp_netif_init();
    if (err == ESP_OK) err = esp_event_loop_create_default();
    if (err == ESP_OK) err = esp_hosted_init();
    if (err == ESP_OK) err = esp_hosted_connect_to_slave();
    for (unsigned i = 1; err == ESP_OK && i <= 3; ++i) {
        esp_hosted_coprocessor_fwver_t version = {0};
        err = esp_hosted_get_coprocessor_fwversion(&version);
        if (err != ESP_OK) break;
        if (!(version.major1 || version.minor1 || version.patch1)) {
            err = ESP_ERR_INVALID_RESPONSE;
            break;
        }
        ESP_LOGI(tag, "SDIO reply %u/3 C6 firmware %lu.%lu.%lu", i,
                 (unsigned long)version.major1, (unsigned long)version.minor1,
                 (unsigned long)version.patch1);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    if (err != ESP_OK) ESP_LOGE(tag, "SDIO test failed: %s", esp_err_to_name(err));
    vTaskDelete(NULL);
}
#endif

static const int target_xy[][2] = {
    {56, 56}, {EPD_WIDTH - 57, 56}, {EPD_WIDTH / 2, EPD_HEIGHT / 2},
    {56, EPD_HEIGHT - 57}, {EPD_WIDTH - 57, EPD_HEIGHT - 57}
};
#define TARGET_COUNT (sizeof target_xy / sizeof target_xy[0])
#define TEST_BG 0x0862

/* A ring marks the target even on the darkest end of a ramp. */
static void guition_draw_target(unsigned n, bool hit)
{
    enum { R = 34, SIDE = 2 * R + 1 };
    static uint16_t tile[SIDE * SIDE];
    for (int y = -R; y <= R; ++y) {
        for (int x = -R; x <= R; ++x) {
            int d = x * x + y * y;
            bool ring = d >= 29 * 29 && d <= 33 * 33;
            bool cross = d < 18 * 18 && (abs(x) < 2 || abs(y) < 2);
            bool mark = hit ? d <= 22 * 22 : cross;
            tile[(y + R) * SIDE + x + R] = ring || mark ? (hit ? 0x47F2 : 0xFFFF) : TEST_BG;
        }
    }
    int x = target_xy[n][0], y = target_xy[n][1];
    lit_glass_blit(x - R, y - R, x + R, y + R, (const uint8_t *)tile);
}

static void guition_v1_selftest(void)
{
    const char *tag = "guition-v1";
    esp_chip_info_t chip;
    esp_chip_info(&chip);
    ESP_LOGI(tag, "selftest rev=%u PSRAM=%u %dx%d DPI=%d MHz lane=%d Mbps",
             (unsigned)chip.revision, (unsigned)heap_caps_get_total_size(MALLOC_CAP_SPIRAM),
             EPD_WIDTH, EPD_HEIGHT, LCD_DPI_MHZ, LCD_DSI_LANE_MBPS);
    ESP_ERROR_CHECK(lit_glass_init() ? ESP_OK : ESP_FAIL);
    epd_show_color_bars();
    lit_glass_brightness(50);
    vTaskDelay(pdMS_TO_TICKS(2500));
    epd_show_palette_sweep();
    lit_glass_brightness(50);
    for (unsigned n = 0; n < TARGET_COUNT; n++) guition_draw_target(n, false);

#ifdef GUITION_C6_LINK_TEST
    /* Finish loading the touch controller before resetting the C6. */
    int initial_x, initial_y;
    (void)lit_glass_touch(&initial_x, &initial_y);
    if (xTaskCreate(guition_link_test, "c6-link", 8192, NULL, 4, NULL) != pdPASS)
        ESP_LOGE(tag, "failed to start SDIO test");
#endif

    unsigned hits = 0, releases = 0;
    bool pressed = false;
    int64_t last = esp_timer_get_time();
    uint32_t frames = lit_glass_refreshes();
    for (;;) {
        int x, y;
        bool down = lit_glass_touch(&x, &y);
        if (down && !pressed) {
            ESP_LOGI(tag, "down page=(%d,%d)", x, y);
            for (unsigned n = 0; n < TARGET_COUNT; ++n) {
                int dx = x - target_xy[n][0], dy = y - target_xy[n][1];
                if (dx * dx + dy * dy > 15 * 15) continue;
                hits |= 1u << n;
                guition_draw_target(n, true);
                ESP_LOGI(tag, "target %u delta=(%d,%d)", n + 1, dx, dy);
            }
        } else if (!down && pressed) {
            ESP_LOGI(tag, "up %u", ++releases);
        }
        pressed = down;
        int64_t now = esp_timer_get_time();
        if (now - last >= 3000000) {
            uint32_t count = lit_glass_refreshes();
            ESP_LOGI(tag, "frames=%lu in %lld ms targets=%u/%u releases=%u",
                     (unsigned long)(count - frames), (long long)((now - last) / 1000),
                     (unsigned)__builtin_popcount(hits), (unsigned)TARGET_COUNT, releases);
            frames = count;
            last = now;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}
