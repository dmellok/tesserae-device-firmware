/*
 * Board: Waveshare ESP32-S3-Touch-LCD-4, a 4" square lit glass.
 *
 *   - MCU:   ESP32-S3-WROOM-1-N16R8 (16 MB flash, 8 MB octal PSRAM), native USB
 *   - Panel: 4" 480x480 colour LCD, ST7701 controller. The picture goes over
 *            sixteen parallel RGB lines; the controller is set up once over a
 *            three-wire serial bus (nine-bit words, no D/C line)
 *   - Touch: GT911 capacitive on the shared I2C bus
 *   - Helper chip on the same bus that holds the panel's and the touch layer's
 *     reset lines and the backlight. Which chip depends on the board revision,
 *     and the driver finds out by asking the bus:
 *       V4       CH32V003 at 0x24: resets, power hold, buzzer, backlight PWM
 *       V2, V3   TCA9554 at 0x20: resets, backlight on or off, buzzer
 *     V1 puts its TCA9554 on GPIO8/9, which later revisions use for the
 *     picture. It is not supported.
 *
 * Seen working on a revision 4 unit (2026-12-07): picture, backlight, touch.
 * Revisions 2 and 3 have not been tried. The pins, the start-up commands and
 * the CH32V003's registers are from Waveshare's own sources: the V4 schematic
 * notes and examples (github.com/waveshareteam/ESP32-S3-Touch-LCD-4) and their
 * board support component (waveshare/esp32_s3_touch_lcd_4 3.0.0). The TCA9554
 * pin table is from their documentation page for the older revisions. Where
 * those sources disagree with each other it is said below.
 *
 * The board draws its own screen (the native UI, native_run_lit.c). For the
 * frame path it stands in as a panel of four bits a pixel, each a place in a
 * short palette the driver holds, which is what the setup screens are drawn
 * in. No server renderer makes a frame for it yet.
 */
#pragma once

/* A lit glass: colour, a backlight, no picture without power. See lit_glass.h. */
#define BOARD_LIT_GLASS 1
/* The panel's memory is the chip's own, so pixels stay in the chip's byte
 * order and the loop does not turn them round for a serial bus. */
#define LIT_GLASS_NATIVE_ORDER 1
/* The whole glass in one band: LVGL works a soft shadow out again for every
 * band it crosses, and a page of raised keys drew in 247 ms this way against
 * 319 ms in bands of 40 rows (measured on the unit). The band is in PSRAM. */
#define LIT_BAND_ROWS 480
/* The touch layer is read on its own task (native_run_lit.c): its bus is the
 * I2C one, which more than one task may use, and a tap must not wait on the
 * renderer. */
#define LIT_TOUCH_TASK 1
/* Each change goes onto the glass whole, between two of the panel's readings
 * of its frame, so nothing that moves tears (native_run_lit.c). Needs the
 * band to be the whole glass, above, and the panel's pixel order. */
#define LIT_TEAR_FREE 1
/* The panel shows a frame held in the chip's memory, so a camera's rows can
 * be written straight into it. */
#define LIT_GLASS_ROWS 1
/* Pages kept built, each with a picture of itself, so turning to one is a
 * copy and not a page built and drawn (tn_keep_pages): a picture of the glass is 450 KB of its 8 MB of PSRAM; the pages' objects come out of internal memory, which is short. */
#define LIT_KEEP_PAGES 3

/* The picture: timing lines, then blue, green and red, low bit first. */
#define LCD_PIN_DE      40
#define LCD_PIN_VSYNC   39
#define LCD_PIN_HSYNC   38
#define LCD_PIN_PCLK    41
#define LCD_PINS_DATA   { 5, 45, 48, 47, 21,   14, 13, 12, 11, 10, 9,   46, 3, 8, 18, 17 }
/* The timing Espressif's ST7701 component gives a 480x480 panel, which is
 * what Waveshare's support component uses: 60 pictures a second. */
#define LCD_PCLK_HZ     (16 * 1000 * 1000)
#define LCD_HSYNC_PULSE 10
#define LCD_HSYNC_BACK  10
#define LCD_HSYNC_FRONT 20
#define LCD_VSYNC_PULSE 10
#define LCD_VSYNC_BACK  10
#define LCD_VSYNC_FRONT 10
/* The glass sits the other way up from the controller's first pixel: seen
 * on a revision 4 unit (2026-12-07), the colour bars ran right to left
 * until turned. Picture and touch are both turned half a turn. */
#define LCD_ROTATE_180  1
/* Rows the driver carries from PSRAM to the lines through internal RAM, so
 * the picture holds still while Wi-Fi and flash are busy. */
#define LCD_BOUNCE_ROWS 20

/* The controller's set-up bus. GPIO1 and GPIO2 are also the SD card's command
 * and clock; nothing here uses the card. */
#define LCD_PIN_SPI_CS  42
#define LCD_PIN_SPI_SCL 2
#define LCD_PIN_SPI_SDA 1

/* The shared I2C bus: helper chip, touch, and a PCF85063 clock at 0x51. */
#define BOARD_I2C_PORT  0
#define BOARD_I2C_SDA   15
#define BOARD_I2C_SCL   7
#define BOARD_I2C_HZ    400000

/* V4's helper, a CH32V003 with a register map of Waveshare's own. */
#define HELPER_CH32_ADDR     0x24
#define HELPER_CH32_TP_RST   (1 << 1)
#define HELPER_CH32_LCD_RST  (1 << 3)
#define HELPER_CH32_SYS_EN   (1 << 5)   /* holds the board on when it runs from a battery */
#define HELPER_CH32_BUZZER   (1 << 6)
/* Which way the backlight number runs. Waveshare's sources disagree: their
 * expander example sends 255 for full light, their support component 3.0.0
 * sends 0. Seen on a revision 4 unit (2026-12-07): 0 is full light. */
#define HELPER_CH32_PWM_INVERT 1

/* V2 and V3's helper, a TCA9554. Pin places from the documentation's table. */
#define HELPER_TCA_ADDR      0x20
#define HELPER_TCA_TP_RST    (1 << 0)
#define HELPER_TCA_BL_EN     (1 << 1)
#define HELPER_TCA_LCD_RST   (1 << 2)
#define HELPER_TCA_BUZZER    (1 << 5)

/* Touch. The interrupt line is on GPIO16 on the older revisions, where its
 * level at reset picks the controller's address; V4's support code does not
 * name it. The driver holds it low through the reset and then asks at both
 * addresses, so either wiring is found. The ESP32-S3-LCD-4 (no touch layer)
 * runs the same build and simply has no finger. */
#define TOUCH_PIN_INT   16

/* The frame path's view of the panel: 480x480, four bits a pixel (the even
 * column in the high half of a byte), each a place in the driver's palette. */
#define EPD_WIDTH      480
#define EPD_HEIGHT     480
#define EPD_BUF_BYTES  ((EPD_WIDTH * EPD_HEIGHT) / 2)
#define EPD_COL_BLACK  0x0   /* ink */
#define EPD_COL_WHITE  0x1   /* paper */
#define EPD_COL_RED    0x2   /* the red of the mark */

#define TESSERAE_DEVICE_MODEL  "Waveshare_ESP32S3_Touch_LCD_4"
/* The board's own entry in the server's hardware catalogue (server 0.524.0),
 * which is what tells the server the glass is lit and in colour: its preview
 * and its editor draw the page as the glass does, not cut to black and white.
 * A server that knows the board under the generic kind moves it on the next
 * register; a server without the entry refuses a first pairing. */
#define TESSERAE_DEVICE_KIND   "waveshare_esp32s3_touch_lcd_4"
#define TESSERAE_RELAY_MODEL   "esp32_client"
#define TESSERAE_RELAY_GAMUT   "rgb16"

#define MCU_TIER_S3_OCTAL_PSRAM 1
#define PANEL_DRIVER_ST7701_RGB 1
