/*
 * Board: the "ESP32-32E 240x320" touch display, one of the boards sold as a
 * Cheap Yellow Display. The first lit glass in this tree.
 *
 *   - MCU:   ESP32-D0WD-V3 module, 4 MB flash, NO PSRAM, CH340 USB-UART
 *   - Panel: 2.8" 240x320 colour LCD, ST7789-class controller on SPI, used
 *            lying down as 320x240 with the USB socket on the left
 *   - Touch: XPT2046 resistive, on pins of its own (not the panel's bus)
 *
 * Everything below was measured on one unit (2026-12-05): the controller
 * answers no read (the panel is wired write-only), needs its colours inverted
 * and takes red-green-blue order. Reset is tied to the module's EN.
 *
 * The board draws its own screen (the native UI, native_run_lit.c). For the
 * frame path it stands in as a panel of four bits a pixel, each a place in a
 * short palette the driver holds (ink, paper, the mark's red), which is what
 * the setup screens are drawn in. No server renderer makes a frame for it yet.
 */
#pragma once

/* A lit glass: colour, a backlight, no picture without power. See lit_glass.h. */
#define BOARD_LIT_GLASS 1

#define LCD_PIN_SCLK   14
#define LCD_PIN_MOSI   13
#define LCD_PIN_CS     15
#define LCD_PIN_DC     2
#define LCD_PIN_BL     21
#define LCD_SPI_HOST   SPI2_HOST
#define LCD_SPI_HZ     (40 * 1000 * 1000)
#define LCD_INVERT     1
#define LCD_BGR        0
/* Lying down, USB socket on the left. */
#define LCD_SWAP_XY    1
#define LCD_MIRROR_X   0
#define LCD_MIRROR_Y   1

/* The frame path's view of the panel: 320x240, four bits a pixel (the even
 * column in the high half of a byte), each a place in the driver's palette. */
#define EPD_WIDTH      320
#define EPD_HEIGHT     240
#define EPD_BUF_BYTES  ((EPD_WIDTH * EPD_HEIGHT) / 2)
#define EPD_COL_BLACK  0x0   /* ink */
#define EPD_COL_WHITE  0x1   /* paper */
#define EPD_COL_RED    0x2   /* the red of the mark */

/* Touch, read by toggling the pins: a few hundred bits a reading is not worth
 * a second SPI bus. The raw y axis runs right to left across the lying glass
 * and the raw x axis bottom to top; the numbers are the raw readings at the
 * glass's edges, from four corner taps on the unit. */
#define TOUCH_PIN_CLK   25
#define TOUCH_PIN_MOSI  32
#define TOUCH_PIN_MISO  39
#define TOUCH_PIN_CS    33
#define TOUCH_RAW_LEFT    3900   /* raw y at the left edge */
#define TOUCH_RAW_RIGHT   280
#define TOUCH_RAW_TOP     3700   /* raw x at the top edge */
#define TOUCH_RAW_BOTTOM  250
#define TOUCH_PRESS_MIN   400

#define TESSERAE_DEVICE_MODEL  "ESP32_32E_CYD"
#define TESSERAE_RELAY_MODEL   "esp32_bw_client"
#define TESSERAE_RELAY_GAMUT   "mono"

#define MCU_TIER_ESP32_NO_PSRAM 1
#define PANEL_DRIVER_ST7789_LCD 1
