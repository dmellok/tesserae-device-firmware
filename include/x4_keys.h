/* Included by buttons.h only on Xteink X4. Keep digital GPIO3 for wake
 * and maintenance. Read the other six keys only during live polling.
 * Thresholds from Free-Ink/freeink-sdk 9f4d3f9, InputManager.cpp:29-45
 * and InputManager.h (12-bit, max attenuation, no key above 3900). */
#pragma once
#include "esp_adc/adc_oneshot.h"

static inline button_id_t x4_decode(int front, int side)
{
    if (front <= 3900) {
        if (front > 3100) return BTN_BACK;
        if (front > 2090) return BTN_CONFIRM;
        if (front > 750) return BTN_LEFT;
        return BTN_RIGHT;
    }
    if (side > 3900) return BTN_NONE;
    return side > 1120 ? BTN_UP : BTN_DOWN;
}

/* Require two consistent polls both to fire and to rearm. Do not turn
 * movement between bands or a held key into another action. */
typedef struct {
    button_id_t last;
    bool latched;
} x4_key_state_t;

static inline button_id_t x4_filter(x4_key_state_t *s, button_id_t key)
{
    if (key != s->last) {
        s->last = key;
        return BTN_NONE;
    }
    if (key == BTN_NONE) s->latched = false;
    if (s->latched || key == BTN_NONE) return BTN_NONE;
    s->latched = true;
    return key;
}

static inline bool x4_sample(adc_oneshot_unit_handle_t unit, adc_channel_t ch, int *out)
{
    int a, b, c;
    if (adc_oneshot_read(unit, ch, &a) != ESP_OK ||
        adc_oneshot_read(unit, ch, &b) != ESP_OK ||
        adc_oneshot_read(unit, ch, &c) != ESP_OK) return false;
    if (a > b) { int tmp = a; a = b; b = tmp; }
    *out = c < a ? a : (c > b ? b : c);
    return true;
}

static inline button_id_t x4_keys_poll(void)
{
    static x4_key_state_t state;
    /* battery.c also uses ADC1. Return it before any fetch, battery
     * check, BLE switch or sleep. Never treat a failed read as zero. */
    adc_oneshot_unit_handle_t unit = NULL;
    adc_oneshot_unit_init_cfg_t init = { .unit_id = ADC_UNIT_1 };
    adc_oneshot_chan_cfg_t cfg = { .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_12 };
    if (adc_oneshot_new_unit(&init, &unit) != ESP_OK) return BTN_NONE;
    int front = 0, side = 0;
    bool ok = adc_oneshot_config_channel(unit, ADC_CHANNEL_1, &cfg) == ESP_OK &&
              adc_oneshot_config_channel(unit, ADC_CHANNEL_2, &cfg) == ESP_OK &&
              x4_sample(unit, ADC_CHANNEL_1, &front) &&
              x4_sample(unit, ADC_CHANNEL_2, &side);
    adc_oneshot_del_unit(unit);
    if (!ok) return BTN_NONE;
    return x4_filter(&state, x4_decode(front, side));
}
