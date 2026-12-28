/*
 * XPT2046 resistive touch for a lit glass (lit_glass.h), read by toggling the
 * pins. Pressure is taken from both plates (z1 and z2): z1 alone falls away
 * towards one edge of the glass, and a press there would go unseen.
 */
#include "app_config.h"

#if defined(BOARD_LIT_GLASS) && defined(TOUCH_PIN_CS)

#include "driver/gpio.h"
#include "esp_rom_sys.h"
#include "lit_glass.h"

static bool s_ready;

static void pins(void)
{
    gpio_config_t out = {.pin_bit_mask = (1ULL << TOUCH_PIN_CLK) | (1ULL << TOUCH_PIN_MOSI) | (1ULL << TOUCH_PIN_CS),
                         .mode = GPIO_MODE_OUTPUT};
    gpio_config(&out);
    gpio_config_t in = {.pin_bit_mask = 1ULL << TOUCH_PIN_MISO, .mode = GPIO_MODE_INPUT};
    gpio_config(&in);
    gpio_set_level(TOUCH_PIN_CS, 1);
    gpio_set_level(TOUCH_PIN_CLK, 0);
    s_ready = true;
}

/* One conversion: the control byte out, twelve bits back. */
static int reading(uint8_t control)
{
    uint32_t v = 0;
    gpio_set_level(TOUCH_PIN_CS, 0);
    for (int i = 7; i >= 0; i--) {
        gpio_set_level(TOUCH_PIN_CLK, 0);
        gpio_set_level(TOUCH_PIN_MOSI, (control >> i) & 1);
        esp_rom_delay_us(2);
        gpio_set_level(TOUCH_PIN_CLK, 1);
        esp_rom_delay_us(2);
    }
    gpio_set_level(TOUCH_PIN_CLK, 0);
    for (int i = 0; i < 16; i++) {
        esp_rom_delay_us(2);
        gpio_set_level(TOUCH_PIN_CLK, 1);
        esp_rom_delay_us(1);
        v = (v << 1) | (uint32_t)gpio_get_level(TOUCH_PIN_MISO);
        esp_rom_delay_us(1);
        gpio_set_level(TOUCH_PIN_CLK, 0);
    }
    gpio_set_level(TOUCH_PIN_CS, 1);
    return (int)((v >> 3) & 0xFFF);
}

static int pressure(void) { return reading(0xB0) + 4095 - reading(0xC0); }
static int clamp(int v, int hi) { return v < 0 ? 0 : v > hi ? hi : v; }

bool lit_glass_touch(int *x, int *y)
{
    if (!s_ready) pins();
    if (pressure() < TOUCH_PRESS_MIN) return false;
    const int rx = (reading(0xD0) + reading(0xD0)) / 2, ry = (reading(0x90) + reading(0x90)) / 2;
    /* Still down after the readings: one taken as the finger lifts is anywhere. */
    if (pressure() < TOUCH_PRESS_MIN) return false;
    *x = clamp((TOUCH_RAW_LEFT - ry) * EPD_WIDTH / (TOUCH_RAW_LEFT - TOUCH_RAW_RIGHT), EPD_WIDTH - 1);
    *y = clamp((TOUCH_RAW_TOP - rx) * EPD_HEIGHT / (TOUCH_RAW_TOP - TOUCH_RAW_BOTTOM), EPD_HEIGHT - 1);
    return true;
}

#endif
