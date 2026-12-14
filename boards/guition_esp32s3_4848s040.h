/*
 * Board: Guition ESP32-S3-4848S040, a 4" square lit glass (sold as a wall
 * switch, with up to three relays).
 *
 *   - MCU:   ESP32-S3 module with 16 MB flash and 8 MB octal PSRAM. The USB
 *            socket goes to a serial bridge on UART0: the chip's own USB pins
 *            are used for the picture and the touch bus (see below)
 *   - Panel: 4" 480x480 colour LCD, ST7701S controller. The picture goes over
 *            sixteen parallel RGB lines; the controller is set up once over a
 *            three-wire serial bus (nine-bit words, no D/C line)
 *   - Touch: GT911 capacitive on an I2C bus of its own, with neither its
 *            reset nor its interrupt line brought to the chip
 *   - Backlight: a pin, dimmed by PWM
 *   - Relays on GPIO40, GPIO2 and GPIO1 (low is on). Not used.
 *
 * NOT SEEN ON A UNIT. This was written without the board on the desk. The
 * pins, the timing and the start-up commands are ESPHome's: its model
 * GUITION-4848S040 (esphome/components/mipi_rgb/models/guition.py, on the
 * shared ST7701S table in st7701s.py) and the device page
 * devices.esphome.io/devices/guition-esp32-s3-4848s040, both read on
 * 2026-12-14. Where the two disagree it is said below. What a first unit
 * has to settle: which way up the picture is, whether a touch lands where
 * the finger is, the colours (a negative picture means the inversion
 * command is the wrong one), and whether the backlight dims without
 * flicker.
 *
 * The board draws its own screen (the native UI, native_run_lit.c). For the
 * frame path it stands in as a panel of four bits a pixel, as the Waveshare
 * ESP32-S3-Touch-LCD-4 does, whose driver this shares (st7701_rgb.c).
 */
#pragma once

/* A lit glass: colour, a backlight, no picture without power. See lit_glass.h.
 * The settings below are the Waveshare 4 inch's, which has the same chip,
 * memory, panel size and driver; its board file says what each is for. None
 * has been measured on this board. */
#define BOARD_LIT_GLASS 1
#define LIT_GLASS_NATIVE_ORDER 1
#define LIT_BAND_ROWS 480
#define LIT_TOUCH_TASK 1
#define LIT_TEAR_FREE 1
#define LIT_GLASS_ROWS 1
#define LIT_KEEP_PAGES 3

/* The picture: timing lines, then blue, green and red, low bit first. */
#define LCD_PIN_DE      18
#define LCD_PIN_VSYNC   17
#define LCD_PIN_HSYNC   16
#define LCD_PIN_PCLK    21
#define LCD_PINS_DATA   { 4, 5, 6, 7, 15,   8, 20, 3, 46, 9, 10,   11, 12, 13, 14, 0 }
/* The timing on ESPHome's device page for this board: about 46 pictures a
 * second. Its newer model keeps the 12 MHz clock but takes the porches of
 * its shared table (pulse 10, back 10, front 20 across; pulse 10 down). */
#define LCD_PCLK_HZ     (12 * 1000 * 1000)
#define LCD_HSYNC_PULSE 8
#define LCD_HSYNC_BACK  20
#define LCD_HSYNC_FRONT 10
#define LCD_VSYNC_PULSE 8
#define LCD_VSYNC_BACK  10
#define LCD_VSYNC_FRONT 10
/* ESPHome's model mirrors the picture both ways for this board, which is
 * half a turn, and names no change for touch. So the picture is turned here
 * and a touch is taken as the controller reads it. A guess until a unit is
 * seen: if the picture is upside down, make the first 0; if a touch lands
 * in the opposite corner, make the second the same as the first. */
#define LCD_ROTATE_180   1
#define TOUCH_ROTATE_180 0
#define LCD_BOUNCE_ROWS 20
/* This panel's start-up commands, not the Waveshare's (st7701_rgb.c). */
#define LCD_SETUP_GUITION_4848S040 1

/* The controller's set-up bus. */
#define LCD_PIN_SPI_CS  39
#define LCD_PIN_SPI_SCL 48
#define LCD_PIN_SPI_SDA 47

/* The backlight, on a pin. ESPHome's device page drives it at 150 Hz, which
 * is slow for a backlight; it is kept because that is what is known to dim
 * this board. */
#define LCD_PIN_BL      38
#define LCD_BL_HZ       150

/* The touch bus. GPIO19 is one of the chip's USB pins (GPIO20, the other,
 * carries a green line), so the chip's USB port is never used: the console
 * is UART0 alone (sdkconfig.no-usb-console.defaults). */
#define BOARD_I2C_PORT  0
#define BOARD_I2C_SDA   19
#define BOARD_I2C_SCL   45
#define BOARD_I2C_HZ    400000
#define BOARD_USB_SERIAL_JTAG_ABSENT 1

/* The frame path's view of the panel: 480x480, four bits a pixel (the even
 * column in the high half of a byte), each a place in the driver's palette. */
#define EPD_WIDTH      480
#define EPD_HEIGHT     480
#define EPD_BUF_BYTES  ((EPD_WIDTH * EPD_HEIGHT) / 2)
#define EPD_COL_BLACK  0x0   /* ink */
#define EPD_COL_WHITE  0x1   /* paper */
#define EPD_COL_RED    0x2   /* the red of the mark */

#define TESSERAE_DEVICE_MODEL  "Guition_ESP32S3_4848S040"
/* The board's own entry in the server's hardware catalogue, which is what
 * tells the server the glass is lit and in colour. A server without the
 * entry refuses a first pairing. */
#define TESSERAE_DEVICE_KIND   "guition_esp32s3_4848s040"
#define TESSERAE_RELAY_MODEL   "esp32_client"
#define TESSERAE_RELAY_GAMUT   "rgb16"

#define MCU_TIER_S3_OCTAL_PSRAM 1
#define PANEL_DRIVER_ST7701_RGB 1
