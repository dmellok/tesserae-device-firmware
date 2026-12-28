/*
 * Board: Elecrow CrowPanel 7.0 (DIS08070H, "ESP32 Display 7.0 inch HMI",
 * the Basic one), a 7" lit touch glass. Written for board version 3.0.
 * Not the CrowPanel Advance 7.0, which is wired differently and has a
 * board file of its own (elecrow_crowpanel_advance_70.h).
 *
 *   - MCU:   ESP32-S3-WROOM-1-N4R8 (4 MB flash, 8 MB octal PSRAM). The USB
 *            socket goes to a CH340C serial bridge on UART0. The chip's own
 *            USB pins carry the I2C bus (see below)
 *   - Panel: 7" 800x480 TN colour LCD (LI0704122Z; EK9716BD3 and EK73002ACGB
 *            drivers) on sixteen parallel RGB lines. It needs no set-up
 *            commands. Its reset and its 3.3 V follow the chip's own reset
 *            line, so there is nothing to do for either
 *   - Touch: GT911 capacitive on the shared I2C bus, at 0x5D
 *   - Backlight: a pin, GPIO2, to the enable of an MT9201 LED driver. High
 *            is on; dimmed by PWM
 *   - A PCA9557 on the same bus at 0x18, new in version 3.0. It holds the
 *     touch layer's reset (IO0) and its interrupt line (IO1). This is what
 *     Elecrow's page calls the "touch timing control" that version 3.0
 *     adds: before the touch layer is spoken to, both are driven low, the
 *     reset is let go after 20 ms, and the interrupt line is given back
 *     100 ms later. Held low through the reset, the interrupt line is how a
 *     GT911 is told to answer at 0x5D. IO2 and IO3 are drawn to the panel's
 *     reset and power switch through links the schematic marks as not
 *     fitted; they are driven high, as Elecrow's examples leave them, which
 *     is "out of reset" and "powered" if a board does have the links.
 *   - Speaker amplifier (I2S on GPIO17, 18, 42), card slot (GPIO10 to 13),
 *     the GPIO38 socket, battery charger: not used.
 *
 * NOT SEEN ON A UNIT. This was written without the board on the desk, from
 * Elecrow's own sources read on 2026-12-18:
 *   - github.com/Elecrow-RD/CrowPanel-7.0-HMI-ESP32-Display-800x480 (at
 *     commit 5091413): the version 3.0 schematic of 2024-04-20 under
 *     Eagle_SCH&PCB/V3.0, read net by net, for every pin here, the
 *     PCA9557's address and what its pins hold; the version 3.0 examples
 *     under example/V3.0 (Arduino Course/LVGL_Arduino7.0, ESP_IDF
 *     LVGL_Control_LED_70 and ESPHome basic-hmi-70inch.yaml) for the timing,
 *     the touch reset steps, which way a touch reads and the backlight;
 *   - the panel's specification in the same repository (Datasheet), for its
 *     clock range;
 *   - Elecrow's wiki page for the board (elecrow.com/wiki, "CrowPanel ESP32
 *     HMI 7.0-inch Display"), which names the module and says what version
 *     3.0 added.
 * ESPHome has no model of its own for this board to check against. The
 * ESPHome configurations Elecrow publishes for it agree with the schematic
 * on the pins and with the examples on the porches, but for one, which
 * swaps two of the blue lines (GPIO5 and GPIO7); the schematic and the
 * other examples are followed here. A first unit has to settle: that the picture is steady at this
 * clock and its colours are right, that the light comes on and dims, that a
 * touch lands under the finger and not in the opposite corner, and how much
 * of the chip's own memory is left with a glass this wide.
 *
 * Other board versions. The schematics of versions 1.0, 2.0 and 3.1 give
 * the picture, the bus and the backlight the same pins as 3.0, and 3.1 the
 * same PCA9557. Versions 1.0 and 2.0 have no PCA9557: their touch layer's
 * interrupt line goes to GPIO38, and on 2.0 its reset is tied to the
 * chip's. The driver asks the bus for the PCA9557 and carries on without
 * one, and looks for the touch layer at both of its addresses, so the one
 * build may serve them all. None of that has been tried either.
 *
 * Four megabytes of flash hold one copy of the firmware and the scene
 * (partitions_4m_native.csv), so there is no update over the air: a new
 * version goes on by cable.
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

/* The picture: timing lines, then blue, green and red, low bit first (blue
 * 3 to 7, green 2 to 7, red 3 to 7; the panel's lower lines are not wired).
 * GPIO0 is also
 * the BOOT button: it is the clock once the board has started. */
#define LCD_PIN_DE      41
#define LCD_PIN_VSYNC   40
#define LCD_PIN_HSYNC   39
#define LCD_PIN_PCLK    0
#define LCD_PINS_DATA   { 15, 7, 6, 5, 4,   9, 46, 3, 8, 16, 1,   14, 21, 47, 48, 45 }
/* Elecrow's ESP-IDF example for version 3.0, which drives the panel the way
 * this driver does: 16 MHz, about 33 pictures a second, pixels taken on the
 * clock's fall. Their other examples run 15, 20 and 24 MHz with these same
 * porches, which are the panel specification's typical ones (928 clocks a
 * line, 525 lines). That specification gives 20 MHz as the least: if the
 * picture is unsteady or flickers on a unit, 20 MHz is the first thing to
 * try. */
#define LCD_PCLK_HZ     (16 * 1000 * 1000)
#define LCD_PCLK_ACTIVE_NEG 1
#define LCD_HSYNC_PULSE 48
#define LCD_HSYNC_BACK  40
#define LCD_HSYNC_FRONT 40
#define LCD_VSYNC_PULSE 31
#define LCD_VSYNC_BACK  13
#define LCD_VSYNC_FRONT 1
/* Elecrow's examples turn the picture not at all, and turn a touch twice
 * (once in the touch library, once after it), which is not at all. So both
 * are taken as they come. If a touch lands in the opposite corner on a
 * unit, TOUCH_ROTATE_180 becomes 1. */
#define LCD_ROTATE_180   0
#define TOUCH_ROTATE_180 0
/* Ten rows, as Elecrow's ESP-IDF example has it: a row is 800 pixels, and
 * the two bounce buffers are the chip's own memory (16 KB each at ten
 * rows). */
#define LCD_BOUNCE_ROWS 10
/* A plain RGB panel: nothing to send it before the picture. */
#define LCD_SETUP_NONE  1
#define LCD_PANEL_NAME  "LCD on RGB lines (800x480, colour; frames in a 16-colour palette)"

/* The backlight, on a pin. 1220 Hz is what Elecrow's ESPHome configurations
 * dim this board at; their ESP-IDF example names 300 Hz and only ever runs
 * it at full. */
#define LCD_PIN_BL      2
#define LCD_BL_HZ       1220

/* The shared I2C bus: the PCA9557, the touch layer, and two sockets.
 * GPIO19 and GPIO20 are the chip's USB pins, so the chip's USB port is
 * never used: the console is UART0 alone
 * (sdkconfig.no-usb-console.defaults). */
#define BOARD_I2C_PORT  0
#define BOARD_I2C_SDA   19
#define BOARD_I2C_SCL   20
#define BOARD_I2C_HZ    400000
#define BOARD_USB_SERIAL_JTAG_ABSENT 1

/* The touch layer's reset and interrupt lines, on the PCA9557 that version
 * 3.0 added. Pin places from the version 3.0 schematic. */
#define TOUCH_RESET_PCA_ADDR  0x18
#define TOUCH_RESET_PCA_RST   (1 << 0)
#define TOUCH_RESET_PCA_INT   (1 << 1)

/* The frame path's view of the panel: 800x480, four bits a pixel (the even
 * column in the high half of a byte), each a place in the driver's palette. */
#define EPD_WIDTH      800
#define EPD_HEIGHT     480
#define EPD_BUF_BYTES  ((EPD_WIDTH * EPD_HEIGHT) / 2)
#define EPD_COL_BLACK  0x0   /* ink */
#define EPD_COL_WHITE  0x1   /* paper */
#define EPD_COL_RED    0x2   /* the red of the mark */

#define TESSERAE_DEVICE_MODEL  "Elecrow_CrowPanel_70"
/* The board's own entry in the server's hardware catalogue, which is what
 * tells the server the glass is lit and in colour. A server without the
 * entry refuses a first pairing. */
#define TESSERAE_DEVICE_KIND   "elecrow_crowpanel_70"
#define TESSERAE_RELAY_MODEL   "esp32_client"
#define TESSERAE_RELAY_GAMUT   "rgb16"

#define MCU_TIER_S3_OCTAL_PSRAM 1
#define PANEL_DRIVER_ST7701_RGB 1
