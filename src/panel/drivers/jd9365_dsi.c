/*
 * JD9365 colour LCD on MIPI-DSI: the panel of a lit glass (lit_glass.h), as
 * on the Seeed reTerminal D1001 and the Guition JC8012P4A1 (both ESP32-P4).
 *
 * Four things live here because on these boards they come up together:
 *
 *   - on the D1001, the PCA9535 on the I2C bus that holds the board's power
 *     latch, the panel's power and reset, the backlight's power and the touch
 *     reset (a board without one, EXPANDER_ADDR unset, has its resets on the
 *     chip's own pins: LCD_PIN_RESET, TOUCH_PIN_RESET);
 *   - the panel: the DSI PHY's supply, the bus, the controller's short
 *     set-up, and the frame the chip then clocks out of PSRAM for as long as
 *     the board has power;
 *   - the turn: the panel is made upright, 800 across, and the board lies
 *     down, so every pixel that comes here goes a quarter turn round;
 *   - the touch layer, a GSL3670 (a GSL3680 on the Guition) on a bus of its
 *     own, driven with Seeed's component, which carries the firmware the chip
 *     is given at every start. ESPHome gives both boards that same firmware.
 *
 * Like the other lit drivers it has two faces: a rectangle of RGB565 and a
 * backlight to the native UI, and to the rest of the firmware a panel that
 * takes a whole frame of four bits a pixel, each a place in the palette below.
 *
 * It shows nothing without power: sleep() leaves the picture and the light as
 * they are.
 */
#include "app_config.h"

#if defined(PANEL_DRIVER_JD9365_DSI)

#include <stdlib.h>
#include <string.h>
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/ledc.h"
#include "driver/ppa.h"
#include "esp_attr.h"
#include "esp_cache.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_touch.h"
#include "esp_lcd_touch_gsl3670.h"
#include "esp_ldo_regulator.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "i2c_bus.h"
#include "jd9365_dsi.h"
#include "lit_glass.h"
#if defined(JD9365_SETUP_GUITION_V1)
#include "esp_lcd_panel_io_interface.h"
#include "guition_v1_touch.h"
#endif

static const char *TAG = "jd9365";

#define PW LCD_PANEL_W   /* the panel as it is made */
#define PH LCD_PANEL_H

static esp_lcd_panel_handle_t s_panel;
static SemaphoreHandle_t s_read_out;   /* given each time the panel has read a whole frame out of PSRAM */

/* When the panel last finished reading a frame, and how long a frame takes,
 * measured: where its reading is at any moment follows from the two. */
static volatile int64_t s_read_out_us;
static volatile uint32_t s_refreshes;   /* frames read out since start: the motion lines count new pictures by it */
static volatile int32_t s_frame_us = (int32_t)((int64_t)(LCD_PANEL_H + LCD_VSYNC_PULSE + LCD_VSYNC_BACK + LCD_VSYNC_FRONT) *
                                               (LCD_PANEL_W + LCD_HSYNC_PULSE + LCD_HSYNC_BACK + LCD_HSYNC_FRONT) / LCD_DPI_MHZ);
static IRAM_ATTR bool frame_read(esp_lcd_panel_handle_t panel, esp_lcd_dpi_panel_event_data_t *e, void *ctx)
{
    (void)panel; (void)e; (void)ctx;
    const int64_t now = esp_timer_get_time();
    const int64_t since = now - s_read_out_us;
    if (s_read_out_us && since > s_frame_us / 2 && since < s_frame_us * 3 / 2) s_frame_us = (int32_t)((s_frame_us * 15 + since) / 16);
    s_read_out_us = now;
    s_refreshes++;
    BaseType_t woke = pdFALSE;
    xSemaphoreGiveFromISR(s_read_out, &woke);
    return woke == pdTRUE;
}

uint32_t lit_glass_refreshes(void) { return s_refreshes; }
static uint16_t *s_frame;   /* the frame the chip shows, PW x PH */
static bool s_port, s_up;

/* Two frames end to end, which the panel can read a frame from anywhere along
 * (the esp_lcd patch, TESSERAE_PATCH.md): a page's slide is the panel reading
 * from further along at each step, so a step costs nothing and no frame is
 * half of one step and half of the next (lit_glass_slide_begin). s_frame is
 * one of the two, the one the panel shows when nothing slides. NULL when
 * there was no room: a frame of the driver's own, and slides go as before. */
#define FRAME_PX ((size_t)PW * PH)
static uint16_t *s_strip;

/* Which way round the page goes onto the panel. On the D1001 the panel's
 * first corner is the glass's top right: the page's x, y is the panel's
 * column y in row PH - 1 - x. A board that sets LCD_TURN_CCW has it at the
 * bottom left, the other way round: the page's x, y is the panel's column
 * PW - 1 - y in row x (the Guition JC8012P4A1, seen 2026-12-11). Everything
 * below that places a block of the page on the panel goes through these. */
#if defined(LCD_TURN_CCW)
#define TURN_ANGLE PPA_SRM_ROTATION_ANGLE_270
/* The panel's first row under the page's columns x to x + w - 1, and its
 * first column under the page's rows y to y + h - 1. */
static inline int prow0(int x, int w) { (void)w; return x; }
static inline int pcol0(int y, int h) { return PW - y - h; }
/* Two frames end to end hold the page on the left first: the page's column
 * c of the two side by side is the strip's row c. */
#define STRIP_LEFT 0
#define SCAN_ROW(at) (at)
#else
#define TURN_ANGLE PPA_SRM_ROTATION_ANGLE_90
static inline int prow0(int x, int w) { return PH - x - w; }
static inline int pcol0(int y, int h) { (void)h; return y; }
#define STRIP_LEFT 1
#define SCAN_ROW(at) (PH - (at))
#endif

/* ---------- the expander ---------- */

#if defined(EXPANDER_ADDR)
static i2c_master_dev_handle_t s_expander;
static uint16_t s_pins;

static esp_err_t expander_write(uint8_t reg, uint16_t value)
{
    const uint8_t b[3] = {reg, (uint8_t)value, (uint8_t)(value >> 8)};
    return i2c_master_transmit(s_expander, b, sizeof b, 100);
}

static esp_err_t expander_set(uint16_t mask, bool on)
{
    s_pins = on ? (s_pins | mask) : (s_pins & (uint16_t)~mask);
    return expander_write(0x02, s_pins);
}

/* The power latch first, and the rails the glass needs. Levels are written
 * before the pins are made outputs, so nothing blinks on the way. The pins
 * this does not name (the modem's, the camera's, the amplifier's) are left
 * as they wake: inputs. */
static esp_err_t expander_open(void)
{
    i2c_master_bus_handle_t bus = NULL;
    ESP_RETURN_ON_ERROR(i2c_bus_get(BOARD_I2C_PORT, BOARD_I2C_SDA, BOARD_I2C_SCL, &bus), TAG, "no I2C bus");
    const i2c_device_config_t dev = {.dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = EXPANDER_ADDR, .scl_speed_hz = 100000};
    ESP_RETURN_ON_ERROR(i2c_master_bus_add_device(bus, &dev, &s_expander), TAG, "no expander");
    const uint16_t ours = EXPANDER_POWER_HOLD | EXPANDER_LCD_POWER | EXPANDER_LIGHT_POWER | EXPANDER_LCD_RESET |
                          EXPANDER_TOUCH_RESET | EXPANDER_CHARGE_OFF;
    s_pins = ours & (uint16_t)~EXPANDER_CHARGE_OFF;   /* everything high but the charge switch: the battery charges */
    ESP_RETURN_ON_ERROR(expander_write(0x02, s_pins), TAG, "the expander did not answer");
    return expander_write(0x06, (uint16_t)~ours);
}
#endif /* EXPANDER_ADDR */

/* The panel's reset line, high to run. */
static void panel_reset_line(bool high)
{
#if defined(LCD_PIN_RESET)
    gpio_set_level(LCD_PIN_RESET, high);
#else
    expander_set(EXPANDER_LCD_RESET, high);
#endif
}

#ifndef LCD_BACKLIGHT_HZ
#define LCD_BACKLIGHT_HZ 1000   /* as Seeed's code has it for the D1001 */
#endif

/* ---------- the backlight ---------- */

static int s_light = -1;

void lit_glass_brightness(int percent)
{
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    if (!s_port || percent == s_light) return;
    s_light = percent;
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, (uint32_t)(1023 * percent / 100));
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

/* ---------- the panel ---------- */

#if defined(JD9365_SETUP_GUITION_V1)
#include "guition_jc8012p4a1_v1.h"

static esp_err_t guition_v1_start(esp_lcd_panel_io_handle_t io)
{
    /* The original panel expects a running DPI clock during setup. */
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(s_panel), TAG, "start DPI");
    vTaskDelay(pdMS_TO_TICKS(120));
    for (size_t i = 0; i < sizeof guition_v1_registers / sizeof guition_v1_registers[0]; i++) {
        const uint8_t *pair = guition_v1_registers[i];
        ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(io, pair[0], pair + 1, 1), TAG, "register %u", (unsigned)i);
    }
    /* Match the tail emitted by ESPHome's MIPI driver. Invert off,
     * sleep out and display on are DCS short writes with no data byte. */
    const uint8_t rgb565 = 0x55, madctl = 0;
    ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(io, 0x3A, &rgb565, 1), TAG, "pixel format");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(io, 0x36, &madctl, 1), TAG, "scan direction");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(io, 0x20, NULL, 0), TAG, "inversion off");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(io, 0x11, NULL, 0), TAG, "sleep out");
    vTaskDelay(pdMS_TO_TICKS(20));
    ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(io, 0x29, NULL, 0), TAG, "display on");
    vTaskDelay(pdMS_TO_TICKS(10));
    return ESP_OK;
}
#elif defined(JD9365_SETUP_GUITION_V3)
/* The JD9365's set-up as Guition's own firmware sends it to the later panel
 * of the JC8012P4A1, read out of a unit's factory flash (2026-12-11): the
 * page of commands unlocked, two lanes, then the panel's power, gamma and
 * gate timing, page by page, then out of sleep and the picture on. The same
 * table, command for command, as espcontrol's "V3" definition of the board. */
static const struct { uint8_t cmd, arg; uint16_t wait_ms; } SETUP[] = {
    {0xE0, 0x00, 0}, {0xE1, 0x93, 0}, {0xE2, 0x65, 0}, {0xE3, 0xF8, 0}, {0x80, 0x01, 0}, {0xE0, 0x01, 0},
    {0x00, 0x00, 0}, {0x01, 0x44, 0}, {0x03, 0x10, 0}, {0x04, 0x38, 0}, {0x0C, 0x74, 0}, {0x17, 0x00, 0},
    {0x18, 0xAF, 0}, {0x19, 0x00, 0}, {0x1A, 0x00, 0}, {0x1B, 0xAF, 0}, {0x1C, 0x00, 0}, {0x35, 0x26, 0},
    {0x37, 0x09, 0}, {0x38, 0x04, 0}, {0x39, 0x00, 0}, {0x3A, 0x01, 0}, {0x3C, 0x78, 0}, {0x3D, 0xFF, 0},
    {0x3E, 0xFF, 0}, {0x3F, 0x7F, 0}, {0x40, 0x06, 0}, {0x41, 0xA0, 0}, {0x42, 0x81, 0}, {0x43, 0x1E, 0},
    {0x44, 0x0D, 0}, {0x45, 0x28, 0}, {0x55, 0x02, 0}, {0x57, 0x69, 0}, {0x59, 0x0A, 0}, {0x5A, 0x2A, 0},
    {0x5B, 0x17, 0}, {0x5D, 0x7F, 0}, {0x5E, 0x6B, 0}, {0x5F, 0x5C, 0}, {0x60, 0x50, 0}, {0x61, 0x4C, 0},
    {0x62, 0x3E, 0}, {0x63, 0x41, 0}, {0x64, 0x2B, 0}, {0x65, 0x43, 0}, {0x66, 0x42, 0}, {0x67, 0x43, 0},
    {0x68, 0x62, 0}, {0x69, 0x52, 0}, {0x6A, 0x5A, 0}, {0x6B, 0x4C, 0}, {0x6C, 0x48, 0}, {0x6D, 0x3A, 0},
    {0x6E, 0x28, 0}, {0x6F, 0x10, 0}, {0x70, 0x7F, 0}, {0x71, 0x6B, 0}, {0x72, 0x5C, 0}, {0x73, 0x50, 0},
    {0x74, 0x4C, 0}, {0x75, 0x3E, 0}, {0x76, 0x41, 0}, {0x77, 0x2B, 0}, {0x78, 0x43, 0}, {0x79, 0x42, 0},
    {0x7A, 0x43, 0}, {0x7B, 0x62, 0}, {0x7C, 0x52, 0}, {0x7D, 0x5A, 0}, {0x7E, 0x4C, 0}, {0x7F, 0x48, 0},
    {0x80, 0x3A, 0}, {0x81, 0x28, 0}, {0x82, 0x10, 0}, {0xE0, 0x02, 0}, {0x00, 0x42, 0}, {0x01, 0x42, 0},
    {0x02, 0x40, 0}, {0x03, 0x40, 0}, {0x04, 0x5E, 0}, {0x05, 0x5E, 0}, {0x06, 0x5F, 0}, {0x07, 0x5F, 0},
    {0x08, 0x5F, 0}, {0x09, 0x57, 0}, {0x0A, 0x57, 0}, {0x0B, 0x77, 0}, {0x0C, 0x77, 0}, {0x0D, 0x47, 0},
    {0x0E, 0x47, 0}, {0x0F, 0x45, 0}, {0x10, 0x45, 0}, {0x11, 0x4B, 0}, {0x12, 0x4B, 0}, {0x13, 0x49, 0},
    {0x14, 0x49, 0}, {0x15, 0x5F, 0}, {0x16, 0x41, 0}, {0x17, 0x41, 0}, {0x18, 0x40, 0}, {0x19, 0x40, 0},
    {0x1A, 0x5E, 0}, {0x1B, 0x5E, 0}, {0x1C, 0x5F, 0}, {0x1D, 0x5F, 0}, {0x1E, 0x5F, 0}, {0x1F, 0x57, 0},
    {0x20, 0x57, 0}, {0x21, 0x77, 0}, {0x22, 0x77, 0}, {0x23, 0x46, 0}, {0x24, 0x46, 0}, {0x25, 0x44, 0},
    {0x26, 0x44, 0}, {0x27, 0x4A, 0}, {0x28, 0x4A, 0}, {0x29, 0x48, 0}, {0x2A, 0x48, 0}, {0x2B, 0x5F, 0},
    {0x2C, 0x01, 0}, {0x2D, 0x01, 0}, {0x2E, 0x00, 0}, {0x2F, 0x00, 0}, {0x30, 0x1F, 0}, {0x31, 0x1F, 0},
    {0x32, 0x1E, 0}, {0x33, 0x1E, 0}, {0x34, 0x1F, 0}, {0x35, 0x17, 0}, {0x36, 0x17, 0}, {0x37, 0x37, 0},
    {0x38, 0x37, 0}, {0x39, 0x08, 0}, {0x3A, 0x08, 0}, {0x3B, 0x0A, 0}, {0x3C, 0x0A, 0}, {0x3D, 0x04, 0},
    {0x3E, 0x04, 0}, {0x3F, 0x06, 0}, {0x40, 0x06, 0}, {0x41, 0x1F, 0}, {0x42, 0x02, 0}, {0x43, 0x02, 0},
    {0x44, 0x00, 0}, {0x45, 0x00, 0}, {0x46, 0x1F, 0}, {0x47, 0x1F, 0}, {0x48, 0x1E, 0}, {0x49, 0x1E, 0},
    {0x4A, 0x1F, 0}, {0x4B, 0x17, 0}, {0x4C, 0x17, 0}, {0x4D, 0x37, 0}, {0x4E, 0x37, 0}, {0x4F, 0x09, 0},
    {0x50, 0x09, 0}, {0x51, 0x0B, 0}, {0x52, 0x0B, 0}, {0x53, 0x05, 0}, {0x54, 0x05, 0}, {0x55, 0x07, 0},
    {0x56, 0x07, 0}, {0x57, 0x1F, 0}, {0x58, 0x40, 0}, {0x5B, 0x30, 0}, {0x5C, 0x00, 0}, {0x5D, 0x34, 0},
    {0x5E, 0x05, 0}, {0x5F, 0x02, 0}, {0x63, 0x00, 0}, {0x64, 0x6A, 0}, {0x67, 0x73, 0}, {0x68, 0x07, 0},
    {0x69, 0x08, 0}, {0x6A, 0x6A, 0}, {0x6B, 0x08, 0}, {0x6C, 0x00, 0}, {0x6D, 0x00, 0}, {0x6E, 0x00, 0},
    {0x6F, 0x88, 0}, {0x75, 0xFF, 0}, {0x77, 0xDD, 0}, {0x78, 0x2C, 0}, {0x79, 0x15, 0}, {0x7A, 0x17, 0},
    {0x7D, 0x14, 0}, {0x7E, 0x82, 0}, {0xE0, 0x04, 0}, {0x00, 0x0E, 0}, {0x02, 0xB3, 0}, {0x09, 0x60, 0},
    {0x0E, 0x48, 0}, {0x37, 0x58, 0}, {0x2B, 0x0F, 0}, {0xE0, 0x05, 0}, {0x15, 0x1D, 0}, {0xE0, 0x00, 0},
    {0xE6, 0x02, 0}, {0xE7, 0x0C, 0},
    {0x11, 0x00, 120}, {0x29, 0x00, 20},
};
#else
/* The JD9365's set-up as Seeed sends it: out of sleep, the page of commands
 * unlocked, two lanes, the picture on. The panel's own defaults do the rest. */
static const struct { uint8_t cmd, arg; uint16_t wait_ms; } SETUP[] = {
    {0x11, 0x00, 500}, {0xE0, 0x00, 0}, {0xE1, 0x93, 0}, {0xE2, 0x65, 0},
    {0xE3, 0xF8, 0},   {0x80, 0x01, 0}, {0xE0, 0x00, 0}, {0x29, 0x00, 50},
};
#endif

static esp_err_t jd9365_port_init(void)
{
    if (s_port) return ESP_OK;
#if defined(EXPANDER_ADDR)
    ESP_RETURN_ON_ERROR(expander_open(), TAG, "expander");
#endif
#if defined(LCD_PIN_RESET)
    gpio_set_level(LCD_PIN_RESET, 1);
    const gpio_config_t reset_pin = {.pin_bit_mask = 1ULL << LCD_PIN_RESET, .mode = GPIO_MODE_OUTPUT};
    ESP_RETURN_ON_ERROR(gpio_config(&reset_pin), TAG, "the panel's reset pin");
#endif

    const ledc_timer_config_t timer = {.speed_mode = LEDC_LOW_SPEED_MODE, .duty_resolution = LEDC_TIMER_10_BIT,
                                       .timer_num = LEDC_TIMER_0, .freq_hz = LCD_BACKLIGHT_HZ, .clk_cfg = LEDC_AUTO_CLK};
    ESP_RETURN_ON_ERROR(ledc_timer_config(&timer), TAG, "backlight timer");
    const ledc_channel_config_t channel = {.gpio_num = LCD_PIN_BACKLIGHT, .speed_mode = LEDC_LOW_SPEED_MODE,
                                           .channel = LEDC_CHANNEL_0, .timer_sel = LEDC_TIMER_0, .duty = 0};
    ESP_RETURN_ON_ERROR(ledc_channel_config(&channel), TAG, "backlight");

    static esp_ldo_channel_handle_t phy;
    const esp_ldo_channel_config_t ldo = {.chan_id = LCD_DSI_LDO_CHAN, .voltage_mv = LCD_DSI_LDO_MV};
    ESP_RETURN_ON_ERROR(esp_ldo_acquire_channel(&ldo, &phy), TAG, "the DSI PHY's supply");
    esp_lcd_dsi_bus_handle_t bus = NULL;
    /* The PHY's reference clock is left to esp_lcd, which picks it by the
     * silicon: PLL_F20M on revision 1 (the D1001), the crystal on revision 3
     * (the Guition). Naming MIPI_DSI_PHY_CLK_SRC_DEFAULT, which is PLL_F20M,
     * stopped a revision 3 chip with an assert. */
    const esp_lcd_dsi_bus_config_t bus_config = {.bus_id = 0, .num_data_lanes = LCD_DSI_LANES,
                                                 .lane_bit_rate_mbps = LCD_DSI_LANE_MBPS};
    ESP_RETURN_ON_ERROR(esp_lcd_new_dsi_bus(&bus_config, &bus), TAG, "the DSI bus");
    esp_lcd_panel_io_handle_t io = NULL;
    const esp_lcd_dbi_io_config_t dbi = {.virtual_channel = 0, .lcd_cmd_bits = 8, .lcd_param_bits = 8};
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_dbi(bus, &dbi, &io), TAG, "the command channel");
    const esp_lcd_dpi_panel_config_t dpi = {
        .virtual_channel = 0,
        .dpi_clk_src = MIPI_DSI_DPI_CLK_SRC_DEFAULT,
        .dpi_clock_freq_mhz = LCD_DPI_MHZ,
        .pixel_format = LCD_COLOR_PIXEL_FORMAT_RGB565,
        .num_fbs = 1,
        .video_timing = {.h_size = PW, .v_size = PH,
                         .hsync_back_porch = LCD_HSYNC_BACK, .hsync_pulse_width = LCD_HSYNC_PULSE, .hsync_front_porch = LCD_HSYNC_FRONT,
                         .vsync_back_porch = LCD_VSYNC_BACK, .vsync_pulse_width = LCD_VSYNC_PULSE, .vsync_front_porch = LCD_VSYNC_FRONT},
        .flags.use_dma2d = true,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_dpi(bus, &dpi, &s_panel), TAG, "the picture channel");
    s_strip = heap_caps_aligned_calloc(128, 2, FRAME_PX * 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT | MALLOC_CAP_DMA);
    if (s_strip && esp_lcd_dpi_panel_adopt_frame(s_panel, s_strip, 2 * FRAME_PX * 2) != ESP_OK) {
        free(s_strip);
        s_strip = NULL;
    }
    if (s_strip) esp_cache_msync(s_strip, 2 * FRAME_PX * 2, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
    else ESP_LOGW(TAG, "no room for two frames: a page slides a step at a time");
    s_read_out = xSemaphoreCreateBinary();
    const esp_lcd_dpi_panel_event_callbacks_t told = {.on_refresh_done = frame_read};
    if (s_read_out) esp_lcd_dpi_panel_register_event_callbacks(s_panel, &told, NULL);

    /* The panel's reset: high 5 ms, low 10, high 120. The original Guition
     * panel: high 5, low 5, then high with its clock started before the wait. */
    panel_reset_line(true);
    vTaskDelay(pdMS_TO_TICKS(5));
    panel_reset_line(false);
#if defined(JD9365_SETUP_GUITION_V1)
    vTaskDelay(pdMS_TO_TICKS(5));
    panel_reset_line(true);
    ESP_RETURN_ON_ERROR(guition_v1_start(io), TAG, "Guition V1");
#else
    vTaskDelay(pdMS_TO_TICKS(10));
    panel_reset_line(true);
    vTaskDelay(pdMS_TO_TICKS(120));
    for (size_t i = 0; i < sizeof SETUP / sizeof SETUP[0]; i++) {
        ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(io, SETUP[i].cmd, &SETUP[i].arg, 1), TAG, "set-up command");
        if (SETUP[i].wait_ms) vTaskDelay(pdMS_TO_TICKS(SETUP[i].wait_ms));
    }
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(s_panel), TAG, "the picture did not start");
#endif
    void *frame = NULL;
    ESP_RETURN_ON_ERROR(esp_lcd_dpi_panel_get_frame_buffer(s_panel, 1, &frame), TAG, "no frame");
    s_frame = frame;
    s_port = true;
    return ESP_OK;
}

/* The chip clocks the frame out of PSRAM past its cache: what was written
 * has to be put through before it is seen. Whole rows of the panel. */
static void shown(int row_from, int row_to)
{
    esp_cache_msync(s_frame + (size_t)row_from * PW, (size_t)(row_to - row_from + 1) * PW * 2,
                    ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
}

/* Rows of the page into the frame, a quarter turn round: the page's x, y is
 * the panel's column y in row PH - 1 - x. Both lie in PSRAM, megabytes of
 * it, and a turn walks one of them across its grain whichever way it goes.
 * So it goes a few rows of the page at a time: those rows are read side by
 * side from left to right, and each lands as a short run in a row of the
 * panel, which keeps what is being read and what is being written inside
 * the chip's cache. Taken a whole column at a time it was most of a second
 * for a whole page. */
#define TURN_ROWS 16

/* The chip turns pictures itself (its pixel accelerator), and a block of any
 * size is turned there in a fraction of the time the loop below takes: a
 * whole page in a few milliseconds where the loop takes eighty. It reads the
 * block from where it lies and writes it into the frame past the cache. A
 * small block is quicker by hand, and the loop is still the way when the
 * chip will not have one. */
#define TURN_BY_CHIP_SIDE 64   /* thinner than this either way and the loop has it: quick by hand, and no shape for the accelerator */
static bool turn_by_chip_into(uint16_t *out, int x, int y, int w, int rows, const uint16_t *px, int stride)
{
    static ppa_client_handle_t chip;
    static bool none;
    if (none) return false;
    if (!chip) {
        /* Bursts of 128 bytes: a turn of 1226 x 659 took 41.5 ms where it
         * took 46 in bursts of 64. The panel reads its frame out of the same
         * PSRAM, and longer bursts could leave it short; the DSI bridge's
         * underrun flag stayed clear through a whole bench run of scrolls,
         * slides and cameras with them (11 Dec 2026). */
        const ppa_client_config_t config = {.oper_type = PPA_OPERATION_SRM, .data_burst_length = PPA_DATA_BURST_LENGTH_128};
        if (ppa_register_client(&config, &chip) != ESP_OK) { chip = NULL; none = true; return false; }
    }
    const ppa_srm_oper_config_t job = {
        .in = {.buffer = px, .pic_w = (uint32_t)stride, .pic_h = (uint32_t)rows, .block_w = (uint32_t)w,
               .block_h = (uint32_t)rows, .srm_cm = PPA_SRM_COLOR_MODE_RGB565},
        .out = {.buffer = out, .buffer_size = (uint32_t)PW * PH * 2, .pic_w = PW, .pic_h = PH,
                .block_offset_x = (uint32_t)pcol0(y, rows), .block_offset_y = (uint32_t)prow0(x, w),
                .srm_cm = PPA_SRM_COLOR_MODE_RGB565},
        .rotation_angle = TURN_ANGLE,
        .scale_x = 1.0f,
        .scale_y = 1.0f,
        .mode = PPA_TRANS_MODE_BLOCKING,
    };
    return ppa_do_scale_rotate_mirror(chip, &job) == ESP_OK;
}
static bool turn_by_chip(int x, int y, int w, int rows, const uint16_t *px, int stride)
{
    return turn_by_chip_into(s_frame, x, y, w, rows, px, stride);
}

/* A block of the page made black in the frame, by the accelerator. */
bool lit_glass_black(int x, int y, int w, int h)
{
    static ppa_client_handle_t chip;
    if (w < 1 || h < 1) return true;
    if (!s_up || x < 0 || y < 0 || x + w > EPD_WIDTH || y + h > EPD_HEIGHT) return false;
    if (!chip) {
        const ppa_client_config_t config = {.oper_type = PPA_OPERATION_FILL, .data_burst_length = PPA_DATA_BURST_LENGTH_64};
        if (ppa_register_client(&config, &chip) != ESP_OK) { chip = NULL; return false; }
    }
    const ppa_fill_oper_config_t job = {
        .out = {.buffer = s_frame, .buffer_size = (uint32_t)PW * PH * 2, .pic_w = PW, .pic_h = PH,
                .block_offset_x = (uint32_t)pcol0(y, h), .block_offset_y = (uint32_t)prow0(x, w),
                .fill_cm = PPA_FILL_COLOR_MODE_RGB565},
        .fill_block_w = (uint32_t)h,
        .fill_block_h = (uint32_t)w,
        .fill_color_val = 0,
        .mode = PPA_TRANS_MODE_BLOCKING,
    };
    return ppa_do_fill(chip, &job) == ESP_OK;
}

/* Rows of a camera's frame scaled and turned in one pass of the accelerator,
 * straight into the frame the panel shows: it reads the small picture the
 * chip decoded and writes each pixel of the panel once. Scaling the frame to
 * its place first and then turning that read and wrote the whole place twice
 * more: 68 ms a frame for a 1280 x 720 camera, where this takes 19. */
bool lit_glass_scaled(int x, int y, const uint16_t *px, int w, int from, int rows, int sixteenths)
{
    static ppa_client_handle_t chip;
    static bool none;
    const int ow = w * sixteenths / 16, oh = rows * sixteenths / 16;
    if (none || !s_up || sixteenths < 16 || w < 1 || rows < 1 || from < 0 || x < 0 || y < 0 ||
        x + ow > EPD_WIDTH || y + oh > EPD_HEIGHT)
        return false;
    if (!chip) {
        const ppa_client_config_t config = {.oper_type = PPA_OPERATION_SRM, .data_burst_length = PPA_DATA_BURST_LENGTH_64};
        if (ppa_register_client(&config, &chip) != ESP_OK) { chip = NULL; none = true; return false; }
    }
    const ppa_srm_oper_config_t job = {
        .in = {.buffer = px, .pic_w = (uint32_t)w, .pic_h = (uint32_t)(from + rows), .block_w = (uint32_t)w,
               .block_h = (uint32_t)rows, .block_offset_y = (uint32_t)from, .srm_cm = PPA_SRM_COLOR_MODE_RGB565},
        .out = {.buffer = s_frame, .buffer_size = (uint32_t)PW * PH * 2, .pic_w = PW, .pic_h = PH,
                .block_offset_x = (uint32_t)pcol0(y, oh), .block_offset_y = (uint32_t)prow0(x, ow),
                .srm_cm = PPA_SRM_COLOR_MODE_RGB565},
        .rotation_angle = TURN_ANGLE,
        .scale_x = sixteenths / 16.0f,
        .scale_y = sixteenths / 16.0f,
        .mode = PPA_TRANS_MODE_BLOCKING,
    };
    return ppa_do_scale_rotate_mirror(chip, &job) == ESP_OK;
}

static void turn_by_hand(int x, int y, int w, int rows, const uint16_t *px, int stride)
{
    for (int r0 = 0; r0 < rows; r0 += TURN_ROWS) {
        const int n = rows - r0 < TURN_ROWS ? rows - r0 : TURN_ROWS;
        const uint16_t *from = px + (size_t)r0 * stride;
#if defined(LCD_TURN_CCW)
        /* The page's column x + i is the panel's row x + i, and its row
         * y + r the panel's column PW - 1 - y - r. */
        uint16_t *to = s_frame + (size_t)x * PW + (PW - 1 - y - r0);
        for (int i = 0; i < w; i++, to += PW) {
            const uint16_t *p = from + i;
            for (int r = 0; r < n; r++, p += stride) to[-r] = *p;
        }
#else
        uint16_t *to = s_frame + (size_t)(PH - 1 - x) * PW + y + r0;
        for (int i = 0; i < w; i++, to -= PW) {
            const uint16_t *p = from + i;
            for (int r = 0; r < n; r++, p += stride) to[r] = *p;
        }
#endif
    }
}

/* A large block is turned by the accelerator and the core together, each a
 * share of its columns: the accelerator's in the background while the core
 * does its own. The two meet between two rows of the panel at a cache line's
 * edge, so neither's lines hold the other's pixels. */
#define SPLIT_LEAST_PX 150000
#define SPLIT_LINE 128
/* The accelerator's share of the columns. A list of 1226 x 659 turned in 46
 * ms by the accelerator alone and in about 28 shared 45 to 50 percent. A
 * third share for the other core made it no quicker: by then the copy and
 * the panel's own reading are about all the PSRAM carries (11 Dec 2026).
 * Where the two finish together depends on the PSRAM's speed and the board,
 * so the share settles there by itself (turn_split): this is where it starts. */
#define SPLIT_PCT_LEAST 20
#define SPLIT_PCT_MOST 80
#define SPLIT_WAIT_US 300   /* the core waiting longer than this for the accelerator: it had too much */
static int s_split_pct = 48, s_split_said = 48;
static ppa_client_handle_t s_chip_bg;
static SemaphoreHandle_t s_chip_bg_done;
static bool chip_bg_done(ppa_client_handle_t client, ppa_event_data_t *event, void *user)
{
    (void)client; (void)event; (void)user;
    BaseType_t woke = pdFALSE;
    xSemaphoreGiveFromISR(s_chip_bg_done, &woke);
    return woke == pdTRUE;
}

/* The edge row nearest `edge` at or above it that starts on a cache line. */
static int line_edge(int edge)
{
    for (int i = 0; i < SPLIT_LINE / 32; i++, edge++)
        if (((uintptr_t)(s_frame + (size_t)edge * PW)) % SPLIT_LINE == 0) return edge;
    return -1;
}

static bool turn_split(int x, int y, int w, int rows, const uint16_t *px, int stride)
{
    if (s_split_pct <= 0 || s_split_pct >= 100 || (int64_t)w * rows < SPLIT_LEAST_PX) return false;
    if (!s_chip_bg) {
        static bool none;
        if (none) return false;
        s_chip_bg_done = xSemaphoreCreateBinary();
        const ppa_client_config_t config = {.oper_type = PPA_OPERATION_SRM, .data_burst_length = PPA_DATA_BURST_LENGTH_128};
        const ppa_event_callbacks_t cbs = {.on_trans_done = chip_bg_done};
        if (!s_chip_bg_done || ppa_register_client(&config, &s_chip_bg) != ESP_OK ||
            ppa_client_register_event_callbacks(s_chip_bg, &cbs) != ESP_OK) { none = true; s_chip_bg = NULL; return false; }
    }
    /* The page's columns x .. x + a - 1 to the accelerator: the panel's rows
     * PH - x - a .. PH - 1 - x. The core has the rest. The edge row starts on
     * a whole cache line. */
#if defined(LCD_TURN_CCW)
    /* Here the accelerator's columns are the panel's rows x .. x + a - 1,
     * and the edge row is x + a. */
    const int edge = line_edge(x + w * s_split_pct / 100);
    if (edge < 0) return false;
    const int a = edge - x;
#else
    const int edge = line_edge(PH - x - w * s_split_pct / 100);
    if (edge < 0) return false;
    const int a = PH - x - edge;
#endif
    if (a < TURN_BY_CHIP_SIDE || w - a < 8) return false;
    xSemaphoreTake(s_chip_bg_done, 0);
    const ppa_srm_oper_config_t job = {
        .in = {.buffer = px, .pic_w = (uint32_t)stride, .pic_h = (uint32_t)rows, .block_w = (uint32_t)a,
               .block_h = (uint32_t)rows, .srm_cm = PPA_SRM_COLOR_MODE_RGB565},
        .out = {.buffer = s_frame, .buffer_size = (uint32_t)PW * PH * 2, .pic_w = PW, .pic_h = PH,
                .block_offset_x = (uint32_t)pcol0(y, rows), .block_offset_y = (uint32_t)prow0(x, a),
                .srm_cm = PPA_SRM_COLOR_MODE_RGB565},
        .rotation_angle = TURN_ANGLE,
        .scale_x = 1.0f,
        .scale_y = 1.0f,
        .mode = PPA_TRANS_MODE_NON_BLOCKING,
    };
    if (ppa_do_scale_rotate_mirror(s_chip_bg, &job) != ESP_OK) return false;
    turn_by_hand(x + a, y, w - a, rows, px + a, stride);
    shown(prow0(x + a, w - a), prow0(x + a, w - a) + w - a - 1);
    /* The accelerator done first: it takes a little more next time. The core
     * kept waiting for it: a little less. So the two come to finish together. */
    const int64_t mine_done = esp_timer_get_time();
    const bool chip_first = xSemaphoreTake(s_chip_bg_done, 0) == pdTRUE;
    if (!chip_first && xSemaphoreTake(s_chip_bg_done, pdMS_TO_TICKS(500)) != pdTRUE) ESP_LOGW(TAG, "the accelerator did not finish a turn");
    if (chip_first) { if (s_split_pct < SPLIT_PCT_MOST) s_split_pct++; }
    else if (esp_timer_get_time() - mine_done > SPLIT_WAIT_US && s_split_pct > SPLIT_PCT_LEAST) s_split_pct--;
    if (s_split_pct - s_split_said >= 4 || s_split_said - s_split_pct >= 4) {
        s_split_said = s_split_pct;
        ESP_LOGI(TAG, "turn: the accelerator's share is now %d%%", s_split_pct);
    }
    return true;
}

static void turn(int x, int y, int w, int rows, const uint16_t *px, int stride)
{
    if (!s_up || x < 0 || y < 0 || w < 1 || rows < 1 || x + w > EPD_WIDTH || y + rows > EPD_HEIGHT) return;
    if (w >= TURN_BY_CHIP_SIDE && rows >= TURN_BY_CHIP_SIDE && turn_split(x, y, w, rows, px, stride)) return;
    if (w >= TURN_BY_CHIP_SIDE && rows >= TURN_BY_CHIP_SIDE && turn_by_chip(x, y, w, rows, px, stride)) return;
    turn_by_hand(x, y, w, rows, px, stride);
    shown(prow0(x, w), prow0(x, w) + w - 1);
}

/* ---------- a page's slide, moved by the panel ---------- */

/* In the strip a page's x is the panel's row PH - 1 - x, so the page on the
 * right of the two lies first: [right | left]. The glass showing columns
 * `at` to `at` + 1279 of the two side by side is the panel reading from row
 * PH - at of the strip. The left page is the second frame of the strip and
 * the right the first, so the page on the glass has to be in the right one
 * before a slide begins: where it is not, it is moved across first. Turned
 * the other way (LCD_TURN_CCW) all of it is mirrored: the left page first,
 * the panel reading from row `at` (STRIP_LEFT, SCAN_ROW). */
static int s_slide_at = -1;          /* the step asked last, or -1: no slide */
static uint16_t *s_slide_coming;     /* the frame of the two the coming page is in */
static int s_slide_steps;
static int64_t s_slide_t0;
/* After a slide the page is in the frame the next slide the same way needs
 * the coming page in: it is moved across once the glass is quiet
 * (lit_glass_tidy), so that slide has only the coming page to turn. */
#define TIDY_AFTER_SLIDE_US 400000
#define TIDY_AFTER_TOUCH_MS 300
static uint16_t *s_tidy_to;
static int64_t s_tidy_after_us;
static volatile uint32_t s_touched_ms;

static uint16_t *strip_frame(int which) { return s_strip + (size_t)which * FRAME_PX; }

/* The frame `to` made what the frame `from` holds, by the accelerator, which
 * writes past the cache and reads what was written back to PSRAM. */
static bool copy_by_chip(uint16_t *to, const uint16_t *from)
{
    static ppa_client_handle_t chip;
    if (!chip) {
        const ppa_client_config_t config = {.oper_type = PPA_OPERATION_SRM, .data_burst_length = PPA_DATA_BURST_LENGTH_64};
        if (ppa_register_client(&config, &chip) != ESP_OK) { chip = NULL; return false; }
    }
    const ppa_srm_oper_config_t job = {
        .in = {.buffer = from, .pic_w = PW, .pic_h = PH, .block_w = PW, .block_h = PH, .srm_cm = PPA_SRM_COLOR_MODE_RGB565},
        .out = {.buffer = to, .buffer_size = (uint32_t)FRAME_PX * 2, .pic_w = PW, .pic_h = PH,
                .srm_cm = PPA_SRM_COLOR_MODE_RGB565},
        .rotation_angle = PPA_SRM_ROTATION_ANGLE_0,
        .scale_x = 1.0f,
        .scale_y = 1.0f,
        .mode = PPA_TRANS_MODE_BLOCKING,
    };
    return ppa_do_scale_rotate_mirror(chip, &job) == ESP_OK;
}

/* Where the panel reads from now: wait until the place asked last is taken. */
static void scanout_settle(void)
{
    for (int i = 0; i < 4 && esp_lcd_dpi_panel_scanout_pending(s_panel); i++) lit_glass_wait_frame(25);
}

static void show_frame(uint16_t *frame)
{
    s_frame = frame;
    esp_lcd_dpi_panel_set_scanout(s_panel, frame);
    scanout_settle();
}

bool lit_glass_slide_begin(const uint16_t *coming, int stride, bool forward)
{
    if (!s_up || !s_strip || !coming || stride < EPD_WIDTH) return false;
    const int64_t t0 = esp_timer_get_time();
    s_tidy_to = NULL;
    /* Forward the page on the glass is the left one, the second frame; back,
     * the right one, the first. */
    uint16_t *here = strip_frame(forward ? STRIP_LEFT : 1 - STRIP_LEFT), *there = strip_frame(forward ? 1 - STRIP_LEFT : STRIP_LEFT);
    bool moved = false;
    if (s_frame != here) {
        if (!copy_by_chip(here, s_frame)) return false;
        show_frame(here);
        moved = true;
    }
    const int64_t t1 = esp_timer_get_time();
    if (!turn_by_chip_into(there, 0, 0, EPD_WIDTH, EPD_HEIGHT, coming, stride)) return false;
    s_slide_at = forward ? 0 : EPD_WIDTH;
    s_slide_coming = there;
    s_slide_steps = 0;
    s_slide_t0 = esp_timer_get_time();
    ESP_LOGI(TAG, "slide: ready in %lld ms (%s%lld ms turning the coming page)", (s_slide_t0 - t0) / 1000,
             moved ? "the page moved across first; " : "", (s_slide_t0 - t1) / 1000);
    return true;
}

void lit_glass_slide_step(int at)
{
    if (s_slide_at < 0) return;
    if (at < 0) at = 0;
    if (at > EPD_WIDTH) at = EPD_WIDTH;
    s_slide_at = at;
    s_slide_steps++;
    esp_lcd_dpi_panel_set_scanout(s_panel, s_strip + (size_t)SCAN_ROW(at) * PW);
}

void lit_glass_slide_end(void)
{
    if (s_slide_at < 0) return;
    /* The page that came is whole in its frame of the two, also when the
     * slide went before it was over: that is the frame from now on, and
     * LVGL draws onto it. */
    const int64_t took = (esp_timer_get_time() - s_slide_t0) / 1000;
    show_frame(s_slide_coming);
    ESP_LOGI(TAG, "slide: %d steps in %lld ms", s_slide_steps, took);
    s_slide_at = -1;
    s_tidy_to = strip_frame(s_slide_coming == strip_frame(0) ? 1 : 0);
    s_tidy_after_us = esp_timer_get_time() + TIDY_AFTER_SLIDE_US;
}

void lit_glass_tidy(void)
{
    if (!s_tidy_to || s_slide_at >= 0) return;
    const int64_t now = esp_timer_get_time();
    if (now < s_tidy_after_us || (uint32_t)(now / 1000) - s_touched_ms < TIDY_AFTER_TOUCH_MS) return;
    uint16_t *to = s_tidy_to;
    s_tidy_to = NULL;
    if (to == s_frame || !copy_by_chip(to, s_frame)) return;
    show_frame(to);
    ESP_LOGI(TAG, "slide: the page moved across for the next slide in %lld ms", (esp_timer_get_time() - now) / 1000);
}

/* A change copied while the panel reads the rows it lies in shows half old
 * and half new for a frame. Rather than wait for the end of a frame every
 * time (on average half a frame, 10 ms, a copy), the copy waits only until
 * the reading is clear of its rows for as long as it takes: a small change
 * covers a few hundred of the 1280 rows, so mostly it goes at once. The page's
 * columns x1 to x2 are the panel's rows PH - 1 - x2 to PH - 1 - x1 (x1 to x2
 * turned the other way: prow0). */
#define CLEAR_MARGIN_ROWS 32   /* the reading's lead (the DMA reads ahead) and the timing's slack */
static bool rows_crossed(int64_t at, int64_t copy_us, const int *x1, const int *x2, int n)
{
    const int64_t frame = s_frame_us;
    const int lines = PH + LCD_VSYNC_PULSE + LCD_VSYNC_BACK + LCD_VSYNC_FRONT, blank = lines - PH;
    /* The row being read: blank lines first, then rows 0 to PH - 1; negative is the blank. */
    int64_t since = (at - s_read_out_us) % frame;
    if (since < 0) since += frame;
    const int r0 = (int)(since * lines / frame) - blank;
    const int r1 = r0 + (int)((copy_us * lines + frame - 1) / frame);
    for (int i = 0; i < n; i++) {
        const int first = prow0(x1[i], x2[i] - x1[i] + 1);
        const int a = first - CLEAR_MARGIN_ROWS, b = first + (x2[i] - x1[i]) + CLEAR_MARGIN_ROWS;
        /* The reading sweeps r0 to r1, which may run on into the next frame. */
        if (r0 <= b && r1 >= a) return true;
        if (r1 >= PH && r1 - lines >= a) return true;
    }
    return false;
}

void lit_glass_wait_clear(const int *x1, const int *x2, int n, int64_t copy_us)
{
    if (!s_up || !s_read_out_us || s_slide_at >= 0) { lit_glass_wait_frame(17); return; }
    const int64_t now = esp_timer_get_time();
    int64_t at = now;
    while (at - now < s_frame_us && rows_crossed(at, copy_us, x1, x2, n)) at += 250;
    if (at - now >= s_frame_us) { lit_glass_wait_frame(17); return; }
    if (at - now > 2500) vTaskDelay(pdMS_TO_TICKS((at - now - 1500) / 1000));
    while (esp_timer_get_time() < at) { }
}

void lit_glass_wait_frame(int max_ms)
{
    if (!s_up || !s_read_out) return;
    xSemaphoreTake(s_read_out, 0);   /* one given a while ago says nothing of now */
    xSemaphoreTake(s_read_out, pdMS_TO_TICKS(max_ms));
}

void lit_glass_blit(int x1, int y1, int x2, int y2, const uint8_t *px)
{
    turn(x1, y1, x2 - x1 + 1, y2 - y1 + 1, (const uint16_t *)(uintptr_t)px, x2 - x1 + 1);
}

void lit_glass_rows(int x, int y, int w, int rows, const uint16_t *px, int stride)
{
    /* A camera's rows: a band as wide as the camera and a few dozen rows
     * high is a column of the panel 1280 rows long, which by hand is a cache
     * flush of 2 MB besides the turn. */
    if (s_up && x >= 0 && y >= 0 && x + w <= EPD_WIDTH && y + rows <= EPD_HEIGHT && w >= TURN_BY_CHIP_SIDE && rows >= 8 &&
        (turn_split(x, y, w, rows, px, stride) || turn_by_chip(x, y, w, rows, px, stride)))
        return;
    turn(x, y, w, rows, px, stride);
}

/* The controller set up, the lines running a black frame, the backlight
 * still dark. */
static void jd9365_init(void)
{
    if (s_up || !s_port) return;
    memset(s_frame, 0, (size_t)PW * PH * 2);
    s_up = true;
    shown(0, PH - 1);
}

/* ---------- touch: a GSL3670 on its own bus ---------- */

static esp_lcd_touch_handle_t s_touch;
static bool s_touch_asked;

static esp_err_t touch_reset(void *ctx, bool asserted)
{
    (void)ctx;
#if defined(TOUCH_PIN_RESET)
    return gpio_set_level(TOUCH_PIN_RESET, !asserted);
#else
    return expander_set(EXPANDER_TOUCH_RESET, !asserted);
#endif
}

/* Found once, on the first reading, which is on the touch task: the chip is
 * given its firmware here, and that takes about a second. */
static void touch_find(void)
{
    s_touch_asked = true;
#if defined(TOUCH_PIN_RESET)
    gpio_set_level(TOUCH_PIN_RESET, 1);
    const gpio_config_t reset_pin = {.pin_bit_mask = 1ULL << TOUCH_PIN_RESET, .mode = GPIO_MODE_OUTPUT};
    if (gpio_config(&reset_pin) != ESP_OK) return;
#endif
    i2c_master_bus_handle_t bus = NULL;
    if (i2c_bus_get(TOUCH_I2C_PORT, TOUCH_I2C_SDA, TOUCH_I2C_SCL, &bus) != ESP_OK) return;
    esp_lcd_panel_io_handle_t io = NULL;
    esp_lcd_panel_io_i2c_config_t io_config = ESP_LCD_TOUCH_IO_I2C_GSL3670_CONFIG();
    io_config.scl_speed_hz = 400000;
    if (esp_lcd_new_panel_io_i2c(bus, &io_config, &io) != ESP_OK) return;
    static gsl3670_io_config_t reset = {.set_reset = touch_reset};
#if defined(TOUCH_RAW_X_MAX)
    /* The chip's own answers, turned into the panel's pixels in
     * lit_glass_touch from the board's calibration. */
    const esp_lcd_touch_config_t config = {.x_max = TOUCH_RAW_X_MAX, .y_max = TOUCH_RAW_Y_MAX, .rst_gpio_num = GPIO_NUM_NC,
                                           .int_gpio_num = GPIO_NUM_NC, .driver_data = &reset};
#else
    /* The driver's own turns are Seeed's for this glass: its answers are
     * then the panel's pixels, seen under a finger on the sample. */
    const esp_lcd_touch_config_t config = {.x_max = PW, .y_max = PH, .rst_gpio_num = GPIO_NUM_NC, .int_gpio_num = GPIO_NUM_NC,
                                           .flags = {.swap_xy = 0, .mirror_x = 1, .mirror_y = 1}, .driver_data = &reset};
#endif
    const int64_t t0 = esp_timer_get_time();
#if defined(JD9365_SETUP_GUITION_V1)
    const esp_err_t err = guition_touch_open(io, &config, &s_touch);
    if (err != ESP_OK) esp_lcd_panel_io_del(io);
#else
    const esp_err_t err = esp_lcd_touch_new_i2c_gsl3670(io, &config, &s_touch);
#endif
    if (err != ESP_OK) { s_touch = NULL; ESP_LOGW(TAG, "no touch layer: %s", esp_err_to_name(err)); return; }
    ESP_LOGI(TAG, "touch: GSL3670, ready in %lld ms", (esp_timer_get_time() - t0) / 1000);
}

bool lit_glass_touch(int *x, int *y)
{
    if (!s_port) return false;
    if (!s_touch_asked) touch_find();
    if (!s_touch) return false;
    esp_lcd_touch_read_data(s_touch);
    uint16_t px[1], py[1], strength[1];
    uint8_t count = 0;
    if (!esp_lcd_touch_get_coordinates(s_touch, px, py, strength, &count, 1) || !count) return false;
#if defined(TOUCH_RAW_X_MAX)
    {
        /* The chip's reading to the panel's pixels: its edges are the board's
         * calibration, and a reading past them is the glass's edge. */
        const int rx = px[0], ry = py[0];
        int cx = (rx - TOUCH_RAW_X_MIN) * PW / (TOUCH_RAW_X_MAX - TOUCH_RAW_X_MIN);
        int cy = (ry - TOUCH_RAW_Y_MIN) * PH / (TOUCH_RAW_Y_MAX - TOUCH_RAW_Y_MIN);
        cx = cx < 0 ? 0 : cx >= PW ? PW - 1 : cx;
        cy = cy < 0 ? 0 : cy >= PH ? PH - 1 : cy;
#if defined(TOUCH_MIRROR_X)
        cx = PW - 1 - cx;
#endif
#if defined(TOUCH_MIRROR_Y)
        cy = PH - 1 - cy;
#endif
#if defined(EPD_SELFTEST)
        ESP_LOGI(TAG, "touch raw=(%d,%d) -> panel=(%d,%d)", rx, ry, cx, cy);
#endif
        px[0] = (uint16_t)cx;
        py[0] = (uint16_t)cy;
    }
#endif
    if (px[0] >= PW || py[0] >= PH) return false;
    s_touched_ms = (uint32_t)(esp_timer_get_time() / 1000);
#if defined(LCD_TURN_CCW)
    *x = py[0];
    *y = PW - 1 - px[0];
#else
    *x = PH - 1 - py[0];
    *y = px[0];
#endif
    return true;
}

bool lit_glass_init(void)
{
    if (jd9365_port_init() != ESP_OK) return false;
    jd9365_init();
    return s_up;
}

/* ---------- the frame path's face ---------- */

#define BAND_ROWS 20   /* a whole frame goes in this many rows of the page at a time */

/* A whole frame, each row's colour from `row`, a band at a time. */
typedef void (*row_fn_t)(int y, uint16_t *out, const void *ctx);

static void paint(row_fn_t row, const void *ctx)
{
    jd9365_init();
    if (!s_up) return;
    uint16_t *band = heap_caps_malloc((size_t)EPD_WIDTH * BAND_ROWS * 2, MALLOC_CAP_DEFAULT);
    if (!band) { ESP_LOGE(TAG, "no memory for a band of the picture"); return; }
    for (int y = 0; y < EPD_HEIGHT; y += BAND_ROWS) {
        int rows = EPD_HEIGHT - y < BAND_ROWS ? EPD_HEIGHT - y : BAND_ROWS;
        for (int r = 0; r < rows; r++) row(y + r, band + (size_t)r * EPD_WIDTH, ctx);
        turn(0, y, EPD_WIDTH, rows, band, EPD_WIDTH);
    }
    free(band);
    lit_glass_brightness(100);
}

/* What a frame's four bits name, as RGB565: ink #1C1B19, paper #FFFDF8 and
 * red #D0493C are the mark's colours. The same table as the other lit
 * drivers'. */
static const uint16_t PALETTE[16] = {
    0x18C3, 0xFFFF, 0xD247, 0x07E0, 0x001F, 0xFFE0, 0xF81F, 0x07FF,
    0x8410, 0xC618, 0x4208, 0xFC00, 0x0400, 0x0010, 0x8000, 0x0000,
};

static void row_frame(int y, uint16_t *out, const void *ctx)
{
    const uint8_t *src = (const uint8_t *)ctx + (size_t)y * (EPD_WIDTH / 2);
    for (int x = 0; x < EPD_WIDTH; x++) *out++ = PALETTE[(x & 1) ? src[x >> 1] & 0x0F : src[x >> 1] >> 4];
}
static void row_fill(int y, uint16_t *out, const void *ctx)
{
    (void)y;
    const uint16_t c = *(const uint16_t *)ctx;
    for (int x = 0; x < EPD_WIDTH; x++) *out++ = c;
}
static void row_bars(int y, uint16_t *out, const void *ctx)
{
    (void)y; (void)ctx;
    static const uint16_t bars[] = {0xF800, 0x07E0, 0x001F, 0xFFE0, 0xF81F, 0x07FF, 0xFFFF, 0x0000};
    for (int x = 0; x < EPD_WIDTH; x++) *out++ = bars[x * 8 / EPD_WIDTH];
}
static void row_sweep(int y, uint16_t *out, const void *ctx)
{
    (void)ctx;
    for (int x = 0; x < EPD_WIDTH; x++) {
        int level = x * 32 / EPD_WIDTH, band = y * 4 / EPD_HEIGHT;
        *out++ = band == 0 ? (uint16_t)(level << 11) : band == 1 ? (uint16_t)(level << 6) : band == 2 ? (uint16_t)level
                            : (uint16_t)((level << 11) | (level << 6) | level);
    }
}

static void jd9365_display(const uint8_t *image) { paint(row_frame, image); }
static void jd9365_clear(uint8_t color)
{
    const uint16_t c = PALETTE[color & 0x0F];
    paint(row_fill, &c);
}
static void jd9365_show_color_bars(void) { paint(row_bars, NULL); }
static void jd9365_show_palette_sweep(void) { paint(row_sweep, NULL); }
static void jd9365_sleep(void) {}

const epd_driver_t jd9365_dsi_driver = {
    .info = {
        .name      = "LCD JD9365 (1280x800, colour; frames in a 16-colour palette)",
        .width     = EPD_WIDTH,
        .height    = EPD_HEIGHT,
        .bpp       = 4,
        .buf_bytes = EPD_BUF_BYTES,
        .grayscale = false,
    },
    .port_init          = jd9365_port_init,
    .init               = jd9365_init,
    .clear              = jd9365_clear,
    .display            = jd9365_display,
    .display_gray       = NULL,
    .show_color_bars    = jd9365_show_color_bars,
    .show_palette_sweep = jd9365_show_palette_sweep,
    .sleep              = jd9365_sleep,
    .display_partial    = NULL,
};

#endif /* PANEL_DRIVER_JD9365_DSI */
