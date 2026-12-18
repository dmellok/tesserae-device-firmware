/*
 * Board: Guition JC8012P4A1, a 10.1" lit glass on an ESP32-P4, sold as an
 * "ESP32-P4 10.1 inch 800x1280 capacitive touch" development board (some
 * listings say it runs Xiaozhi).
 *
 *   - MCU:   ESP32-P4, 32 MB PSRAM (200 MHz on v1.3, 250 MHz on v3.2),
 *            16 MB flash, native USB
 *            (USB-Serial/JTAG on the USB-C socket)
 *   - Wi-Fi: an ESP32-C6 beside it, on SDIO, driven with Espressif's
 *            ESP-Hosted. The P4 has no radio of its own
 *   - Panel: 10.1" 800x1280 colour IPS LCD, JD9365 controller (it answers
 *            93 65 04), on two MIPI-DSI lanes
 *   - Touch: GSL3680 capacitive at 0x40 on the board's I2C bus. It is given
 *            its firmware at every start, which takes about a second
 *
 * Unlike the reTerminal D1001 there is no port expander: the panel's and the
 * touch layer's resets are the chip's own pins, and the backlight is a PWM
 * pin with nothing to switch on first.
 *
 * V3: The chip, flash, PSRAM, panel ID, touch chip and
 * the SDIO pins of the Wi-Fi chip were read from the first unit's own factory
 * firmware as it started (2026-12-11). The panel's set-up commands were read
 * out of that firmware's flash; they are the same, command for command, as
 * the "V3" panel in the espcontrol project's ESPHome definition of this board
 * (github.com/jtenniswood/espcontrol), whose timings are used here.
 * V1: original ESPHome model "JC8012P4A1", EspControl v2.18.1 on a v1.3 P4.
 * Chip revision alone cannot distinguish this panel from V2.
 * The backlight, touch and
 * panel-reset pins agree between espcontrol and ESPHome's own GSL3670 touch
 * model for this board.
 *
 * Not used yet: the speaker and microphone (ES8311), the camera (OV02C10 on
 * MIPI-CSI) and the card slot.
 */
#pragma once

/* A lit glass: colour, a backlight, no picture without power. See lit_glass.h. */
#define BOARD_LIT_GLASS 1
/* The panel's memory is the chip's own, so pixels stay in the chip's order. */
#define LIT_GLASS_NATIVE_ORDER 1
/* The whole glass in one band: 2 MB of the 32 MB of PSRAM. */
#define LIT_BAND_ROWS 800
/* The touch layer is read on its own task: its driver talks for a
 * millisecond or two a reading, and its start-up takes a second. */
#define LIT_TOUCH_TASK 1
/* Each change goes onto the glass whole, between two of the panel's readings
 * of its frame, so nothing that moves tears (native_run_lit.c). */
#define LIT_TEAR_FREE 1
/* The panel shows a frame held in the chip's memory, so a camera's rows can
 * be written straight into it. */
#define LIT_GLASS_ROWS 1
/* Pages kept built, each with a picture of itself (tn_keep_pages). */
#define LIT_KEEP_PAGES 6
/* A playing camera is fetched by a task of its own (native_net.c). */
#define LIT_CAMERA_TASK 1
/* The pixel accelerator scales a camera's frame onto the panel in one pass. */
#define LIT_GLASS_SCALED 1
/* A page slides by the panel reading from further along two frames end to
 * end (lit_glass_slide_begin; the esp_lcd patch). */
#define LIT_GLASS_SLIDE 1

/* The panel as it is made: 800 across and 1280 down, upright. */
#define LCD_PANEL_W        800
#define LCD_PANEL_H        1280
#define LCD_DSI_LANES      2
#define LCD_DSI_LDO_CHAN   3      /* the chip's own regulator that feeds the DSI PHY */
#define LCD_DSI_LDO_MV     2500
#define LCD_HSYNC_PULSE    20
#define LCD_HSYNC_BACK     20
#define LCD_HSYNC_FRONT    40
#define LCD_VSYNC_PULSE    4
#define LCD_PIN_BACKLIGHT  23     /* PWM, more is brighter */
#define LCD_BACKLIGHT_HZ   20000  /* above hearing: at 1 kHz a backlight can sing */
#define LCD_PIN_RESET      27     /* low: in reset */
#if defined(TESSERAE_BOARD_GUITION_JC8012P4A1_V1)
#define LCD_DSI_LANE_MBPS  1000
#define LCD_DPI_MHZ        60     /* 880 x 1312 a frame: 52 frames a second */
#define LCD_VSYNC_BACK     8
#define LCD_VSYNC_FRONT    20
#define JD9365_SETUP_GUITION_V1 1
#define TESSERAE_DEVICE_MODEL  "Guition_JC8012P4A1_V1"
#define TESSERAE_DEVICE_KIND   "guition_jc8012p4a1_v1"
#else
#define LCD_DSI_LANE_MBPS  840
#define LCD_DPI_MHZ        70     /* 880 x 1324 a frame: 60 frames a second */
#define LCD_VSYNC_BACK     10
#define LCD_VSYNC_FRONT    30
#define JD9365_SETUP_GUITION_V3 1
#define TESSERAE_DEVICE_MODEL  "Guition_JC8012P4A1"
#endif

/* Held with its camera at the top the glass lies down, 1280 wide, and that is
 * how the page is drawn. The panel's first corner is then the bottom left,
 * the other way round from the D1001: the page's x, y is the panel's column
 * 799 - y in row x (ramps seen through a camera, 2026-12-11). */
#define LCD_TURN_CCW 1

/* The touch layer's bus, which the audio codec and the camera share. */
#define TOUCH_I2C_PORT  0
#define TOUCH_I2C_SDA   7
#define TOUCH_I2C_SCL   8
#define TOUCH_PIN_RESET 22   /* low: in reset */
/* The touch chip answers in the panel's own pixels, 0 to 800 across the
 * short side (0 at the top of the glass) and 0 to 1280 along the long one (0
 * at the left): four corner taps on the first unit, 2026-12-11. ESPHome's
 * calibration for this board (20 to 880, 20 to 1648) put the right edge of
 * the glass at 975. Mirrored across, the panel's x runs the way its pixels
 * do, and the page's x, y is the reading's y, x. */
#define TOUCH_RAW_X_MIN 0
#define TOUCH_RAW_X_MAX 800
#define TOUCH_RAW_Y_MIN 0
#define TOUCH_RAW_Y_MAX 1280
#define TOUCH_MIRROR_X 1

/* The frame path's view of the panel: lying down, four bits a pixel (the
 * even column in the high half of a byte), each a place in the driver's
 * palette. */
#define EPD_WIDTH      1280
#define EPD_HEIGHT     800
#define EPD_BUF_BYTES  ((EPD_WIDTH * EPD_HEIGHT) / 2)
#define EPD_COL_BLACK  0x0   /* ink */
#define EPD_COL_WHITE  0x1   /* paper */
#define EPD_COL_RED    0x2   /* the red of the mark */

#define TESSERAE_RELAY_MODEL   "esp32_client"
#define TESSERAE_RELAY_GAMUT   "rgb16"

#define MCU_TIER_S3_OCTAL_PSRAM 1   /* as roomy as that tier and more: 32 MB of PSRAM */
#define PANEL_DRIVER_JD9365_DSI 1
