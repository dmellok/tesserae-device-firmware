/*
 * ST7789-class colour LCD on SPI: the panel of a lit glass (lit_glass.h).
 *
 * Two faces. To the native UI it is a rectangle of RGB565 to paint and a
 * backlight. To the rest of the firmware it is a panel driver like any other,
 * taking a whole frame of four bits a pixel, each a place in the palette
 * below, so the setup screens and messages are drawn as on paper and come out
 * in the mark's own ink, paper and red.
 *
 * Unlike paper it shows nothing without power: sleep() leaves the picture and
 * the backlight as they are, and a deep sleep puts the glass out.
 */
#include "app_config.h"

#if defined(PANEL_DRIVER_ST7789_LCD)

#include <stdlib.h>
#include <string.h>
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "lit_glass.h"
#include "st7789_lcd.h"

static const char *TAG = "st7789";

#define BAND_ROWS 20   /* a whole frame goes out this many rows at a time */

static esp_lcd_panel_handle_t s_panel;
static SemaphoreHandle_t s_sent;
static bool s_port, s_up;

static bool on_sent(esp_lcd_panel_io_handle_t io, esp_lcd_panel_io_event_data_t *e, void *ctx)
{
    (void)io; (void)e; (void)ctx;
    BaseType_t woke = pdFALSE;
    xSemaphoreGiveFromISR(s_sent, &woke);
    return woke == pdTRUE;
}

static esp_err_t st7789_port_init(void)
{
    if (s_port) return ESP_OK;
    s_sent = xSemaphoreCreateBinary();
    if (!s_sent) return ESP_ERR_NO_MEM;

    ledc_timer_config_t timer = {.speed_mode = LEDC_LOW_SPEED_MODE, .duty_resolution = LEDC_TIMER_8_BIT,
                                 .timer_num = LEDC_TIMER_0, .freq_hz = 5000, .clk_cfg = LEDC_AUTO_CLK};
    ESP_RETURN_ON_ERROR(ledc_timer_config(&timer), TAG, "backlight timer");
    ledc_channel_config_t channel = {.gpio_num = LCD_PIN_BL, .speed_mode = LEDC_LOW_SPEED_MODE,
                                     .channel = LEDC_CHANNEL_0, .timer_sel = LEDC_TIMER_0, .duty = 0};
    ESP_RETURN_ON_ERROR(ledc_channel_config(&channel), TAG, "backlight channel");

    spi_bus_config_t bus = {.sclk_io_num = LCD_PIN_SCLK, .mosi_io_num = LCD_PIN_MOSI, .miso_io_num = -1,
                            .quadwp_io_num = -1, .quadhd_io_num = -1,
                            .max_transfer_sz = EPD_WIDTH * 40 * 2};
    ESP_RETURN_ON_ERROR(spi_bus_initialize(LCD_SPI_HOST, &bus, SPI_DMA_CH_AUTO), TAG, "spi bus");

    esp_lcd_panel_io_handle_t io;
    esp_lcd_panel_io_spi_config_t io_cfg = {.cs_gpio_num = LCD_PIN_CS, .dc_gpio_num = LCD_PIN_DC, .spi_mode = 0,
                                            .pclk_hz = LCD_SPI_HZ, .trans_queue_depth = 4, .lcd_cmd_bits = 8,
                                            .lcd_param_bits = 8, .on_color_trans_done = on_sent};
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_SPI_HOST, &io_cfg, &io), TAG, "panel io");
    esp_lcd_panel_dev_config_t dev = {.reset_gpio_num = -1,   /* tied to the module's EN */
                                      .rgb_ele_order = LCD_BGR ? LCD_RGB_ELEMENT_ORDER_BGR : LCD_RGB_ELEMENT_ORDER_RGB,
                                      .bits_per_pixel = 16};
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_st7789(io, &dev, &s_panel), TAG, "panel");
    s_port = true;
    return ESP_OK;
}

void lit_glass_brightness(int percent)
{
    if (!s_port) return;
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, (uint32_t)percent * 255 / 100);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

void lit_glass_blit(int x1, int y1, int x2, int y2, const uint8_t *px)
{
    if (esp_lcd_panel_draw_bitmap(s_panel, x1, y1, x2 + 1, y2 + 1, px) == ESP_OK)
        xSemaphoreTake(s_sent, pdMS_TO_TICKS(1000));
}

/* The controller out of reset and showing, the backlight still dark: what is
 * in its memory after a reset is noise, and the first picture covers it. */
static void st7789_init(void)
{
    if (s_up || !s_port) return;
    esp_lcd_panel_reset(s_panel);
    esp_lcd_panel_init(s_panel);
    esp_lcd_panel_invert_color(s_panel, LCD_INVERT);
    esp_lcd_panel_swap_xy(s_panel, LCD_SWAP_XY);
    esp_lcd_panel_mirror(s_panel, LCD_MIRROR_X, LCD_MIRROR_Y);
    esp_lcd_panel_disp_on_off(s_panel, true);
    s_up = true;
}

bool lit_glass_init(void)
{
    if (st7789_port_init() != ESP_OK) return false;
    st7789_init();
    return true;
}

/* A whole frame, each row's colour from `row_px`, a band at a time. */
typedef void (*row_fn_t)(int y, uint8_t *out, const void *ctx);

static void paint(row_fn_t row, const void *ctx)
{
    uint8_t *band = heap_caps_malloc((size_t)EPD_WIDTH * BAND_ROWS * 2, MALLOC_CAP_DMA);
    if (!band) { ESP_LOGE(TAG, "no memory for a band of the picture"); return; }
    for (int y = 0; y < EPD_HEIGHT; y += BAND_ROWS) {
        int rows = EPD_HEIGHT - y < BAND_ROWS ? EPD_HEIGHT - y : BAND_ROWS;
        for (int r = 0; r < rows; r++) row(y + r, band + (size_t)r * EPD_WIDTH * 2, ctx);
        lit_glass_blit(0, y, EPD_WIDTH - 1, y + rows - 1, band);
    }
    free(band);
    lit_glass_brightness(100);
}

/* What a frame's four bits name, as RGB565: ink #1C1B19, paper #FFFDF8 and
 * red #D0493C are the mark's colours (the server's static/brand/icon.svg).
 * The rest are plain colours for whoever draws a frame with them. */
static const uint16_t PALETTE[16] = {
    0x18C3, 0xFFFF, 0xD247, 0x07E0, 0x001F, 0xFFE0, 0xF81F, 0x07FF,
    0x8410, 0xC618, 0x4208, 0xFC00, 0x0400, 0x0010, 0x8000, 0x0000,
};

static void row_frame(int y, uint8_t *out, const void *ctx)
{
    const uint8_t *src = (const uint8_t *)ctx + (size_t)y * (EPD_WIDTH / 2);
    for (int x = 0; x < EPD_WIDTH; x++) {
        const uint16_t c = PALETTE[(x & 1) ? src[x >> 1] & 0x0F : src[x >> 1] >> 4];
        *out++ = (uint8_t)(c >> 8); *out++ = (uint8_t)c;
    }
}
static void row_fill(int y, uint8_t *out, const void *ctx)
{
    (void)y;
    uint16_t c = *(const uint16_t *)ctx;
    for (int x = 0; x < EPD_WIDTH; x++) { *out++ = (uint8_t)(c >> 8); *out++ = (uint8_t)c; }
}
static void row_bars(int y, uint8_t *out, const void *ctx)
{
    (void)y; (void)ctx;
    static const uint16_t bars[] = {0xF800, 0x07E0, 0x001F, 0xFFE0, 0xF81F, 0x07FF, 0xFFFF, 0x0000};
    for (int x = 0; x < EPD_WIDTH; x++) {
        uint16_t c = bars[x * 8 / EPD_WIDTH];
        *out++ = (uint8_t)(c >> 8); *out++ = (uint8_t)c;
    }
}
static void row_sweep(int y, uint8_t *out, const void *ctx)
{
    (void)ctx;
    for (int x = 0; x < EPD_WIDTH; x++) {
        int level = x * 32 / EPD_WIDTH, band = y * 4 / EPD_HEIGHT;
        uint16_t c = band == 0 ? (uint16_t)(level << 11) : band == 1 ? (uint16_t)(level << 6) : band == 2 ? (uint16_t)level
                                : (uint16_t)((level << 11) | (level << 6) | level);
        *out++ = (uint8_t)(c >> 8); *out++ = (uint8_t)c;
    }
}

static void st7789_display(const uint8_t *image) { st7789_init(); paint(row_frame, image); }
static void st7789_clear(uint8_t color)
{
    uint16_t c = PALETTE[color & 0x0F];
    st7789_init();
    paint(row_fill, &c);
}
static void st7789_show_color_bars(void) { st7789_init(); paint(row_bars, NULL); }
static void st7789_show_palette_sweep(void) { st7789_init(); paint(row_sweep, NULL); }
static void st7789_sleep(void) {}

const epd_driver_t st7789_lcd_driver = {
    .info = {
        .name      = "LCD ST7789 (320x240, colour; frames in a 16-colour palette)",
        .width     = EPD_WIDTH,
        .height    = EPD_HEIGHT,
        .bpp       = 4,
        .buf_bytes = EPD_BUF_BYTES,
        .grayscale = false,
    },
    .port_init          = st7789_port_init,
    .init               = st7789_init,
    .clear              = st7789_clear,
    .display            = st7789_display,
    .display_gray       = NULL,
    .show_color_bars    = st7789_show_color_bars,
    .show_palette_sweep = st7789_show_palette_sweep,
    .sleep              = st7789_sleep,
    .display_partial    = NULL,
};

#endif /* PANEL_DRIVER_ST7789_LCD */
