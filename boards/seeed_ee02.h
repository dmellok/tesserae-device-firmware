/*
 * Board: Seeed Studio XIAO ePaper Driver Board EE02
 *   - MCU:   XIAO ESP32-S3 Plus (ESP32-S3 + PSRAM), native USB (no CH340)
 *   - Panel: 13.3" T133A01 or 7.09" GDEB0709E01, dual-chip Spectra-6
 *
 * Both use the E1004's init registers and left/right frame split. The 7.09"
 * kit releases both selects before BUSY and sleeps via the primary controller.
 * https://wiki.seeedstudio.com/7inch09_epaper_kit_with_esp_idf/
 *
 * Pin map from Seeed_GFX
 * (User_Setups/EPaper_Board_Pins_Setups.h, USE_XIAO_EPAPER_DISPLAY_BOARD_EE02):
 *   TFT_CS=44 (CS_M), TFT_CS1=41 (CS_S), TFT_DC=10, TFT_BUSY=4, TFT_RST=38,
 *   TFT_ENABLE=43, SCLK=D8=GPIO7, MOSI=D10=GPIO9.
 *
 * NOTE: CS_M (44) and EN (43) are the ESP32-S3 UART0 TX/RX pins. This env's
 * sdkconfig (sdkconfig.usbjtag.defaults, wired via platformio.ini) moves the
 * console to USB-Serial-JTAG so UART0 doesn't fight the panel.
 *
 * Frame is the same 960000-byte 1200x1600 4bpp Spectra layout as the E1004, so
 * the server reuses that renderer under TESSERAE_DEVICE_KIND below.
 */
#pragma once

/* ------------------------------------------------------------------ */
/* Panel pin map (dual controller, SPI2) -- Seeed EE02 GPIO numbers     */
/* ------------------------------------------------------------------ */
#define EPD_PIN_SCLK   7    /* XIAO D8  */
#define EPD_PIN_MOSI   9    /* XIAO D10 */
#define EPD_PIN_CS_M   44   /* TFT_CS  -> primary controller  (left half)  */
#define EPD_PIN_CS_S   41   /* TFT_CS1 -> second controller   (right half) */
#define EPD_PIN_DC     10
#define EPD_PIN_RST    38
#define EPD_PIN_BUSY   4    /* active low: 0 = busy */
#define EPD_PIN_PWR    43   /* TFT_ENABLE: active-high panel power enable   */

#define EPD_SPI_HOST   SPI2_HOST
#define EPD_SPI_HZ     (10 * 1000 * 1000)

/* Panel geometry. Portrait-native 1200x1600, 4bpp packed dual-controller. */
#define EPD_WIDTH      1200
#define EPD_HEIGHT     1600
#define EPD_BUF_BYTES  ((EPD_WIDTH * EPD_HEIGHT) / 2)   /* 4bpp packed = 960000 */

/* 6-colour Spectra palette indices (nibble values). Matches the E1004. */
#define EPD_COL_BLACK   0x0
#define EPD_COL_WHITE   0x1
#define EPD_COL_YELLOW  0x2
#define EPD_COL_RED     0x3
#define EPD_COL_BLUE    0x5
#define EPD_COL_GREEN   0x6

/* Separate registration and OTA identities for the two panel sizes. */
#ifdef TESSERAE_BOARD_SEEED_EE02_709
#define TESSERAE_DEVICE_MODEL  "Seeed_EE02_709"
#define TESSERAE_DEVICE_KIND   "seeed_ee02_709"
#define EPD_T133_GDEB0709E01   1
#define EPD_T133_BUSY_WARN_MS  40000  /* ~27 s at room temperature */
#else
#define TESSERAE_DEVICE_MODEL  "Seeed_EE02"
#define TESSERAE_DEVICE_KIND   "seeed_ee02"
#define TESSERAE_BLE_HARDWARE_CODE  5
#endif

/* Cloud-relay self-report (docs/relay/contract.md, POST /v1/pair).
 * Values come from this board's entry in the Tesserae hardware
 * catalog (hardware/seeed/ee02*.json): "protocol" is the
 * device KIND that selects the renderer/.bin packer, and
 * "panel.gamut" is the palette the server quantizes to. Both are
 * hardware facts, so the panel reports them at pairing and the
 * operator no longer has to pre-enter them.
 *
 * NOTE the kind is NOT the catalog id above -- that is a hardware id, not a
 * device kind. Getting this wrong silently mis-packs every frame. */
#define TESSERAE_RELAY_MODEL   "esp32_client"
#define TESSERAE_RELAY_GAMUT   "spectra_6"

/* Battery sense: GPIO1 = ADC1 channel 0, 2:1 divider, gated by a load switch on
 * GPIO6 (active-high) -- the same XIAO ePaper driver-board circuit as the 7.5"
 * (mono) kit, which we isolated on hardware there (switch GPIO6, not the
 * reTerminals' GPIO21). Same driver board -> same battery wiring.
 * TODO(verify): confirm on an EE02 with the ADC sweep (-DBATTERY_DEBUG_SWEEP
 * -DBATTERY_SWEEP_ENABLE_PINS=6); GPIO1 should read ~cell/2 with GPIO6 high. */
#define BOARD_BATTERY_ADC_CHANNEL  ADC_CHANNEL_0
#define BOARD_BATTERY_DIVIDER      2
#define BOARD_VBAT_SWITCH_PIN      6

/* Front buttons: the three physical keys labelled Key1/Key2/Key3 on GPIO2/3/5
 * (per the Seeed EE02 firmware; matches the EE04 key layout). All active-low,
 * RTC-capable -> ext1 deep-sleep wake sources. GPIO2 = Key1 (closest to USB-C)
 * is confirmed as the wake key. The keys are only numbered, so the action
 * assignment is our choice: Key1=refresh, Key2=left, Key3=right. A press wakes
 * early and reports the button so the server rotates / repaints (see buttons.h).
 *
 * TODO(verify on battery): only Key1=GPIO2 is confirmed. Key2/Key3 are assumed
 * to be GPIO3/GPIO5 sequentially, so Key2=left=GPIO3 and Key3=right=GPIO5 are a
 * best guess. Can't serial-test on USB (native-USB board: USB-JTAG console dies
 * in deep sleep, and on USB it never sleeps), so verify once the server handles
 * button events -- run on battery and watch the panel rotate/refresh. */
#define BOARD_BTN_REFRESH_PIN  2
#define BOARD_BTN_LEFT_PIN     3
#define BOARD_BTN_RIGHT_PIN    5

/* MCU tier: ESP32-S3 + octal PSRAM. */
#define MCU_TIER_S3_OCTAL_PSRAM 1

/* Selected panel driver: Family A dual-chip (shared with E1004). */
#define PANEL_DRIVER_SPECTRA6_T133A01_DUAL 1
