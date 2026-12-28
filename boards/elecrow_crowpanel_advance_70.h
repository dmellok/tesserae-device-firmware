/*
 * Board: Elecrow CrowPanel Advance 7.0 (DIS02170A), a 7" lit touch glass.
 *
 *   - MCU:   ESP32-S3-WROOM-1-N16R8 (16 MB flash, 8 MB octal PSRAM). The USB
 *            socket goes to a CH340K serial bridge on UART0
 *   - Panel: 7" 800x480 IPS colour LCD (SC7277) on sixteen parallel RGB
 *            lines. It needs no set-up commands and has no reset line to the
 *            chip
 *   - Touch: GT911 capacitive on the shared I2C bus, at 0x5D
 *   - A helper on the same bus that holds the backlight and the touch
 *     layer's reset. Which one depends on the board's version:
 *       V1.0            PCA9557 at 0x18: backlight on or off, touch reset
 *       V1.2            STC8H1K28 at 0x30: one-byte commands, the light in
 *                       six steps (0x05 off, 0x06 to 0x09, 0x10 full)
 *       V1.3 to V1.5    STC8H1K28 at 0x30: one-byte commands, the light as a
 *                       number (0 full, 244 least, 245 off)
 *     The driver tells V1.0 from the rest by which address answers. V1.2
 *     and V1.3 answer alike and take different commands, and nothing
 *     published reads the version back, so this build speaks V1.3's and a
 *     V1.2 board needs a build with -DCROWPANEL_ADVANCE_V12.
 *   - Speaker, microphone, card, buzzer, clock, wireless module socket: not
 *     used. The board's two-way switch chooses among those; the picture and
 *     touch do not depend on it.
 *
 * NOT SEEN ON A UNIT. This was written without the board on the desk, from
 * Elecrow's own sources read on 2026-12-14: the examples and schematics in
 * github.com/Elecrow-RD/CrowPanel-Advance-7-HMI-ESP32-S3-AI-Powered-IPS-Touch-Screen-800x480
 * (its ESP-IDF lesson 3 for the picture's pins and timing, its Arduino
 * lesson 3 for the touch reset, its readme for the helper's commands) and
 * ESPHome's model CROWPANEL-ADVANCE-7, which agrees on pins and porches. A
 * first unit has to settle: that the picture is steady at this clock, that
 * the light comes on and dims the right way round, that a touch lands under
 * the finger, and how much of the chip's own memory is left with a glass
 * this wide.
 *
 * The board draws its own screen (the native UI, native_run_lit.c). For the
 * frame path it stands in as a panel of four bits a pixel, as the Waveshare
 * ESP32-S3-Touch-LCD-4 does, whose driver this shares (st7701_rgb.c).
 */
#pragma once

/* A lit glass. The settings are the Waveshare 4 inch's, whose board file
 * says what each is for; none has been measured here. The band is the whole
 * glass (750 KB of PSRAM), and so is each kept page's picture. */
#define BOARD_LIT_GLASS 1
#define LIT_GLASS_NATIVE_ORDER 1
#define LIT_BAND_ROWS 480
#define LIT_TOUCH_TASK 1
#define LIT_TEAR_FREE 1
#define LIT_GLASS_ROWS 1
#define LIT_KEEP_PAGES 3

/* The picture: timing lines, then blue, green and red, low bit first. */
#define LCD_PIN_DE      42
#define LCD_PIN_VSYNC   41
#define LCD_PIN_HSYNC   40
#define LCD_PIN_PCLK    39
#define LCD_PINS_DATA   { 21, 47, 48, 45, 38,   9, 10, 11, 12, 13, 14,   7, 17, 18, 3, 46 }
/* Elecrow's ESP-IDF example: 16 MHz, about 39 pictures a second, pixels
 * taken on the clock's fall. Their other examples run from 15 to 21 MHz and
 * ESPHome's model at 20, all with these porches. */
#define LCD_PCLK_HZ     (16 * 1000 * 1000)
#define LCD_PCLK_ACTIVE_NEG 1
#define LCD_HSYNC_PULSE 4
#define LCD_HSYNC_BACK  8
#define LCD_HSYNC_FRONT 8
#define LCD_VSYNC_PULSE 4
#define LCD_VSYNC_BACK  8
#define LCD_VSYNC_FRONT 8
/* Elecrow's code turns neither the picture nor a touch. */
#define LCD_ROTATE_180  0
/* Ten rows, as Elecrow's build has it: a row is 800 pixels, and the two
 * bounce buffers are the chip's own memory (16 KB each at ten rows). */
#define LCD_BOUNCE_ROWS 10
/* A plain RGB panel: nothing to send it before the picture. */
#define LCD_SETUP_NONE  1
#define LCD_PANEL_NAME  "LCD on RGB lines (800x480, colour; frames in a 16-colour palette)"

/* The shared I2C bus: helper, touch, a PCF8563 clock, and the socket. */
#define BOARD_I2C_PORT  0
#define BOARD_I2C_SDA   15
#define BOARD_I2C_SCL   16
#define BOARD_I2C_HZ    400000

/* The helper from V1.2 on, an STC8H1K28 that takes one byte at a time. */
#define HELPER_STC_ADDR      0x30
#if defined(CROWPANEL_ADVANCE_V12)
#  define HELPER_STC_STEPS     1      /* six steps, not a number */
#  define HELPER_STC_OFF       0x05
#  define HELPER_STC_FULL      0x10
#  define HELPER_STC_TOUCH_ON  0x19
#else
#  define HELPER_STC_OFF       245
#  define HELPER_STC_LEAST     244
#  define HELPER_STC_FULL      0
#  define HELPER_STC_TOUCH_ON  250
#endif

/* V1.0's helper, a PCA9557. Pin places from the V1.0 schematic. */
#define HELPER_PCA_ADDR      0x18
#define HELPER_PCA_BL_EN     (1 << 1)
#define HELPER_PCA_TP_RST    (1 << 2)
#define HELPER_PCA_AMP_MUTE  (1 << 3)
#define HELPER_PCA_AMP_SHUT  (1 << 4)

/* Touch. The interrupt line: held low through the reset, which is how a
 * GT911 is told to answer at 0x5D, and not read after. */
#define TOUCH_PIN_INT   1

/* The chip's USB pins go to the board's switch (microphone, wireless
 * module), not to the socket. The console is UART0 alone. */
#define BOARD_USB_SERIAL_JTAG_ABSENT 1

/* The frame path's view of the panel: 800x480, four bits a pixel (the even
 * column in the high half of a byte), each a place in the driver's palette. */
#define EPD_WIDTH      800
#define EPD_HEIGHT     480
#define EPD_BUF_BYTES  ((EPD_WIDTH * EPD_HEIGHT) / 2)
#define EPD_COL_BLACK  0x0   /* ink */
#define EPD_COL_WHITE  0x1   /* paper */
#define EPD_COL_RED    0x2   /* the red of the mark */

#define TESSERAE_DEVICE_MODEL  "Elecrow_CrowPanel_Advance_70"
/* The board's own entry in the server's hardware catalogue, which is what
 * tells the server the glass is lit and in colour. A server without the
 * entry refuses a first pairing. */
#define TESSERAE_DEVICE_KIND   "elecrow_crowpanel_advance_70"
#define TESSERAE_RELAY_MODEL   "esp32_client"
#define TESSERAE_RELAY_GAMUT   "rgb16"

#define MCU_TIER_S3_OCTAL_PSRAM 1
#define PANEL_DRIVER_ST7701_RGB 1
