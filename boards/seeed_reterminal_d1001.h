/*
 * Board: Seeed Studio reTerminal D1001, an 8" lit glass that lies down.
 *
 *   - MCU:   ESP32-P4 (two cores at 360 MHz, 32 MB PSRAM in the package),
 *            32 MB flash, native USB (USB-Serial/JTAG on the USB-C socket)
 *   - Wi-Fi: an ESP32-C6 beside it, on SDIO, driven with Espressif's
 *            ESP-Hosted. The P4 has no radio of its own
 *   - Panel: 8" 800x1280 colour LCD, JD9365 controller, on two MIPI-DSI lanes
 *   - Touch: GSL3670 capacitive on its own I2C bus. It is given its firmware
 *            at every start, which takes about a second
 *   - A PCA9535 on the other I2C bus holds the board's power latch, the
 *     panel's power and reset, the backlight's power and the touch reset
 *
 * Seen working on a sample (ESP32-P4 revision 1.3, 2026-12-08): picture,
 * backlight, touch, and Wi-Fi through the C6. The pins, the panel's timings
 * and its start-up commands are from Seeed's own sources: their board support
 * code (github.com/Seeed-Studio/reTerminal-D1001) and the schematic of
 * 2025/10/15. Their repository holds two sets of panel timings; the one their
 * driver uses is the one here.
 *
 * Not used yet: the battery (read by ADC on this generation, by a BQ27220 on
 * a later one), the speaker and microphones (ES8311, ES7210), the camera, the
 * card slot, the clock (PCF8563 at 0x51), the motion sensor, the LEDs and the
 * mini-PCIe slot.
 *
 * The board draws its own screen (the native UI, native_run_lit.c). For the
 * frame path it stands in as a panel of four bits a pixel, each a place in a
 * short palette the driver holds, which is what the setup screens are drawn
 * in. No server renderer makes a frame for it yet.
 */
#pragma once

/* A lit glass: colour, a backlight, no picture without power. See lit_glass.h. */
#define BOARD_LIT_GLASS 1
/* The panel's memory is the chip's own, so pixels stay in the chip's order. */
#define LIT_GLASS_NATIVE_ORDER 1
/* The whole glass in one band: 2 MB of the 32 MB of PSRAM, and LVGL works a
 * soft shadow out once and not once for every band it crosses. */
#define LIT_BAND_ROWS 800
/* The touch layer is read on its own task: its driver talks for a
 * millisecond or two a reading, and its start-up takes a second. */
#define LIT_TOUCH_TASK 1
/* Each change goes onto the glass whole, between two of the panel's readings
 * of its frame, so nothing that moves tears (native_run_lit.c). Needs the
 * band to be the whole glass, above, and the panel's pixel order. */
#define LIT_TEAR_FREE 1
/* The panel shows a frame held in the chip's memory, so a camera's rows can
 * be written straight into it. */
#define LIT_GLASS_ROWS 1
/* Pages kept built, each with a picture of itself, so turning to one is a
 * copy and not a page built and drawn (tn_keep_pages): 32 MB of PSRAM: a picture of the glass is 2 MB. */
#define LIT_KEEP_PAGES 6
/* A playing camera is fetched by a task of its own, so the next frame is on
 * its way while the last is shown (native_net.c). */
#define LIT_CAMERA_TASK 1
/* Its pixel accelerator scales a camera's frame to its place and turns it
 * onto the panel in one pass, when nothing lies over it (lit_glass_scaled). */
#define LIT_GLASS_SCALED 1
/* The panel reads its frame from two frames end to end in PSRAM, from
 * anywhere along them: a page slides by the panel reading from further
 * along, not by the page being written onto the glass at each step
 * (lit_glass_slide_begin; the esp_lcd patch). 2 MB more than one frame. */
#define LIT_GLASS_SLIDE 1

/* The panel as it is made: 800 across and 1280 down, upright. */
#define LCD_PANEL_W        800
#define LCD_PANEL_H        1280
#define LCD_DSI_LANES      2
#define LCD_DSI_LANE_MBPS  1000
#define LCD_DSI_LDO_CHAN   3      /* the chip's own regulator that feeds the DSI PHY */
#define LCD_DSI_LDO_MV     2500
#define LCD_DPI_MHZ        60
#define LCD_HSYNC_PULSE    20
#define LCD_HSYNC_BACK     20
#define LCD_HSYNC_FRONT    40
#define LCD_VSYNC_PULSE    4
#define LCD_VSYNC_BACK     30
#define LCD_VSYNC_FRONT    30
#define LCD_PIN_BACKLIGHT  14     /* PWM, 1 kHz as Seeed's code has it, more is brighter */

/* Held with the camera at the top the glass lies down, 1280 wide, and that
 * is how the page is drawn. The panel's first corner is then the top right:
 * its x runs down the glass and its y from right to left (seen on the
 * sample, 2026-12-08). So a page's point x, y is the panel's y, 1279 - x. */

/* The shared I2C bus: the expander, the clock, the motion sensor, the audio. */
#define BOARD_I2C_PORT  1
#define BOARD_I2C_SDA   20
#define BOARD_I2C_SCL   21
#define BOARD_I2C_HZ    400000
/* The touch layer's own bus (the camera is on it too). */
#define TOUCH_I2C_PORT  0
#define TOUCH_I2C_SDA   37
#define TOUCH_I2C_SCL   38

/* The PCA9535 at 0x20 and what its pins hold. */
#define EXPANDER_ADDR          0x20
#define EXPANDER_LCD_POWER     (1u << 0)
#define EXPANDER_LCD_RESET     (1u << 2)
#define EXPANDER_LIGHT_POWER   (1u << 7)
#define EXPANDER_POWER_HOLD    (1u << 8)    /* the 3V3 latch: high, or the board drops out when the button is let go */
#define EXPANDER_CHARGE_OFF    (1u << 10)   /* low: the battery charges */
#define EXPANDER_TOUCH_RESET   (1u << 12)   /* low: in reset */

/* The frame path's view of the panel: lying down, four bits a pixel (the
 * even column in the high half of a byte), each a place in the driver's
 * palette. */
#define EPD_WIDTH      1280
#define EPD_HEIGHT     800
#define EPD_BUF_BYTES  ((EPD_WIDTH * EPD_HEIGHT) / 2)
#define EPD_COL_BLACK  0x0   /* ink */
#define EPD_COL_WHITE  0x1   /* paper */
#define EPD_COL_RED    0x2   /* the red of the mark */

#define TESSERAE_DEVICE_MODEL  "Seeed_reTerminal_D1001"
/* The board's own entry in the server's hardware catalogue (server 0.533.0),
 * which is what tells the server the glass is lit and in colour. A server
 * without the entry refuses a first pairing. */
#define TESSERAE_DEVICE_KIND   "seeed_reterminal_d1001"
#define TESSERAE_RELAY_MODEL   "esp32_client"
#define TESSERAE_RELAY_GAMUT   "rgb16"

#define MCU_TIER_S3_OCTAL_PSRAM 1   /* as roomy as that tier and more: 32 MB of PSRAM */
#define PANEL_DRIVER_JD9365_DSI 1
