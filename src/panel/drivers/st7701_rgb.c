/*
 * A colour LCD on parallel RGB lines: the panel of a lit glass
 * (lit_glass.h). It began as the ST7701 of the Waveshare
 * ESP32-S3-Touch-LCD-4 and keeps that name; the Guition ESP32-S3-4848S040
 * has the same controller, and the Elecrow CrowPanel Advance 7.0 and
 * CrowPanel 7.0 panels that need no set-up at all.
 *
 * Three things live here because on these boards they cannot be told apart:
 *
 *   - the reset lines and the backlight. On the Waveshare a helper chip on
 *     the I2C bus holds them (a CH32V003 or a TCA9554, whichever answers).
 *     The Guition has no reset line to the chip and a backlight on a pin
 *     (LCD_PIN_BL). The CrowPanel Advance has a helper of its own, which
 *     differs by the board's version (HELPER_STC_ADDR). The CrowPanel 7.0
 *     has a backlight on a pin too, and from board version 3.0 a PCA9557
 *     that holds the touch layer's reset (TOUCH_RESET_PCA_ADDR);
 *   - the controller's set-up, sent once over a three-wire serial bus by
 *     toggling the pins (a few hundred bytes a boot is not worth a port),
 *     where the panel wants one (not with LCD_SETUP_NONE);
 *   - the picture itself, which the chip's LCD port clocks out of a frame in
 *     PSRAM for as long as the board has power.
 *
 * Like the ST7789 driver it has two faces: a rectangle of RGB565 and a
 * backlight to the native UI, and to the rest of the firmware a panel that
 * takes a whole frame of four bits a pixel, each a place in the palette below.
 *
 * It shows nothing without power: sleep() leaves the picture and the light as
 * they are, and a deep sleep puts the glass out.
 */
#include "app_config.h"

#if defined(PANEL_DRIVER_ST7701_RGB)

#include <stdlib.h>
#include <string.h>
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#if defined(LCD_PIN_BL)
#include "driver/ledc.h"
#endif
#include "esp_attr.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_rgb.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "i2c_bus.h"
#include "lit_glass.h"
#include "st7701_rgb.h"

static const char *TAG = "st7701";

#define BAND_ROWS 20   /* a whole frame goes in this many rows at a time */

static esp_lcd_panel_handle_t s_panel;
static bool s_port, s_up;
static SemaphoreHandle_t s_read_out;   /* given each time the panel has read a whole frame out of PSRAM */
static volatile uint32_t s_refreshes;

/* With bounce buffers the driver says "vsync" when the last of the frame has
 * been copied out for the lines, which is the moment a change may begin. */
static IRAM_ATTR bool frame_read(esp_lcd_panel_handle_t panel, const esp_lcd_rgb_panel_event_data_t *e, void *ctx)
{
    (void)panel; (void)e; (void)ctx;
    BaseType_t woke = pdFALSE;
    s_refreshes++;
    xSemaphoreGiveFromISR(s_read_out, &woke);
    return woke == pdTRUE;
}

uint32_t lit_glass_refreshes(void) { return s_refreshes; }

void lit_glass_wait_frame(int max_ms)
{
    if (!s_up || !s_read_out) return;
    xSemaphoreTake(s_read_out, 0);   /* one given a while ago says nothing of now */
    xSemaphoreTake(s_read_out, pdMS_TO_TICKS(max_ms));
}

static i2c_master_bus_handle_t s_bus;
static int s_light = -1;   /* what the backlight was last told, 0 to 100 */

/* A touch is turned with the picture unless the board says otherwise. */
#if !defined(TOUCH_ROTATE_180)
#  define TOUCH_ROTATE_180 LCD_ROTATE_180
#endif

#if defined(LCD_PIN_BL)

/* ---------- a backlight on a pin, and no reset line ---------- */

#define BL_DUTY_MAX 1023

static void bl_duty(int percent)
{
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, (uint32_t)(BL_DUTY_MAX * percent / 100));
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

#if defined(TOUCH_RESET_PCA_ADDR)

/* The Elecrow CrowPanel 7.0 from board version 3.0: a PCA9557 on the bus
 * holds the touch layer's reset and its interrupt line. Before the touch
 * layer is spoken to, both are driven low, the reset is let go after 20 ms
 * and the interrupt line is given back 100 ms later: Elecrow's steps and
 * times. Held low through the reset, the interrupt line tells a GT911 to
 * answer at 0x5D. The PCA9557's other pins are driven high, as Elecrow's
 * examples leave them. An older board has no PCA9557 and resets its touch
 * layer with the chip. */
#define PCA_REG_OUTPUT 0x01
#define PCA_REG_CONFIG 0x03   /* a one is an input */

static bool pca_write(i2c_master_dev_handle_t dev, uint8_t reg, uint8_t value)
{
    const uint8_t out[2] = {reg, value};
    for (int attempt = 0; attempt < 3; attempt++) {
        if (i2c_master_transmit(dev, out, sizeof out, 100) == ESP_OK) return true;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    ESP_LOGW(TAG, "the PCA9557 did not take 0x%02x in register %d", value, reg);
    return false;
}

static void touch_reset(void)
{
    static i2c_master_dev_handle_t dev;
    if (!dev) {
        const i2c_device_config_t cfg = {.dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = TOUCH_RESET_PCA_ADDR,
                                         .scl_speed_hz = BOARD_I2C_HZ};
        if (i2c_master_probe(s_bus, TOUCH_RESET_PCA_ADDR, 50) != ESP_OK ||
            i2c_master_bus_add_device(s_bus, &cfg, &dev) != ESP_OK) {
            dev = NULL;
            ESP_LOGW(TAG, "no PCA9557 at 0x%02x: a board before version 3.0, or no touch reset", TOUCH_RESET_PCA_ADDR);
            return;
        }
    }
    const uint8_t rest = (uint8_t)~(TOUCH_RESET_PCA_RST | TOUCH_RESET_PCA_INT);
    /* The levels first, then the pins made outputs, so neither line is
     * driven high on the way. */
    if (!pca_write(dev, PCA_REG_OUTPUT, rest) || !pca_write(dev, PCA_REG_CONFIG, 0x00)) return;
    vTaskDelay(pdMS_TO_TICKS(20));
    pca_write(dev, PCA_REG_OUTPUT, rest | TOUCH_RESET_PCA_RST);
    vTaskDelay(pdMS_TO_TICKS(100));
    pca_write(dev, PCA_REG_CONFIG, TOUCH_RESET_PCA_INT);
    ESP_LOGI(TAG, "touch layer reset through the PCA9557 (board version 3.0 or later)");
}

#endif /* TOUCH_RESET_PCA_ADDR */

/* The light's pin taken, dark. On the Guition there is nothing to reset: the
 * panel and the touch layer come out of reset with the board's power. The
 * CrowPanel 7.0 has a reset for its touch layer (above). */
static void helper_reset(void)
{
#if defined(TOUCH_RESET_PCA_ADDR)
    touch_reset();   /* first: a light that will not start must not cost the touch layer its reset */
#endif
    static bool pwm;
    if (!pwm) {
        const ledc_timer_config_t timer = {.speed_mode = LEDC_LOW_SPEED_MODE, .duty_resolution = LEDC_TIMER_10_BIT,
                                           .timer_num = LEDC_TIMER_0, .freq_hz = LCD_BL_HZ, .clk_cfg = LEDC_AUTO_CLK};
        const ledc_channel_config_t channel = {.gpio_num = LCD_PIN_BL, .speed_mode = LEDC_LOW_SPEED_MODE,
                                               .channel = LEDC_CHANNEL_0, .timer_sel = LEDC_TIMER_0, .duty = 0};
        if (ledc_timer_config(&timer) != ESP_OK || ledc_channel_config(&channel) != ESP_OK) {
            ESP_LOGW(TAG, "the backlight's PWM did not start: the glass stays dark");
            return;
        }
        pwm = true;
    }
    bl_duty(0);
    s_light = 0;
}

void lit_glass_brightness(int percent)
{
    if (!s_port) return;
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    if (percent == s_light) return;
    s_light = percent;
    bl_duty(percent);
}

#elif defined(HELPER_STC_ADDR)

/* ---------- the CrowPanel Advance's helper ---------- */

/* From V1.2 a small microcontroller (STC8H1K28) that takes one byte at a
 * time: a level for the light, or a command. V1.0 has a PCA9557 instead,
 * which can only switch the light. Whichever answers. */
typedef enum { HELPER_NONE, HELPER_STC, HELPER_PCA } helper_t;
static helper_t s_helper;
static i2c_master_dev_handle_t s_helper_dev;
static uint8_t s_pca_out;
static int s_stc_said = -1;   /* the last byte for the light, so a fade does not say it twice */

#define PCA_REG_OUTPUT 0x01
#define PCA_REG_CONFIG 0x03

static bool helper_send(const uint8_t *out, size_t n)
{
    for (int attempt = 0; attempt < 3; attempt++) {
        if (i2c_master_transmit(s_helper_dev, out, n, 100) == ESP_OK) return true;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    ESP_LOGW(TAG, "the helper did not take 0x%02x", out[0]);
    return false;
}
static bool stc_say(uint8_t byte) { return helper_send(&byte, 1); }
static bool pca_write(uint8_t reg, uint8_t value)
{
    const uint8_t out[2] = {reg, value};
    return helper_send(out, sizeof out);
}

static bool helper_open(uint8_t addr)
{
    const i2c_device_config_t cfg = {.dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = addr,
                                     .scl_speed_hz = BOARD_I2C_HZ};
    return i2c_master_probe(s_bus, addr, 50) == ESP_OK && i2c_master_bus_add_device(s_bus, &cfg, &s_helper_dev) == ESP_OK;
}

/* Find the helper and take the touch layer through a reset with the light
 * out. The touch interrupt line is held low meanwhile, which is how a GT911
 * is told to answer at 0x5D. The panel has no reset of its own. */
static void helper_reset(void)
{
    gpio_config_t line = {.pin_bit_mask = 1ULL << TOUCH_PIN_INT, .mode = GPIO_MODE_OUTPUT};
    gpio_config(&line);
    gpio_set_level(TOUCH_PIN_INT, 0);

    /* The microcontroller starts with the board and may not answer at once. */
    for (int attempt = 0; attempt < 10 && s_helper == HELPER_NONE; attempt++) {
        if (helper_open(HELPER_STC_ADDR)) s_helper = HELPER_STC;
        else if (helper_open(HELPER_PCA_ADDR)) s_helper = HELPER_PCA;
        else vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (s_helper == HELPER_STC) {
#if defined(HELPER_STC_STEPS)
        ESP_LOGI(TAG, "helper: STC8H1K28, spoken to as board version 1.2");
#else
        ESP_LOGI(TAG, "helper: STC8H1K28, spoken to as board version 1.3 or later");
#endif
        stc_say(HELPER_STC_OFF);
        s_stc_said = HELPER_STC_OFF;
        /* As Elecrow's Arduino examples do it: ask for the touch layer, hold
         * its interrupt line low, let go, and again until it answers. Theirs
         * goes on for ever; this gives up and leaves a glass without touch. */
        for (int attempt = 0; attempt < 10; attempt++) {
            stc_say(HELPER_STC_TOUCH_ON);
            gpio_set_direction(TOUCH_PIN_INT, GPIO_MODE_OUTPUT);
            gpio_set_level(TOUCH_PIN_INT, 0);
            vTaskDelay(pdMS_TO_TICKS(120));
            gpio_set_direction(TOUCH_PIN_INT, GPIO_MODE_INPUT);
            vTaskDelay(pdMS_TO_TICKS(100));
            if (i2c_master_probe(s_bus, 0x5d, 50) == ESP_OK) break;
        }
    } else if (s_helper == HELPER_PCA) {
        ESP_LOGI(TAG, "helper: PCA9557 (board version 1.0)");
        s_pca_out = 0;   /* light out, touch in reset, the amplifier's lines low */
        pca_write(PCA_REG_OUTPUT, s_pca_out);
        pca_write(PCA_REG_CONFIG,
                  (uint8_t)~(HELPER_PCA_BL_EN | HELPER_PCA_TP_RST | HELPER_PCA_AMP_MUTE | HELPER_PCA_AMP_SHUT));
        vTaskDelay(pdMS_TO_TICKS(20));
        s_pca_out = HELPER_PCA_TP_RST;
        pca_write(PCA_REG_OUTPUT, s_pca_out);
        vTaskDelay(pdMS_TO_TICKS(100));
    } else {
        ESP_LOGW(TAG, "no helper at 0x%02x or 0x%02x: no touch reset, no say over the backlight",
                 HELPER_STC_ADDR, HELPER_PCA_ADDR);
    }
    s_light = 0;
    gpio_set_direction(TOUCH_PIN_INT, GPIO_MODE_INPUT);
}

void lit_glass_brightness(int percent)
{
    if (!s_port) return;
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    if (percent == s_light) return;
    const bool was_dark = s_light <= 0;
    s_light = percent;
    if (s_helper == HELPER_STC) {
#if defined(HELPER_STC_STEPS)
        /* Six steps. Elecrow's readme: full is said first when the light
         * comes on, and then the step wanted. */
        const int say = percent == 0 ? HELPER_STC_OFF : percent > 80 ? HELPER_STC_FULL : 0x06 + (percent - 1) / 20;
        if (say == s_stc_said) return;
        if (was_dark && say != HELPER_STC_FULL) stc_say(HELPER_STC_FULL);
#else
        /* A number that runs backwards: 0 is full, 244 the least, 245 off. */
        (void)was_dark;
        const int say = percent == 0 ? HELPER_STC_OFF : HELPER_STC_LEAST - (percent * HELPER_STC_LEAST + 50) / 100;
        if (say == s_stc_said) return;
#endif
        s_stc_said = say;
        stc_say((uint8_t)say);
    } else if (s_helper == HELPER_PCA) {
        (void)was_dark;
        /* On or off is all this version's helper can say. */
        s_pca_out = percent > 0 ? (s_pca_out | HELPER_PCA_BL_EN) : (s_pca_out & (uint8_t)~HELPER_PCA_BL_EN);
        pca_write(PCA_REG_OUTPUT, s_pca_out);
    }
}

#else

/* ---------- the helper chip ---------- */

typedef enum { HELPER_NONE, HELPER_CH32, HELPER_TCA } helper_t;
static helper_t s_helper;
static i2c_master_dev_handle_t s_helper_dev;
static uint8_t s_tca_out;

#define CH32_REG_DIRECTION 0x02
#define CH32_REG_OUTPUT    0x03
#define CH32_REG_PWM       0x05
#define TCA_REG_OUTPUT     0x01
#define TCA_REG_CONFIG     0x03

static bool helper_write(uint8_t reg, uint8_t value)
{
    const uint8_t out[2] = {reg, value};
    for (int attempt = 0; attempt < 3; attempt++) {
        if (i2c_master_transmit(s_helper_dev, out, sizeof out, 50) == ESP_OK) return true;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    ESP_LOGW(TAG, "the helper chip did not take register 0x%02x", reg);
    return false;
}

static esp_err_t helper_open(uint8_t addr)
{
    const i2c_device_config_t cfg = {.dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = addr,
                                     .scl_speed_hz = BOARD_I2C_HZ};
    return i2c_master_bus_add_device(s_bus, &cfg, &s_helper_dev);
}

/* Find the helper, and take the panel and the touch layer through a reset
 * with the light out. The touch interrupt line is held low meanwhile, which
 * is how a GT911 is told to answer at 0x5D. */
static void helper_reset(void)
{
    gpio_config_t line = {.pin_bit_mask = 1ULL << TOUCH_PIN_INT, .mode = GPIO_MODE_OUTPUT};
    gpio_config(&line);
    gpio_set_level(TOUCH_PIN_INT, 0);

    if (i2c_master_probe(s_bus, HELPER_CH32_ADDR, 50) == ESP_OK && helper_open(HELPER_CH32_ADDR) == ESP_OK) {
        s_helper = HELPER_CH32;
        ESP_LOGI(TAG, "helper chip: CH32V003 (board revision 4)");
        helper_write(CH32_REG_PWM, HELPER_CH32_PWM_INVERT ? 255 : 0);
        helper_write(CH32_REG_DIRECTION, 0x7f);   /* all out but the clock's interrupt */
        helper_write(CH32_REG_OUTPUT, HELPER_CH32_SYS_EN);
        vTaskDelay(pdMS_TO_TICKS(200));
        helper_write(CH32_REG_OUTPUT, HELPER_CH32_SYS_EN | HELPER_CH32_LCD_RST | HELPER_CH32_TP_RST);
    } else if (i2c_master_probe(s_bus, HELPER_TCA_ADDR, 50) == ESP_OK && helper_open(HELPER_TCA_ADDR) == ESP_OK) {
        s_helper = HELPER_TCA;
        ESP_LOGI(TAG, "helper chip: TCA9554 (board revision 2 or 3)");
        s_tca_out = 0;
        helper_write(TCA_REG_OUTPUT, s_tca_out);
        helper_write(TCA_REG_CONFIG,
                     (uint8_t)~(HELPER_TCA_TP_RST | HELPER_TCA_BL_EN | HELPER_TCA_LCD_RST | HELPER_TCA_BUZZER));
        vTaskDelay(pdMS_TO_TICKS(200));
        s_tca_out = HELPER_TCA_TP_RST | HELPER_TCA_LCD_RST;
        helper_write(TCA_REG_OUTPUT, s_tca_out);
    } else {
        ESP_LOGW(TAG, "no helper chip at 0x%02x or 0x%02x: no reset, no say over the backlight",
                 HELPER_CH32_ADDR, HELPER_TCA_ADDR);
    }
    s_light = 0;
    vTaskDelay(pdMS_TO_TICKS(200));
    gpio_set_direction(TOUCH_PIN_INT, GPIO_MODE_INPUT);
}

void lit_glass_brightness(int percent)
{
    if (!s_port) return;
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    if (percent == s_light) return;
    s_light = percent;
    if (s_helper == HELPER_CH32) {
        int duty = (percent * 255 + 50) / 100;
        if (HELPER_CH32_PWM_INVERT) duty = 255 - duty;
        helper_write(CH32_REG_PWM, (uint8_t)duty);
    } else if (s_helper == HELPER_TCA) {
        /* On or off is all this revision's helper can say. */
        s_tca_out = percent > 0 ? (s_tca_out | HELPER_TCA_BL_EN) : (s_tca_out & (uint8_t)~HELPER_TCA_BL_EN);
        helper_write(TCA_REG_OUTPUT, s_tca_out);
    }
}

#endif /* LCD_PIN_BL */

/* ---------- the controller's set-up ---------- */

#if defined(LCD_SETUP_NONE)

/* A panel that takes its picture as it comes. */
static void controller_setup(void) {}

#else

/* One nine-bit word: a zero for a command or a one for its data, then the
 * byte, high bit first, taken on the clock's rise. */
static void word(bool data, uint8_t byte)
{
    uint16_t w = (uint16_t)((data ? 0x100 : 0) | byte);
    for (int bit = 8; bit >= 0; bit--) {
        gpio_set_level(LCD_PIN_SPI_SCL, 0);
        gpio_set_level(LCD_PIN_SPI_SDA, (w >> bit) & 1);
        esp_rom_delay_us(1);
        gpio_set_level(LCD_PIN_SPI_SCL, 1);
        esp_rom_delay_us(1);
    }
    gpio_set_level(LCD_PIN_SPI_SCL, 0);
}

/* The start-up commands for the board's panel. Each: the command, how many
 * bytes follow, milliseconds to wait after. */
#if defined(LCD_SETUP_GUITION_4848S040)
/* The Guition ESP32-S3-4848S040, from ESPHome's tables (st7701s.py and
 * guition.py under esphome/components/mipi_rgb/models): its shared ST7701S
 * commands, then 0xCD 0x00, which sets the controller for sixteen lines.
 * What follows the tables (the page closed, the pixel format, no inversion,
 * out of sleep, display on) is written here the way ESPHome's device page
 * sets this board. Not seen on a unit. */
static const uint8_t SETUP[] = {
    0xFF, 5, 0, 0x77, 0x01, 0x00, 0x00, 0x10,
    0xC0, 2, 0, 0x3B, 0x00,
    0xC1, 2, 0, 0x0D, 0x02,
    0xC2, 2, 0, 0x31, 0x05,
    0xB0, 16, 0, 0x00, 0x11, 0x18, 0x0E, 0x11, 0x06, 0x07, 0x08, 0x07, 0x22, 0x04, 0x12, 0x0F, 0xAA, 0x31, 0x18,
    0xB1, 16, 0, 0x00, 0x11, 0x19, 0x0E, 0x12, 0x07, 0x08, 0x08, 0x08, 0x22, 0x04, 0x11, 0x11, 0xA9, 0x32, 0x18,
    0xFF, 5, 0, 0x77, 0x01, 0x00, 0x00, 0x11,
    0xB0, 1, 0, 0x60,
    0xB1, 1, 0, 0x32,
    0xB2, 1, 0, 0x07,
    0xB3, 1, 0, 0x80,
    0xB5, 1, 0, 0x49,
    0xB7, 1, 0, 0x85,
    0xB8, 1, 0, 0x21,
    0xC1, 1, 0, 0x78,
    0xC2, 1, 20, 0x78,
    0xE0, 3, 0, 0x00, 0x1B, 0x02,
    0xE1, 11, 0, 0x08, 0xA0, 0x00, 0x00, 0x07, 0xA0, 0x00, 0x00, 0x00, 0x44, 0x44,
    0xE2, 12, 0, 0x11, 0x11, 0x44, 0x44, 0xED, 0xA0, 0x00, 0x00, 0xEC, 0xA0, 0x00, 0x00,
    0xE3, 4, 0, 0x00, 0x00, 0x11, 0x11,
    0xE4, 2, 0, 0x44, 0x44,
    0xE5, 16, 0, 0x0A, 0xE9, 0xD8, 0xA0, 0x0C, 0xEB, 0xD8, 0xA0, 0x0E, 0xED, 0xD8, 0xA0, 0x10, 0xEF, 0xD8, 0xA0,
    0xE6, 4, 0, 0x00, 0x00, 0x11, 0x11,
    0xE7, 2, 0, 0x44, 0x44,
    0xE8, 16, 0, 0x09, 0xE8, 0xD8, 0xA0, 0x0B, 0xEA, 0xD8, 0xA0, 0x0D, 0xEC, 0xD8, 0xA0, 0x0F, 0xEE, 0xD8, 0xA0,
    0xEB, 7, 0, 0x02, 0x00, 0xE4, 0xE4, 0x88, 0x00, 0x40,
    0xEC, 2, 0, 0x3C, 0x00,
    0xED, 16, 0, 0xAB, 0x89, 0x76, 0x54, 0x02, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x20, 0x45, 0x67, 0x98, 0xBA,
    0xFF, 5, 0, 0x77, 0x01, 0x00, 0x00, 0x13,
    0xE5, 1, 0, 0xE4,
    0xFF, 5, 0, 0x77, 0x01, 0x00, 0x00, 0x10,
    0xCD, 1, 0, 0x08,
    0xCD, 1, 0, 0x00,
    0xFF, 5, 0, 0x77, 0x01, 0x00, 0x00, 0x00,
    0x36, 1, 0, 0x00,
    0x3A, 1, 0, 0x60,
    0x20, 0, 0,
    0x11, 0, 120,
    0x29, 0, 20,
};
#else
/* The Waveshare ESP32-S3-Touch-LCD-4, as Waveshare's support component
 * sends them (waveshare/esp32_s3_touch_lcd_4 3.0.0, Apache-2.0). */
static const uint8_t SETUP[] = {
    0x11, 0, 120,
    0xFF, 5, 0, 0x77, 0x01, 0x00, 0x00, 0x10,
    0xC0, 2, 0, 0x3B, 0x00,
    0xC1, 2, 0, 0x0D, 0x02,
    0xC2, 2, 0, 0x21, 0x08,
    0xCD, 1, 0, 0x08,
    0xB0, 16, 0, 0x00, 0x11, 0x18, 0x0E, 0x11, 0x06, 0x07, 0x08, 0x07, 0x22, 0x04, 0x12, 0x0F, 0xAA, 0x31, 0x18,
    0xB1, 16, 0, 0x00, 0x11, 0x19, 0x0E, 0x12, 0x07, 0x08, 0x08, 0x08, 0x22, 0x04, 0x11, 0x11, 0xA9, 0x32, 0x18,
    0xFF, 5, 0, 0x77, 0x01, 0x00, 0x00, 0x11,
    0xB0, 1, 0, 0x60,
    0xB1, 1, 0, 0x30,
    0xB2, 1, 0, 0x87,
    0xB3, 1, 0, 0x80,
    0xB5, 1, 0, 0x49,
    0xB7, 1, 0, 0x85,
    0xB8, 1, 0, 0x21,
    0xC1, 1, 0, 0x78,
    0xC2, 1, 20, 0x78,
    0xE0, 3, 0, 0x00, 0x1B, 0x02,
    0xE1, 11, 0, 0x08, 0xA0, 0x00, 0x00, 0x07, 0xA0, 0x00, 0x00, 0x00, 0x44, 0x44,
    0xE2, 12, 0, 0x11, 0x11, 0x44, 0x44, 0xED, 0xA0, 0x00, 0x00, 0xEC, 0xA0, 0x00, 0x00,
    0xE3, 4, 0, 0x00, 0x00, 0x11, 0x11,
    0xE4, 2, 0, 0x44, 0x44,
    0xE5, 16, 0, 0x0A, 0xE9, 0xD8, 0xA0, 0x0C, 0xEB, 0xD8, 0xA0, 0x0E, 0xED, 0xD8, 0xA0, 0x10, 0xEF, 0xD8, 0xA0,
    0xE6, 4, 0, 0x00, 0x00, 0x11, 0x11,
    0xE7, 2, 0, 0x44, 0x44,
    0xE8, 16, 0, 0x09, 0xE8, 0xD8, 0xA0, 0x0B, 0xEA, 0xD8, 0xA0, 0x0D, 0xEC, 0xD8, 0xA0, 0x0F, 0xEE, 0xD8, 0xA0,
    0xEB, 7, 0, 0x02, 0x00, 0xE4, 0xE4, 0x88, 0x00, 0x40,
    0xEC, 2, 0, 0x3C, 0x00,
    0xED, 16, 0, 0xAB, 0x89, 0x76, 0x54, 0x02, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x20, 0x45, 0x67, 0x98, 0xBA,
    0xFF, 5, 0, 0x77, 0x01, 0x00, 0x00, 0x00,
    0x36, 1, 0, 0x00,
    0x3A, 1, 0, 0x66,
    0x21, 0, 120,
    0x29, 0, 20,
};
#endif

static void controller_setup(void)
{
    gpio_config_t pins = {.pin_bit_mask = (1ULL << LCD_PIN_SPI_CS) | (1ULL << LCD_PIN_SPI_SCL) | (1ULL << LCD_PIN_SPI_SDA),
                          .mode = GPIO_MODE_OUTPUT};
    gpio_config(&pins);
    gpio_set_level(LCD_PIN_SPI_CS, 1);
    gpio_set_level(LCD_PIN_SPI_SCL, 0);

    for (size_t i = 0; i + 3 <= sizeof SETUP;) {
        const uint8_t cmd = SETUP[i], n = SETUP[i + 1], wait_ms = SETUP[i + 2];
        gpio_set_level(LCD_PIN_SPI_CS, 0);
        word(false, cmd);
        for (uint8_t k = 0; k < n; k++) word(true, SETUP[i + 3 + k]);
        gpio_set_level(LCD_PIN_SPI_CS, 1);
        esp_rom_delay_us(2);
        if (wait_ms) vTaskDelay(pdMS_TO_TICKS(wait_ms));
        i += 3u + n;
    }
}

#endif /* LCD_SETUP_NONE */

/* ---------- the picture ---------- */

static esp_err_t st7701_port_init(void)
{
    if (s_port) return ESP_OK;
    ESP_RETURN_ON_ERROR(i2c_bus_get(BOARD_I2C_PORT, BOARD_I2C_SDA, BOARD_I2C_SCL, &s_bus), TAG, "i2c bus");

    esp_lcd_rgb_panel_config_t cfg = {
        .clk_src = LCD_CLK_SRC_DEFAULT,
        .timings = {
            .pclk_hz = LCD_PCLK_HZ,
            .h_res = EPD_WIDTH,
            .v_res = EPD_HEIGHT,
            .hsync_pulse_width = LCD_HSYNC_PULSE,
            .hsync_back_porch = LCD_HSYNC_BACK,
            .hsync_front_porch = LCD_HSYNC_FRONT,
            .vsync_pulse_width = LCD_VSYNC_PULSE,
            .vsync_back_porch = LCD_VSYNC_BACK,
            .vsync_front_porch = LCD_VSYNC_FRONT,
#if defined(LCD_PCLK_ACTIVE_NEG) && LCD_PCLK_ACTIVE_NEG
            .flags = {.pclk_active_neg = 1},
#endif
        },
        .data_width = 16,
        .bits_per_pixel = 16,
        .num_fbs = 1,
        .bounce_buffer_size_px = EPD_WIDTH * LCD_BOUNCE_ROWS,
        .dma_burst_size = 64,
        .hsync_gpio_num = LCD_PIN_HSYNC,
        .vsync_gpio_num = LCD_PIN_VSYNC,
        .de_gpio_num = LCD_PIN_DE,
        .pclk_gpio_num = LCD_PIN_PCLK,
        .disp_gpio_num = -1,
        .data_gpio_nums = LCD_PINS_DATA,
        .flags = {.fb_in_psram = 1},
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_rgb_panel(&cfg, &s_panel), TAG, "rgb panel");
    s_read_out = xSemaphoreCreateBinary();
    const esp_lcd_rgb_panel_event_callbacks_t told = {.on_vsync = frame_read};
    if (s_read_out) esp_lcd_rgb_panel_register_event_callbacks(s_panel, &told, NULL);
    s_port = true;
    return ESP_OK;
}

/* A rectangle into the frame the port is already showing: it returns when
 * copied. On a board whose glass is mounted the other way up (LCD_ROTATE_180)
 * the pixels are turned end for end where they lie, and go to the opposite
 * corner: the caller's buffer is its own to draw in again. */
static void put(int x1, int y1, int x2, int y2, uint16_t *px)
{
#if LCD_ROTATE_180
    for (uint16_t *a = px, *b = px + (size_t)(x2 - x1 + 1) * (y2 - y1 + 1) - 1; a < b; a++, b--) {
        const uint16_t t = *a; *a = *b; *b = t;
    }
    const int nx1 = EPD_WIDTH - 1 - x2, ny1 = EPD_HEIGHT - 1 - y2;
    x2 = EPD_WIDTH - 1 - x1; y2 = EPD_HEIGHT - 1 - y1; x1 = nx1; y1 = ny1;
#endif
    esp_lcd_panel_draw_bitmap(s_panel, x1, y1, x2 + 1, y2 + 1, px);
}

void lit_glass_blit(int x1, int y1, int x2, int y2, const uint8_t *px)
{
    if (s_up) put(x1, y1, x2, y2, (uint16_t *)(uintptr_t)px);
}

void lit_glass_rows(int x, int y, int w, int rows, const uint16_t *px, int stride)
{
    static uint16_t *frame;
    if (!s_up || x < 0 || y < 0 || w < 1 || x + w > EPD_WIDTH || y + rows > EPD_HEIGHT) return;
    if (!frame) {
        void *got = NULL;
        if (esp_lcd_rgb_panel_get_frame_buffer(s_panel, 1, &got) != ESP_OK || !got) return;
        frame = got;
    }
    for (int r = 0; r < rows; r++, px += stride) {
#if LCD_ROTATE_180
        /* Turned end for end here, in the chip's own memory, and copied
         * across in one piece: writing the frame a pixel at a time, backwards,
         * took twice as long. */
        uint16_t turned[EPD_WIDTH];
        for (int i = 0; i < w; i++) turned[w - 1 - i] = px[i];
        memcpy(frame + (size_t)(EPD_HEIGHT - 1 - (y + r)) * EPD_WIDTH + (EPD_WIDTH - x - w), turned, (size_t)w * 2);
#else
        memcpy(frame + (size_t)(y + r) * EPD_WIDTH + x, px, (size_t)w * 2);
#endif
    }
}

bool lit_glass_move(int x, int y, int w, int h, int dx, int dy)
{
    if (!s_up || x < 0 || y < 0 || w < 1 || h < 1 || x + w > EPD_WIDTH || y + h > EPD_HEIGHT) return false;
    uint16_t *frame = NULL;
    void *got = NULL;
    if (esp_lcd_rgb_panel_get_frame_buffer(s_panel, 1, &got) != ESP_OK || !got) return false;
    frame = got;
#if LCD_ROTATE_180
    /* End for end on the glass: rows run the other way, and so do columns. */
    const int px0 = EPD_WIDTH - x - w;
    dx = -dx; dy = -dy;
    y = EPD_HEIGHT - y - h;
#else
    const int px0 = x;
#endif
    uint16_t *at = frame + (size_t)y * EPD_WIDTH + px0;
    const size_t row = (size_t)w * 2;
    if (dy > 0) for (int r = h - 1; r >= dy; r--) memcpy(at + (size_t)r * EPD_WIDTH, at + (size_t)(r - dy) * EPD_WIDTH, row);
    else if (dy < 0) for (int r = 0; r < h + dy; r++) memcpy(at + (size_t)r * EPD_WIDTH, at + (size_t)(r - dy) * EPD_WIDTH, row);
    else if (dx > 0) for (int r = 0; r < h; r++) memmove(at + (size_t)r * EPD_WIDTH + dx, at + (size_t)r * EPD_WIDTH, row - (size_t)dx * 2);
    else for (int r = 0; r < h; r++) memmove(at + (size_t)r * EPD_WIDTH, at + (size_t)r * EPD_WIDTH - dx, row + (size_t)dx * 2);
    return true;
}

static void fill_black(void)
{
    const size_t bytes = (size_t)EPD_WIDTH * BAND_ROWS * 2;
    uint8_t *band = heap_caps_calloc(1, bytes, MALLOC_CAP_DEFAULT);
    if (!band) return;
    for (int y = 0; y < EPD_HEIGHT; y += BAND_ROWS)
        esp_lcd_panel_draw_bitmap(s_panel, 0, y, EPD_WIDTH, y + BAND_ROWS, band);
    free(band);
}

/* The helper found (or the light's pin taken), the controller set up, the lines
 * running a black frame, the backlight still dark. */
static void st7701_init(void)
{
    if (s_up || !s_port) return;
    helper_reset();
    controller_setup();
    if (esp_lcd_panel_reset(s_panel) != ESP_OK || esp_lcd_panel_init(s_panel) != ESP_OK) {
        ESP_LOGE(TAG, "the picture lines did not start");
        return;
    }
    s_up = true;
    fill_black();
}

/* ---------- touch: a GT911 on the same bus ---------- */

#define GT_REG_PRODUCT 0x8140
#define GT_REG_STATUS  0x814e   /* bit 7: a reading is ready; low nibble: fingers */
#define GT_REG_POINT   0x8150   /* x low, x high, y low, y high */

static i2c_master_dev_handle_t s_touch_dev;
static bool s_touch_asked;

static bool gt_read(uint16_t reg, uint8_t *out, size_t n)
{
    const uint8_t at[2] = {(uint8_t)(reg >> 8), (uint8_t)reg};
    return i2c_master_transmit_receive(s_touch_dev, at, sizeof at, out, n, 20) == ESP_OK;
}

static void touch_find(void)
{
    s_touch_asked = true;
    static const uint8_t addrs[] = {0x5d, 0x14};
    for (size_t i = 0; i < sizeof addrs; i++) {
        if (i2c_master_probe(s_bus, addrs[i], 50) != ESP_OK) continue;
        const i2c_device_config_t cfg = {.dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = addrs[i],
                                         .scl_speed_hz = BOARD_I2C_HZ};
        if (i2c_master_bus_add_device(s_bus, &cfg, &s_touch_dev) != ESP_OK) continue;
        uint8_t id[4] = {0};
        gt_read(GT_REG_PRODUCT, id, sizeof id);
        ESP_LOGI(TAG, "touch at 0x%02x, product \"%c%c%c%c\"", addrs[i], id[0] ? id[0] : ' ', id[1] ? id[1] : ' ',
                 id[2] ? id[2] : ' ', id[3] ? id[3] : ' ');
        return;
    }
    s_touch_dev = NULL;
    ESP_LOGW(TAG, "no touch controller answered: a glass without a touch layer, or a wiring this does not know");
}

bool lit_glass_touch(int *x, int *y)
{
    static int last_x, last_y;
    static bool down;
    if (!s_up) return false;
    if (!s_touch_asked) touch_find();
    if (!s_touch_dev) return false;

    /* The controller says when it has a new reading; between readings the
     * last one stands. */
    uint8_t status = 0;
    if (gt_read(GT_REG_STATUS, &status, 1) && (status & 0x80)) {
        const int fingers = status & 0x0f;
        uint8_t p[4];
        if (fingers > 0 && gt_read(GT_REG_POINT, p, sizeof p)) {
            int px = p[0] | (p[1] << 8), py = p[2] | (p[3] << 8);
            last_x = px < 0 ? 0 : px >= EPD_WIDTH ? EPD_WIDTH - 1 : px;
            last_y = py < 0 ? 0 : py >= EPD_HEIGHT ? EPD_HEIGHT - 1 : py;
#if TOUCH_ROTATE_180
            last_x = EPD_WIDTH - 1 - last_x;
            last_y = EPD_HEIGHT - 1 - last_y;
#endif
            down = true;
        } else {
            down = false;
        }
        const uint8_t clear[3] = {(uint8_t)(GT_REG_STATUS >> 8), (uint8_t)GT_REG_STATUS, 0};
        i2c_master_transmit(s_touch_dev, clear, sizeof clear, 20);
    }
    if (down) { *x = last_x; *y = last_y; }
    return down;
}

bool lit_glass_init(void)
{
    if (st7701_port_init() != ESP_OK) return false;
    st7701_init();
    return s_up;
}

/* ---------- the frame path's face ---------- */

/* A whole frame, each row's colour from `row_px`, a band at a time. */
typedef void (*row_fn_t)(int y, uint16_t *out, const void *ctx);

static void paint(row_fn_t row, const void *ctx)
{
    st7701_init();
    if (!s_up) return;
    uint16_t *band = heap_caps_malloc((size_t)EPD_WIDTH * BAND_ROWS * 2, MALLOC_CAP_DEFAULT);
    if (!band) { ESP_LOGE(TAG, "no memory for a band of the picture"); return; }
    for (int y = 0; y < EPD_HEIGHT; y += BAND_ROWS) {
        int rows = EPD_HEIGHT - y < BAND_ROWS ? EPD_HEIGHT - y : BAND_ROWS;
        for (int r = 0; r < rows; r++) row(y + r, band + (size_t)r * EPD_WIDTH, ctx);
        put(0, y, EPD_WIDTH - 1, y + rows - 1, band);
    }
    free(band);
    lit_glass_brightness(100);
}

/* What a frame's four bits name, as RGB565: ink #1C1B19, paper #FFFDF8 and
 * red #D0493C are the mark's colours (the server's static/brand/icon.svg).
 * The rest are plain colours for whoever draws a frame with them. The same
 * table as the ST7789 driver's. */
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

static void st7701_display(const uint8_t *image) { paint(row_frame, image); }
static void st7701_clear(uint8_t color)
{
    const uint16_t c = PALETTE[color & 0x0F];
    paint(row_fill, &c);
}
static void st7701_show_color_bars(void) { paint(row_bars, NULL); }
static void st7701_show_palette_sweep(void) { paint(row_sweep, NULL); }
static void st7701_sleep(void) {}

const epd_driver_t st7701_rgb_driver = {
    .info = {
#if defined(LCD_PANEL_NAME)
        .name      = LCD_PANEL_NAME,
#else
        .name      = "LCD ST7701 (480x480, colour; frames in a 16-colour palette)",
#endif
        .width     = EPD_WIDTH,
        .height    = EPD_HEIGHT,
        .bpp       = 4,
        .buf_bytes = EPD_BUF_BYTES,
        .grayscale = false,
    },
    .port_init          = st7701_port_init,
    .init               = st7701_init,
    .clear              = st7701_clear,
    .display            = st7701_display,
    .display_gray       = NULL,
    .show_color_bars    = st7701_show_color_bars,
    .show_palette_sweep = st7701_show_palette_sweep,
    .sleep              = st7701_sleep,
    .display_partial    = NULL,
};

#endif /* PANEL_DRIVER_ST7701_RGB */
