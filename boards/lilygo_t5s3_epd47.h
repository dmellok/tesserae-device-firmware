/*
 * Board: LILYGO T5 4.7" E-Paper S3, PCB "Screen-4.7-S3 V2.4" (H578; also sold
 *        as the V2.3; the EPD47 family's S3 board)
 *   - MCU:   ESP32-S3-WROOM-1-N16R8 (16 MB flash, 8 MB octal PSRAM), native USB
 *   - Panel: 4.7" ED047TC1, 960x540, 16-level greyscale, RAW PARALLEL glass --
 *            the same glass as the M5Stack PaperS3 and the T5 S3 Pro
 *   - Power: no PMIC and no I/O expander. LE, SPV, OE, MODE and the three
 *            panel supply controls are the outputs of a 74HCT4094 shift
 *            register on GPIO 13 (data) / 12 (clock) / 0 (strobe)
 *
 * NOT the T5 E-Paper S3 Pro / Pro Lite (H752-01, boards/lilygo_t5s3_pro.h):
 * that board has a TPS65185 behind a PCA9535 on I2C 39/40, which this one does
 * not, and the Pro build on this board fails with "PCA9535 at 0x20 did not
 * answer". The panel path here is the parallel_epd_gray driver's 74HCT4094
 * variant (EPD_PAR_CTRL_HCT4094) with STH on the i80 D/C line
 * (EPD_PAR_STH_ON_DC).
 *
 * Every pin below appears in two independent sources that agree:
 *   - LilyGo's own LilyGo-EPD47, branch esp32s3: src/ed047tc1.h (panel pins),
 *     src/i2s_data_bus.c (i80 data order), src/utilities.h (battery, I2C, SD)
 *   - Tactility's port of this exact board, PR TactilityProject/Tactility#668
 *     (Drivers/lilygo-t5s3-epd-module/source/t5s3_epd.cpp and the board's .dts)
 *
 * Data bus: both sources hand the i80 peripheral {D6,D7,D4,D5,D2,D3,D0,D1}
 * and put a row's first pixel in the low bits of each byte. That is the same
 * wiring as this driver's convention (bus bit i -> Di, leftmost pixel on
 * D7:D6) with the pins listed D0..D7, so no row packing changes.
 *
 * Verified by the contributor on one unit (V2.4, 2026-12-08): the selftest
 * sheet, a production fetch and paint, the battery read and a wake from the
 * SENSOR_VN key; see notes/lilygo-t5s3-epd47-bringup-2026-12.md. On a new unit
 * flash lilygo-t5s3-epd47-selftest first: the scrambled lettered sheet, then
 * 45 s later the ordered one, black to white.
 */
#pragma once

/* ------------------------------------------------------------------ */
/* Parallel bus (LilyGo-EPD47 esp32s3 map)                             */
/* ------------------------------------------------------------------ */
#define EPD_PAR_DATA_PINS   {8, 1, 2, 3, 4, 5, 6, 7}   /* D0..D7 */
#define EPD_PAR_BUS_WIDTH   8
/* LilyGo's own clock for this bus. The PaperS3 runs the same glass at 40 MHz;
 * raise this once the selftest sheet is clean. */
#define EPD_PAR_PCLK_HZ     (10 * 1000 * 1000)
#define EPD_PIN_CL          41   /* CKH, pixel clock; the i80 bus's WR line */
#define EPD_PIN_SPH         40   /* STH, start pulse horizontal; the bus's D/C */
#define EPD_PIN_CKV         38   /* gate driver clock; one pulse = one row */
#define EPD_PAR_LINE_PADDING 16

/* STH rides the i80 D/C line (high through a command phase, low for the row),
 * as both reference drivers do, so no dummy D/C pin is needed. */
#define EPD_PAR_STH_ON_DC   1

/* ------------------------------------------------------------------ */
/* Control and panel power: 74HCT4094 shift register                   */
/* ------------------------------------------------------------------ */
/* Outputs, in push order: OE, MODE, scan direction, SPV, -V enable, +V enable,
 * power disable, LE. GPIO0 is a strapping pin; LilyGo uses it for the strobe,
 * so a held BOOT button still lands in download mode as on any S3. */
#define EPD_PAR_CTRL_HCT4094 1
#define EPD_PIN_CFG_DATA    13
#define EPD_PIN_CFG_CLK     12
#define EPD_PIN_CFG_STR     0

/* ------------------------------------------------------------------ */
/* Panel geometry: 960 across, 540 down, 4bpp = 259200 bytes           */
/* ------------------------------------------------------------------ */
#define EPD_WIDTH           960
#define EPD_HEIGHT          540
#define EPD_BUF_BYTES       ((EPD_WIDTH * EPD_HEIGHT) / 2)   /* 259200 */

#define EPD_COL_BLACK       0x0
#define EPD_COL_WHITE       0xF

#define EPD_PAR_PANEL_NAME  "LilyGo T5 S3 4.7\" V2.4 (960x540, 4bpp)"

/* Grey matrices: the T5 S3 Pro's (same ED047TC1 glass), see
 * boards/lilygo_t5s3_pro.h for where they come from. Retune here only if the
 * selftest sheet on this board's slower row timing says so. */
#define EPD_PAR_GRAY_MATRIX { \
    /*  0 */ 1, 1, 1, 1, 1, 1, 1, 1, \
    /*  1 */ 2, 2, 1, 1, 2, 1, 1, 1, \
    /*  2 */ 2, 2, 1, 1, 1, 1, 2, 1, \
    /*  3 */ 2, 2, 2, 1, 1, 1, 2, 1, \
    /*  4 */ 2, 2, 1, 1, 2, 2, 1, 1, \
    /*  5 */ 1, 1, 1, 1, 1, 1, 2, 2, \
    /*  6 */ 2, 2, 1, 1, 2, 1, 1, 2, \
    /*  7 */ 2, 2, 2, 2, 1, 1, 2, 1, \
    /*  8 */ 2, 1, 2, 1, 1, 1, 2, 2, \
    /*  9 */ 2, 1, 2, 1, 1, 1, 2, 2, \
    /* 10 */ 2, 2, 2, 2, 2, 1, 2, 1, \
    /* 11 */ 1, 1, 1, 1, 2, 1, 2, 2, \
    /* 12 */ 2, 2, 1, 2, 1, 1, 2, 2, \
    /* 13 */ 2, 2, 1, 1, 2, 1, 2, 2, \
    /* 14 */ 2, 1, 1, 2, 2, 1, 2, 2, \
    /* 15 */ 2, 2, 2, 2, 2, 2, 2, 2 }

/* Candidate matrix under evaluation (selftest paints it on the bottom half
 * of the sheet; normal display ignores it until promoted).
 *
 * Derived from the epdiy project's hand-built ED047TC1 waveform -- the same
 * glass -- mode MODE_EPDIY_WHITE_TO_GL16 (uniform white to 16-level target,
 * exactly this driver's starts-from-white contract), 20-30 C band:
 * https://github.com/vroland/epdiy src/waveforms/epdiy_ED047TC1.h (LGPL-3.0).
 * Extraction: for target level L, the 2-bit code at [phase][to=L][from=15]
 * across the 15 phases.
 *
 * The shape is a pulse-width ramp: level L darkens for 15-L passes from
 * white, then rests. Unlike a mixed darken/lighten pattern this is monotone
 * by construction -- more darken passes is strictly darker -- so the failure
 * mode to look for on glass is uneven SPACING (crushed darks or lights),
 * never a level inversion. 15 passes vs the shipped 8 costs ~25 ms per
 * refresh if promoted. */
#define EPD_PAR_GRAY_MATRIX_B { \
    /*  0 */ 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, \
    /*  1 */ 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, \
    /*  2 */ 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, \
    /*  3 */ 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, \
    /*  4 */ 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, \
    /*  5 */ 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, \
    /*  6 */ 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, \
    /*  7 */ 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, \
    /*  8 */ 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, \
    /*  9 */ 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, \
    /* 10 */ 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, \
    /* 11 */ 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, \
    /* 12 */ 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, \
    /* 13 */ 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, \
    /* 14 */ 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, \
    /* 15 */ 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 }

/* ------------------------------------------------------------------ */
/* Battery: VBAT through a 1:2 divider on GPIO14 = ADC2 channel 3      */
/* ------------------------------------------------------------------ */
/* ADC2 shares its arbiter with Wi-Fi on the S3; a read that loses it returns
 * 0 mV, which the server takes as "unknown". */
#define BOARD_BATTERY_ADC_UNIT     ADC_UNIT_2
#define BOARD_BATTERY_ADC_CHANNEL  ADC_CHANNEL_3
#define BOARD_BATTERY_DIVIDER      2

/* ------------------------------------------------------------------ */
/* Button: the user key on GPIO21, silkscreened SENSOR_VN              */
/* ------------------------------------------------------------------ */
/* The board's three keys are RST, STR_IO0 and SENSOR_VN. SENSOR_VN is the
 * user key (the name is the classic-ESP32 board's GPIO39; on the S3 it is
 * GPIO21): pulled up and shorted to ground when pressed (LilyGo-EPD47 reads it
 * as BUTTON_1 on GPIO21, active low, and wakes on it with ext1 ANY_LOW).
 * GPIO21 is an RTC pad on the S3, so it joins the ext1 deep-sleep wake mask and
 * a press wakes the board (seen on hardware: wakeup_cause 3, "woke on 'right'
 * button"). Reported as "right": a deck links it to the next page (wrap the
 * last page back to the first, there is no other key). STR_IO0 (BOOT, GPIO0)
 * is not a key here: it is the 74HCT4094 strobe, and holding it at reset
 * enters download mode. */
#define BOARD_BTN_RIGHT_PIN    21

/* Not wired up yet: GT911 touch (0x5D) and PCF8563 RTC (0x51) on I2C SDA 18 /
 * SCL 17 with touch INT on GPIO47, the microSD slot (SPI CS 42, MOSI 15,
 * MISO 16, SCLK 11). */

/* Board model -> default device id "LilyGoT5S3EPD47_<mac-suffix>". */
#define TESSERAE_DEVICE_MODEL  "LilyGoT5S3EPD47"

/* Tesserae hardware-catalog kind (hardware/lilygo/t5s3_epd47.json in the
 * Tesserae server repo). The wire format is the PaperS3's and the Pro's
 * (esp32_gray_bin, 960x540 4bpp, 259200 B), used landscape. A kind is also the
 * OTA lineage, so it is fixed from first release; overridable only for a bench
 * build against a server that does not know it yet
 * (-DTESSERAE_DEVICE_KIND=\"lilygo_t5s3_pro\"). OTA is off for this env. */
#ifndef TESSERAE_DEVICE_KIND
#define TESSERAE_DEVICE_KIND   "lilygo_t5s3_epd47"
#endif

#define TESSERAE_RELAY_MODEL   "esp32_client"
#define TESSERAE_RELAY_GAMUT   "gray_16"

/* MCU tier: ESP32-S3 + 8 MB octal PSRAM. */
#define MCU_TIER_S3_OCTAL_PSRAM 1

#define PANEL_DRIVER_PARALLEL_EPD_GRAY 1
