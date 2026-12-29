/*
 * Seeed reTerminal Sticky -- 3.97" 800x480 4-level grayscale, SSD1677. See
 * ssd1677_gray.h for why this is its own family rather than a mono_spi variant.
 *
 * Sequences ported from Seeed_GFX TFT_Drivers/SSD1677_Defines.h (EPD_INIT_GRAY,
 * EPD_UPDATE_GRAY, EPD_PUSH_NEW_GRAY_COLORS). Transport mirrors mono_spi: a DC
 * command/data line, one CS driven by hand, chunked SPI writes.
 */
#include "app_config.h"          /* board.h -> PANEL_DRIVER_* selection */

#if defined(PANEL_DRIVER_SSD1677_GRAY)

#include "drivers/ssd1677_gray.h"
#include "../busy_sleep.h"
#include "diag_run.h"           /* BUSY timeouts latch a report for the next status */

#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"

static const char *TAG = "epd_ssd1677";

#ifdef EPD_SSD1677_X4_FACTORY_GRAY
#include "ssd1677_x4_lut.h"
#define SSD_WRITE_LUT      0x32
#define SSD_GATE_VOLTAGE   0x03
#define SSD_SOURCE_VOLTAGE 0x04
#define SSD_WRITE_VCOM     0x2c
#define SSD_UPD_X4_GRAY    0xcc  /* enable rails and display using the loaded LUT */
#define SSD_UPD_X4_OFF     0x03  /* disable analog and clocks separately */
#endif

/* SSD1677 opcodes. Nothing here is shared with the UC8179 panels. */
#define SSD_SWRESET     0x12
#define SSD_BOOSTER     0x0c
#define SSD_BORDER      0x3c
#define SSD_DRV_OUTPUT  0x01
#define SSD_DATA_ENTRY  0x11
#define SSD_RAM_X       0x44
#define SSD_RAM_Y       0x45
#define SSD_TEMP_SENSOR 0x18
#define SSD_TEMP_WRITE  0x1a
#define SSD_RAM_X_ADDR  0x4e
#define SSD_RAM_Y_ADDR  0x4f
#define SSD_DTM1        0x24   /* first plane  */
#define SSD_DTM2        0x26   /* second plane */
#define SSD_CTRL1       0x21   /* plane bypass */
#define SSD_UPD_CTRL    0x22
#define SSD_TRIGGER     0x20
#define SSD_SLEEP       0x10

/* Update-control byte for a full 4-gray refresh (Seeed's EPD_UPDATE_GRAY).
 * The mono path uses 0xF7; 0xD7 is the grayscale variant, which drives the
 * OTP waveform table rather than the black/white one. */
#define SSD_UPD_GRAY    0xd7

/* Update-control byte for a full MONO refresh. Differs from the grayscale one
 * by the load-temperature bit: the gray path must NOT reload temperature,
 * because the fixed value written to 0x1A is what selects the 4-gray waveform.
 * Used only for the conditioning clear below, which wants a proper clearing
 * waveform rather than the gray one. */
#define SSD_UPD_MONO    0xf7

/* Update-control byte for a PARTIAL (windowed, differential) refresh: the
 * vendor's partial/DU sequence. Loads temperature, loads the "display mode 2"
 * LUT, displays, and powers down. It is the sequence CrossPoint drives this
 * same panel with for page turns; the incremental 0x1C assembly other SSD16xx
 * drivers use does not select this glass's partial waveform (it runs the full
 * one). Black-and-white only: the mode-2 LUT drives each pixel from the 0x24
 * ("new") vs 0x26 ("old") bit pair, so a partial inside a 4-gray frame is a
 * two-tone patch. */
#define SSD_UPD_PARTIAL 0xff

/* Border waveform while a partial runs. 0x80 holds the border at VCOM; left on
 * the full-refresh value the border ring drives dark on every partial. */
#define SSD_BORDER_PARTIAL 0x80
#define SSD_BORDER_GRAY    0x00

/* See ssd1677_init() for why this defaults off. */
#ifndef SSD1677_CONDITION_CLEAR
#define SSD1677_CONDITION_CLEAR 0
#endif

/* Transpose when the glass is mounted at 90 degrees, i.e. when the frame and
 * the controller's scan disagree. Derived rather than asserted: the Sticky is
 * 480x800 frame over an 800x480 scan, the X4 is 800x480 both ways. */
#ifndef EPD_SSD1677_TRANSPOSE
#  if (EPD_WIDTH == EPD_PANEL_SCAN_W) && (EPD_HEIGHT == EPD_PANEL_SCAN_H)
#    define EPD_SSD1677_TRANSPOSE 0
#  else
#    define EPD_SSD1677_TRANSPOSE 1
#  endif
#endif
#ifndef EPD_MIRROR_Y
#define EPD_MIRROR_Y 0
#endif

#ifndef EPD_SSD1677_TRANSPOSE
#  if (EPD_WIDTH == EPD_PANEL_SCAN_W) && (EPD_HEIGHT == EPD_PANEL_SCAN_H)
#    define EPD_SSD1677_TRANSPOSE 0
#  else
#    define EPD_SSD1677_TRANSPOSE 1
#  endif
#endif

static spi_device_handle_t s_spi;
static bool s_port_inited = false;

/* A board whose glass ships with either an SSD1677 or an SSD2677 (the Sticky)
 * sets EPD_SSD2677_AUTODETECT. The driver then identifies the controller at
 * the first init and routes every entry point to the matching sequence. The
 * SSD2677 half lives in its own section near the end of this file. 4-gray
 * builds only: no mono board carries the part. */
#if defined(EPD_SSD2677_AUTODETECT) && EPD_SSD2677_AUTODETECT && !defined(EPD_MONO)
#  define EPD_HAVE_SSD2677 1
#else
#  define EPD_HAVE_SSD2677 0
#endif

/* ---------- the native UI's way with the panel ----------
 *
 * Two ways of printing part of the frame, and a faster bus, belong to the
 * native UI (native_run.c) and not to a frame from the server:
 *
 *   SSD1677_FAST_PARTIAL  the driver's own short waveform (see "fast partial"
 *                         below), which also makes greys.
 *   EPD_SSD2677_PARTIAL   the later controller's partial: a waveform of this
 *                         driver's own that keeps and makes greys.
 *   SSD1677_UI_SPI_HZ     the bus rate while the UI runs; a partial's time is
 *                         mostly sending its window.
 *
 * A build with the native UI (-DNATIVE_UI) carries all three and turns them on
 * at run time, in ssd1677_gray_ui_mode(), only when the device draws its own
 * screen. As a frame firmware the same build prints exactly as a build without
 * them. Setting either flag to 1 in an env still turns that path on for good,
 * for the bench. */
#ifndef SSD1677_FAST_PARTIAL
#define SSD1677_FAST_PARTIAL 0
#endif
#ifndef EPD_SSD2677_PARTIAL
#define EPD_SSD2677_PARTIAL 0
#endif
#ifdef EPD_BENCH
/* Bench only: pulse lengths set over the serial bench, 0 = the driver's own.
 * 0..4 SSD2677 light, dark, black, white, whiten; 5..7 SSD1677 step 1,
 * light, dark. */
int epd_bench_knob[8];
#define BENCH_KNOB(i, own) (epd_bench_knob[i] > 0 ? epd_bench_knob[i] : (own))
#else
#define BENCH_KNOB(i, own) (own)
#endif

/* The SSD2677's partial that keeps and makes greys (see "the grey partial" in
 * the SSD2677 section). It replaces the two-tone one wherever that is on. Set
 * to 0 to get the two-tone partial back. */
#ifndef EPD_SSD2677_GREY_PARTIAL
#define EPD_SSD2677_GREY_PARTIAL 1
#endif
#if defined(NATIVE_UI) && !defined(EPD_MONO)
#  define UI_MODE_BUILT 1
#else
#  define UI_MODE_BUILT 0
#endif
#if SSD1677_FAST_PARTIAL || UI_MODE_BUILT
#  define FAST_PARTIAL_BUILT 1
#else
#  define FAST_PARTIAL_BUILT 0
#endif
#if EPD_SSD2677_PARTIAL || UI_MODE_BUILT
#  define S26_PARTIAL_BUILT 1
#else
#  define S26_PARTIAL_BUILT 0
#endif
#ifndef SSD1677_UI_SPI_HZ
#define SSD1677_UI_SPI_HZ EPD_SPI_HZ
#endif
static bool s_fast_partial __attribute__((unused)) = SSD1677_FAST_PARTIAL;
static bool s_s26_partial  __attribute__((unused)) = EPD_SSD2677_PARTIAL;
static int  s_spi_hz = EPD_SPI_HZ;

#if EPD_HAVE_SSD2677
#include "esp_attr.h"
#ifdef BOARD_HAS_SHT4X
#include "sht4x.h"
#endif

/* The SSD2677's own partial waveform is not used for a frame with greys. Its
 * polarity is right, but on glass (#71) the first partial after a 4-gray
 * paint also drove every pixel outside the rect: one mid grey went to black
 * and the other lightened, across the whole panel. Read back from the
 * controller, that waveform has no code that leaves a pixel alone. A frame
 * firmware therefore answers a partial request on this controller with a
 * full 4-gray repaint (about 1.3 s) and partial_rect_safe() says so. The
 * native UI turns partials on for itself (s_s26_partial) and gets the grey
 * partial, a waveform of this driver's own that does have such a code: see
 * "the grey partial" in the SSD2677 section. EPD_SSD2677_PARTIAL=1 turns
 * partials on for good, for the bench, and EPD_SSD2677_GREY_PARTIAL=0 puts
 * the controller's own two-tone partial back in its place. */

enum { IC_UNKNOWN = 0, IC_SSD1677 = 1, IC_SSD2677 = 2 };
static uint8_t s_ic = IC_UNKNOWN;
/* Kept across deep sleep so a timer wake skips the probe (and the extra panel
 * reset it costs). Any other reset clears it and the board asks again. */
static RTC_DATA_ATTR uint8_t s_ic_rtc = IC_UNKNOWN;
/* Second handle on the same bus, half-duplex on the data line, for the one
 * read the probe makes. NULL when the bus would not give us one. */
static spi_device_handle_t s_spi_rd;

static bool ssd2677_detect(void);
static void ssd2677_init(void);
static void ssd2677_display(const uint8_t *image);
static void ssd2677_clear(uint8_t color);
#if S26_PARTIAL_BUILT
static void ssd2677_partial_two_tone(const uint8_t *image, int x, int y, int w, int h);
#if EPD_SSD2677_GREY_PARTIAL
static void ssd2677_partial_grey(const uint8_t *image, int x, int y, int w, int h);
#endif
#endif
static void ssd2677_sleep_cmds(void);
#  define IS_SSD2677() (s_ic == IC_SSD2677)
#else
#  define IS_SSD2677() (0)
#endif

/* Reset and power-enable lines. On most boards they are MCU GPIOs: EPD_PIN_RST
 * and the optional EPD_PIN_EN. The M5Stack PaperMono routes both through an
 * M5IOE1 I2C expander instead, so a board may name expander pin indices
 * (EPD_RST_M5IOE1_PIN, EPD_EN_M5IOE1_PIN) and leave the GPIO macros undefined;
 * the GPIO masks below then drop out of gpio_config(). */
#if defined(EPD_RST_M5IOE1_PIN) || defined(EPD_EN_M5IOE1_PIN)
#include "m5ioe1.h"
#endif
#ifdef BOARD_FRONTLIGHT_M5PM1
#include "m5pm1.h"
#endif
#ifdef EPD_RST_M5IOE1_PIN
#  define RST_SET(level)   m5ioe1_set_output(EPD_RST_M5IOE1_PIN, (level))
#  define RST_GPIO_MASK    0ULL
#else
#  define RST_SET(level)   gpio_set_level(EPD_PIN_RST, (level))
#  define RST_GPIO_MASK    (1ULL << EPD_PIN_RST)
#endif
#if defined(EPD_EN_M5IOE1_PIN)
#  define EPD_HAVE_EN      1
#  define EN_SET(level)    m5ioe1_set_output(EPD_EN_M5IOE1_PIN, (level))
#  define EN_GPIO_MASK     0ULL
#elif defined(EPD_PIN_EN)
#  define EPD_HAVE_EN      1
#  define EN_SET(level)    gpio_set_level(EPD_PIN_EN, (level))
#  define EN_GPIO_MASK     (1ULL << EPD_PIN_EN)
#else
#  define EPD_HAVE_EN      0
#  define EN_GPIO_MASK     0ULL
#endif

/* ---------- low-level SPI/GPIO ---------- */

static esp_err_t spi_tx_raw(const uint8_t *data, size_t len)
{
    const size_t CHUNK = 4096;
    spi_transaction_t t;
    for (size_t off = 0; off < len; off += CHUNK) {
        size_t n = (len - off > CHUNK) ? CHUNK : (len - off);
        memset(&t, 0, sizeof t);
        t.length = n * 8;
        t.tx_buffer = data + off;
        esp_err_t err = spi_device_polling_transmit(s_spi, &t);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "spi tx fail at off=%u: %s", (unsigned)off,
                     esp_err_to_name(err));
            return err;
        }
    }
    return ESP_OK;
}

static esp_err_t send_cmd(uint8_t cmd)
{
    gpio_set_level(EPD_PIN_DC, 0);
    return spi_tx_raw(&cmd, 1);
}

static esp_err_t send_data(const uint8_t *buf, size_t len)
{
    gpio_set_level(EPD_PIN_DC, 1);
    return spi_tx_raw(buf, len);
}

static esp_err_t cmd_data(uint8_t cmd, const uint8_t *data, size_t len)
{
    gpio_set_level(EPD_PIN_CS, 0);
    esp_err_t err = send_cmd(cmd);
    if (err == ESP_OK && len) err = send_data(data, len);
    gpio_set_level(EPD_PIN_CS, 1);
    return err;
}

/* BUSY is active HIGH on this controller -- the opposite of every UC8179 panel
 * in this tree. Getting this backwards does not fail loudly: the wait returns
 * immediately, the caller powers the panel down mid-waveform, and the result is
 * a partial or blank frame that looks like a bad LUT.
 *
 * Bounded for the same reason mono_spi bounds its wait: a panel whose BUSY
 * never clears must still reach its power-down, because continuing with a bad
 * frame costs one refresh while hanging with the panel driven costs the image. */
#define SSD_BUSY_TIMEOUT_MS 45000

static bool wait_idle(void)
{
    int waited = 0;
    bool warned = false;
    while (gpio_get_level(EPD_PIN_BUSY)) {      /* HIGH = busy */
        waited += epd_busy_sleep(EPD_PIN_BUSY, 0, 10);   /* light-sleep until BUSY low; real ms */
        if (!warned && waited >= 10000) {
            ESP_LOGW(TAG, "BUSY still high after 10 s; panel may be stuck");
            warned = true;
        }
        if (waited >= SSD_BUSY_TIMEOUT_MS) {
            ESP_LOGE(TAG, "BUSY never cleared in %d ms; continuing so the panel "
                          "still gets powered down", SSD_BUSY_TIMEOUT_MS);
            diag_note_paint(DIAG_PAINT_READY_TIMEOUT);
            return false;
        }
    }
    return true;
}

static void hw_reset(void)
{
    RST_SET(0); vTaskDelay(pdMS_TO_TICKS(10));
    RST_SET(1); vTaskDelay(pdMS_TO_TICKS(10));
}

/* ---------- 4-gray plane encoding ----------
 *
 * Two planes, each 1bpp, 8 px/byte MSB-first. From Seeed's push macro, with the
 * frame's 2bpp values as 0 = black .. 3 = white:
 *
 *        white  light-gray  dark-gray  black        (g = 3    2    1    0)
 *   0x24:  0        0           1        1          (bit = ((g >> 1) & 1) ^ 1)
 *   0x26:  0        1           0        1          (bit =  (g & 1)      ^ 1)
 *
 * Both planes are inverted with respect to the level, so white is (0,0) and
 * black is (1,1). Kept as macros for the same reason mono_spi does: the clear
 * and the test pattern must derive their fills from the SAME table as the image
 * path, or they drift apart silently. */
/* Which plane carries which bit is a property of the glass's OTP waveform,
 * not of the controller. The Sticky's table is above; M5Stack's PaperMono
 * (DEPG0397BBS770F3HP) documents the mid greys the other way round --
 * light gray = (1,0), dark gray = (0,1) -- so a board sets
 * EPD_SSD1677_GRAY_MID_SWAP 1 to exchange the two planes' bits. Black and
 * white are (1,1) and (0,0) either way. */
#ifndef EPD_SSD1677_GRAY_MID_SWAP
#define EPD_SSD1677_GRAY_MID_SWAP 0
#endif
#if EPD_SSD1677_GRAY_MID_SWAP
#define GRAY_P1_BIT(g) (((g) & 1) ^ 1)          /* 0x24 */
#define GRAY_P2_BIT(g) ((((g) >> 1) & 1) ^ 1)   /* 0x26 */
#else
#define GRAY_P1_BIT(g) ((((g) >> 1) & 1) ^ 1)   /* 0x24 */
#define GRAY_P2_BIT(g) (((g) & 1) ^ 1)          /* 0x26 */
#endif

/* The temperature value written before a 4-gray refresh is what selects the
 * grayscale OTP waveform (the controller indexes its LUT table by it). It is
 * per glass: Seeed's Sticky wants 0x67; M5Stack's PaperMono wants 0x5A (their
 * OTP demo's init_gray_mode), and with the wrong one the two planes run
 * through a mono LUT and the panel paints static. */
#ifndef EPD_SSD1677_GRAY_TEMP
#define EPD_SSD1677_GRAY_TEMP 0x67
#endif

#ifdef EPD_MONO
/* ---------- 1bpp mono encoding ----------
 *
 * The frame is 8 px/byte MSB-first, bit 1 = WHITE (the mono_spi convention),
 * and the mono waveform reads the BW RAM the same way -- so the plane is a
 * straight copy. Note this does NOT match GRAY_P1_BIT above, which inverts:
 * same 0x24 RAM, but the 4-gray LUT indexes it the other way round. Observed
 * on an X4; inverting here paints white on black. */
#ifndef EPD_MONO_INVERT
#define EPD_MONO_INVERT 0
#endif
#if EPD_MONO_INVERT
#  define MONO_PLANE_BYTE(b) ((uint8_t)~(uint8_t)(b))
#else
#  define MONO_PLANE_BYTE(b) ((uint8_t)(b))
#endif
#define MONO_SOLID(white) MONO_PLANE_BYTE((white) ? 0xFF : 0x00)
#endif /* EPD_MONO */

/* Hold the SPI bus for a whole frame.
 *
 * CS is driven by hand here, and a full plane is 48000 bytes sent as a dozen
 * chunked transactions with CS held LOW throughout. On this board the microSD
 * shares SCLK and MOSI with the panel, so any SD transaction that interleaves
 * between our chunks goes out while the panel is still selected -- and the panel
 * takes it as image data. The result is snow, and it appears ONLY once something
 * else is using the bus, which is why the no-networking selftest rendered
 * perfectly while real frames did not.
 *
 * spi_device_acquire_bus() blocks other devices for the duration, which is the
 * guarantee a hand-driven CS needs and does not otherwise have. */
static void bus_hold(void)    { spi_device_acquire_bus(s_spi, portMAX_DELAY); }
static void bus_release(void) { spi_device_release_bus(s_spi); }

/* Map a controller scan row to the frame row it reads from. */
static inline int mirror_y(int cy) { return EPD_MIRROR_Y ? (EPD_PANEL_SCAN_H - 1 - cy) : cy; }

/* One 2bpp pixel out of the frame, in FRAME coordinates. */
static inline uint8_t frame_px(const uint8_t *image, int fx, int fy)
{
    const uint8_t b = image[(size_t)fy * (EPD_WIDTH / 4) + (fx >> 2)];
    return (uint8_t)((b >> ((3 - (fx & 3)) * 2)) & 0x3);
}

/* Stream one 1bpp plane onto the controller's scan.
 *
 * The controller always scans landscape (SCAN_W x SCAN_H) whatever the glass is
 * mounted like. On a panel mounted at 90 degrees a controller row is a frame
 * COLUMN: while emitting controller row cy we walk cx and read frame pixel
 * (fx = cy, fy = cx).
 *
 * That direction was fixed on Sticky hardware rather than guessed. A pattern
 * drawn as horizontal bands in controller space appeared as vertical columns
 * reading black on the LEFT, which pins fx to cy without an inversion; had it
 * been mirrored the black band would have come out on the right.
 *
 * Transposing walks the frame with a SCAN_H/4-byte stride instead of
 * sequentially. That is the cost of doing the rotation here, and it is the
 * right place for it: the alternative is the server rendering sideways content
 * for one panel. A panel whose glass matches the scan (EPD_SSD1677_TRANSPOSE 0,
 * e.g. the X4) reads the frame straight through, which is also the faster
 * path. */
static void gray_send_plane(uint8_t plane_cmd, const uint8_t *image, int plane)
{
    uint8_t row[EPD_PANEL_SCAN_W / 8];

    gpio_set_level(EPD_PIN_CS, 0);
    send_cmd(plane_cmd);
    for (int cy = 0; cy < EPD_PANEL_SCAN_H; cy++) {
        const int my = mirror_y(cy);
        for (int b = 0; b < EPD_PANEL_SCAN_W / 8; b++) {
            uint8_t o = 0;
            for (int k = 0; k < 8; k++) {
                const int cx = b * 8 + k;
#if EPD_SSD1677_TRANSPOSE
                uint8_t g   = frame_px(image, my, cx);
#else
                uint8_t g   = frame_px(image, cx, my);
#endif
                uint8_t bit = (plane == 1) ? GRAY_P1_BIT(g) : GRAY_P2_BIT(g);
                o = (uint8_t)((o << 1) | (bit & 1));
            }
            row[b] = o;
        }
        send_data(row, sizeof row);
    }
    gpio_set_level(EPD_PIN_CS, 1);
}

#ifdef EPD_MONO
/* Stream the 1bpp frame into the BW plane (0x24). Untransposed, a frame row is
 * a controller row and the packing already matches, so it is a row copy rather
 * than the gray path's per-pixel gather. */
static void mono_send_plane(const uint8_t *image)
{
    uint8_t row[EPD_PANEL_SCAN_W / 8];

    gpio_set_level(EPD_PIN_CS, 0);
    send_cmd(SSD_DTM1);
    for (int cy = 0; cy < EPD_PANEL_SCAN_H; cy++) {
        const int my = mirror_y(cy);
#if EPD_SSD1677_TRANSPOSE
        for (int b = 0; b < EPD_PANEL_SCAN_W / 8; b++) {
            uint8_t o = 0;
            for (int k = 0; k < 8; k++) {
                /* Controller row cy is a frame COLUMN: fx = cy, fy = cx. */
                int fx = my, fy = b * 8 + k;
                uint8_t bit = (image[(size_t)fy * (EPD_WIDTH / 8) + (fx >> 3)]
                               >> (7 - (fx & 7))) & 1;
                o = (uint8_t)((o << 1) | bit);
            }
            row[b] = MONO_PLANE_BYTE(o);
        }
#else
        const uint8_t *src = image + (size_t)my * (EPD_WIDTH / 8);
        const int stride = EPD_PANEL_SCAN_W / 8;
        for (int b = 0; b < stride; b++) row[b] = MONO_PLANE_BYTE(src[b]);
#endif
        send_data(row, sizeof row);
    }
    gpio_set_level(EPD_PIN_CS, 1);
}

/* Fill the BW plane with one level. */
static void mono_send_solid(uint8_t fill)
{
    uint8_t row[EPD_PANEL_SCAN_W / 8];
    memset(row, fill, sizeof row);
    gpio_set_level(EPD_PIN_CS, 0);
    send_cmd(SSD_DTM1);
    for (int cy = 0; cy < EPD_PANEL_SCAN_H; cy++) send_data(row, sizeof row);
    gpio_set_level(EPD_PIN_CS, 1);
}

/* Ignore 0x26, the differential partner of 0x24: left in play, pixels matching
 * the previous paint may not re-drive and the frame comes out patchy. A full
 * refresh wants to depend on 0x24 alone. */
static void mono_bypass_second_plane(void)
{
    static const uint8_t BYPASS[] = {0x40};
    cmd_data(SSD_CTRL1, BYPASS, sizeof BYPASS);
}
#endif /* EPD_MONO */

/* Emit `rows` solid plane rows (caller has sent the plane command, CS low). */
static void gray_send_solid_rows(uint8_t fill, int rows)
{
    uint8_t row[EPD_PANEL_SCAN_W / 8];
    memset(row, fill, sizeof row);
    for (int y = 0; y < rows; y++) send_data(row, sizeof row);
}

/* ---------- driver entry points ---------- */

static esp_err_t ssd1677_port_init(void)
{
    if (s_port_inited) return ESP_OK;

    gpio_config_t out = {
        .intr_type = GPIO_INTR_DISABLE,
        .mode = GPIO_MODE_OUTPUT,
        .pin_bit_mask = RST_GPIO_MASK | (1ULL << EPD_PIN_DC) |
                        (1ULL << EPD_PIN_CS) | EN_GPIO_MASK,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&out));

    gpio_config_t in = {
        .intr_type = GPIO_INTR_DISABLE,
        .mode = GPIO_MODE_INPUT,
        .pin_bit_mask = (1ULL << EPD_PIN_BUSY),
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&in));

    gpio_set_level(EPD_PIN_CS, 1);
    gpio_set_level(EPD_PIN_DC, 0);
    RST_SET(1);

    spi_bus_config_t bus = {
        .miso_io_num = -1,
        .mosi_io_num = EPD_PIN_MOSI,
        .sclk_io_num = EPD_PIN_SCLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = EPD_BUF_BYTES,
    };
    spi_device_interface_config_t dev = {
        .clock_speed_hz = s_spi_hz,
        .mode = 0,
        .spics_io_num = -1,            /* we drive CS by hand */
        .queue_size = 1,
    };
    /* The SD card shares this bus on the Sticky and may have claimed it first;
     * tolerate INVALID_STATE the same way mono_spi does. */
    esp_err_t bus_err = spi_bus_initialize(EPD_SPI_HOST, &bus, SPI_DMA_CH_AUTO);
    if (bus_err != ESP_OK && bus_err != ESP_ERR_INVALID_STATE) {
        ESP_ERROR_CHECK(bus_err);
    }
    ESP_ERROR_CHECK(spi_bus_add_device(EPD_SPI_HOST, &dev, &s_spi));

#if EPD_HAVE_SSD2677
    /* The panel has no data-out pin: it answers a read on the data line
     * itself. A 3-wire half-duplex device on the same bus reads it there.
     * Failing to get one is not fatal, the probe then goes by BUSY alone. */
    spi_device_interface_config_t rd = {
        .clock_speed_hz = 1 * 1000 * 1000,
        .mode = 0,
        .spics_io_num = -1,
        .queue_size = 1,
        .flags = SPI_DEVICE_3WIRE | SPI_DEVICE_HALFDUPLEX,
    };
    if (spi_bus_add_device(EPD_SPI_HOST, &rd, &s_spi_rd) != ESP_OK) {
        ESP_LOGW(TAG, "no read handle on the panel bus; probing by BUSY only");
        s_spi_rd = NULL;
    }
#endif

    s_port_inited = true;
    return ESP_OK;
}

#ifndef EPD_MONO
/* Partial-refresh state (see the partial section below the paint path). */
#define SHADOW_STRIDE  (EPD_PANEL_SCAN_W / 8)
#define SHADOW_BYTES   ((size_t)SHADOW_STRIDE * EPD_PANEL_SCAN_H)
static uint8_t *s_shadow;              /* 1bpp, controller rows, 1 = white */
static bool     s_shadow_valid;        /* false until the next full paint   */
static bool     s_partial_since_full;  /* a partial ran: temp + border dirty */
/* True while the controller's RAM still holds what the last partial left: both
 * planes equal to the shadow everywhere, but for 0x26 inside s_ram_win, which
 * has the bits from before that partial. The next partial then only brings
 * that window of 0x26 up to date instead of writing both planes panel-wide.
 * Anything that resets the controller or writes grey planes clears it. */
static bool     s_ram_mono;
static struct { int cx0, cx1, cy0, cy1; } s_ram_win;   /* cx1, cy1 exclusive */
/* Opt-in (-DSSD1677_PARTIAL_KEEP_RAM=1): measured on a unit to save about
 * 200 ms a partial and to leave the rest of the glass alone, but only where
 * the panel stays up between partials; the frame firmware sleeps it after
 * each, and has not been run with this on. */
#ifndef SSD1677_PARTIAL_KEEP_RAM
#define SSD1677_PARTIAL_KEEP_RAM 0
#endif
/* The fast partial (SSD1677_FAST_PARTIAL, below the two-tone one) loads a
 * waveform of its own into the controller's registers and leaves drive codes,
 * not a picture, in its RAM. s_ram_codes: both planes are zero everywhere but
 * inside s_ram_win. s_lut_dirty: the registers hold that waveform and its
 * voltages, so the next full paint starts from a fresh init. */
static bool     s_ram_codes;
static bool     s_lut_dirty;
/* The fast partial does not wait for the controller to take its drive voltages
 * down after the last step (that is most of a short refresh's time). Whatever
 * talks to the controller next waits here first. */
static bool     s_power_down_pending;
static void fast_power_settled(void)
{
    if (s_power_down_pending) { wait_idle(); s_power_down_pending = false; }
}
#if FAST_PARTIAL_BUILT || S26_PARTIAL_BUILT
/* What the glass shows, two bits a pixel in the frame's own layout: the fast
 * partial (and the SSD2677's grey partial) has to know a pixel's grey, not
 * only its light or dark half, to tell what to drive. Kept with the shadow
 * and valid when it is. */
static uint8_t *s_shown __attribute__((unused));
#endif
static void shadow_rebuild(const uint8_t *image);
#endif

bool ssd1677_gray_is_ssd2677(void) { return IS_SSD2677(); }

/* See ssd1677_gray.h. */
void ssd1677_gray_ui_mode(bool on)
{
#if UI_MODE_BUILT
    s_fast_partial = on || SSD1677_FAST_PARTIAL;
    s_s26_partial  = on || EPD_SSD2677_PARTIAL;
    /* Whatever was painted before was not kept the way the other mode's
     * partial needs it: the next print is a whole one. */
    s_shadow_valid = false;
    const int hz = on ? SSD1677_UI_SPI_HZ : EPD_SPI_HZ;
    if (hz == s_spi_hz) return;
    s_spi_hz = hz;
    if (!s_port_inited) return;
    /* The port is already up at the other rate (the cold-boot splash paints
     * before the UI starts): give the panel's device the new one. */
    spi_device_interface_config_t dev = {
        .clock_speed_hz = hz,
        .mode = 0,
        .spics_io_num = -1,
        .queue_size = 1,
    };
    spi_bus_remove_device(s_spi);
    ESP_ERROR_CHECK(spi_bus_add_device(EPD_SPI_HOST, &dev, &s_spi));
#else
    (void)on;
#endif
}

bool ssd1677_gray_partial_greys(void)
{
#if EPD_HAVE_SSD2677 && S26_PARTIAL_BUILT
    if (IS_SSD2677()) return s_s26_partial && EPD_SSD2677_GREY_PARTIAL;
#elif EPD_HAVE_SSD2677
    if (IS_SSD2677()) return false;
#endif
#if FAST_PARTIAL_BUILT
    return s_fast_partial;
#else
    return false;
#endif
}

#ifndef EPD_MONO
static void shadow_rebuild(const uint8_t *image);
#if EPD_HAVE_SSD2677
static void s26_shadow_rebuild(const uint8_t *image);
#endif
/* See ssd1677_gray.h. The controller's RAM is taken as unknown, so the first
 * partial writes all of it. */
void ssd1677_gray_adopt(const uint8_t *image)
{
#if EPD_HAVE_SSD2677
    if (IS_SSD2677()) { s26_shadow_rebuild(image); return; }
#endif
    shadow_rebuild(image);
    s_ram_mono = false;
    s_ram_codes = false;
}
#else
void ssd1677_gray_adopt(const uint8_t *image) { (void)image; }
#endif

static void ssd1677_init(void)
{
#if EPD_HAVE_EN
    EN_SET(1);    /* panel power */
    vTaskDelay(pdMS_TO_TICKS(10));
#endif
#if EPD_HAVE_SSD2677
    if (ssd2677_detect()) { ssd2677_init(); return; }
#endif
#ifndef EPD_MONO
    s_ram_mono = false;   /* a reset leaves nothing in RAM to build on */
    s_ram_codes = false;
    s_lut_dirty = false;  /* and puts the waveform registers back */
    s_power_down_pending = false;
#endif
    hw_reset();
    wait_idle();

    cmd_data(SSD_SWRESET, NULL, 0);
    wait_idle();

    static const uint8_t BOOSTER[] = {0xae, 0xc7, 0xc3, 0xc0, 0x80};
    cmd_data(SSD_BOOSTER, BOOSTER, sizeof BOOSTER);

    /* Border. 0x00 on the grayscale path (Seeed uses 0x05 for mono); the border
     * follows the waveform rather than being held at a fixed level. */
    static const uint8_t BORDER[] = {0x00};
    cmd_data(SSD_BORDER, BORDER, sizeof BORDER);

    /* Driver output: gate count is HEIGHT-1, little-endian, then a mode byte. */
    const uint8_t drv[] = {(uint8_t)((EPD_PANEL_SCAN_H - 1) & 0xff),
                           (uint8_t)((EPD_PANEL_SCAN_H - 1) >> 8), 0x02};
    cmd_data(SSD_DRV_OUTPUT, drv, sizeof drv);

    static const uint8_t ENTRY[] = {0x03};       /* X inc, Y inc */
    cmd_data(SSD_DATA_ENTRY, ENTRY, sizeof ENTRY);

    const uint8_t xwin[] = {0x00, 0x00,
                            (uint8_t)((EPD_PANEL_SCAN_W - 1) & 0xff),
                            (uint8_t)((EPD_PANEL_SCAN_W - 1) >> 8)};
    cmd_data(SSD_RAM_X, xwin, sizeof xwin);
    const uint8_t ywin[] = {0x00, 0x00,
                            (uint8_t)((EPD_PANEL_SCAN_H - 1) & 0xff),
                            (uint8_t)((EPD_PANEL_SCAN_H - 1) >> 8)};
    cmd_data(SSD_RAM_Y, ywin, sizeof ywin);

    static const uint8_t TSENS[] = {0x80};       /* internal temperature sensor */
    cmd_data(SSD_TEMP_SENSOR, TSENS, sizeof TSENS);

    static const uint8_t ZERO2[] = {0x00, 0x00};
    cmd_data(SSD_RAM_X_ADDR, ZERO2, sizeof ZERO2);
    cmd_data(SSD_RAM_Y_ADDR, ZERO2, sizeof ZERO2);
    wait_idle();

    /* ORDER MATTERS, and getting it wrong looks like static rather than like a
     * mistake. The conditioning clear runs a MONO update (0xF7), and that byte
     * includes the load-temperature step -- so it reloads the measured
     * temperature and discards any waveform selection made before it. Selecting
     * 4-gray first and clearing second therefore leaves the panel driving two
     * grayscale planes through a mono LUT, which paints noise.
     *
     * Clear first, select second. Seeed's examples do exactly this, in this
     * order: fillScreen(WHITE) + update(), and only then initGrayMode(). */
    /* A white conditioning pass before the grayscale paint, off by default.
     *
     * Seeed's grayscale examples do this, and e-paper genuinely can ghost when a
     * gray waveform paints over unrelated content. It was added here chasing a
     * "ghosted, then snow" symptom that turned out to be an unpowered SD card
     * corrupting the shared SPI bus (see SD_PIN_EN in the board header), not a
     * waveform problem at all -- so it is kept, documented, and NOT paid for
     * until a real ghosting case is observed on this panel.
     *
     * Enabling it costs a second full refresh on every wake, roughly doubling
     * panel time. If ghosting does show up across successive differing frames,
     * this is the switch. Note the ORDER below matters: the clear runs a mono
     * update, which reloads temperature and would discard a 4-gray waveform
     * selection made before it. */
#if SSD1677_CONDITION_CLEAR
    panel_condition_white();
#endif

    /* Fixed temperature: selects the 4-gray OTP waveform rather than
     * compensating for ambient, exactly like TSSET on the UC8179 gen2 path. It
     * survives because the gray refresh (0xD7) omits the load-temperature step
     * that the mono clear above performs. Must not be swapped for a live sensor
     * reading, and must not be issued before the clear. */
    static const uint8_t TWRITE[] = {EPD_SSD1677_GRAY_TEMP, 0x00};
    cmd_data(SSD_TEMP_WRITE, TWRITE, sizeof TWRITE);
    cmd_data(SSD_RAM_X_ADDR, ZERO2, sizeof ZERO2);
    cmd_data(SSD_RAM_Y_ADDR, ZERO2, sizeof ZERO2);
    wait_idle();

#ifndef EPD_MONO
    /* The shadow describes the GLASS, which keeps its image through a panel
     * power cycle, so it stays valid across init: the overlay path sleeps the
     * panel after every paint and re-inits it before each partial, and the
     * window write below supplies both planes itself, so controller RAM
     * needs no seeding. The MCU's own deep sleep loses the shadow, and the
     * first partial after a boot then falls back to a full paint. */
    s_partial_since_full = false;
#endif
    ESP_LOGI(TAG, "init complete (SSD1677 4-gray, scan %dx%d, frame %dx%d)",
             EPD_PANEL_SCAN_W, EPD_PANEL_SCAN_H, EPD_WIDTH, EPD_HEIGHT);
}

/* Refresh an already-loaded frame with the given update-control byte. */
static bool trigger_refresh_mode(uint8_t mode, const char *what)
{
    const uint8_t upd[] = {mode};
    int64_t t0 = esp_timer_get_time();
    if (cmd_data(SSD_UPD_CTRL, upd, sizeof upd) != ESP_OK ||
        cmd_data(SSD_TRIGGER, NULL, 0) != ESP_OK) return false;
#ifdef EPD_SSD1677_X4_FACTORY_GRAY
    if (mode == SSD_UPD_X4_GRAY) {
        /* BUSY can rise after the command transaction has already returned. */
        int64_t deadline = esp_timer_get_time() + 20000;
        while (!gpio_get_level(EPD_PIN_BUSY) && esp_timer_get_time() < deadline)
            vTaskDelay(pdMS_TO_TICKS(1));
        if (!gpio_get_level(EPD_PIN_BUSY)) {
            ESP_LOGE(TAG, "4-gray refresh did not assert BUSY");
            diag_note_paint(DIAG_PAINT_READY_TIMEOUT);
            return false;
        }
    } else if (mode == SSD_UPD_X4_OFF) {
        vTaskDelay(pdMS_TO_TICKS(200));
    }
#endif
    if (!wait_idle()) return false;
    ESP_LOGI(TAG, "%s done (%lld ms)", what,
             (long long)((esp_timer_get_time() - t0) / 1000));
    return true;
}

static void trigger_refresh(void) { trigger_refresh_mode(SSD_UPD_GRAY, "refresh"); }

/* Drive the whole panel white with the MONO waveform, leaving it conditioned
 * for a grayscale paint.
 *
 * The 4-gray waveform is not a clearing waveform. It omits the load-temperature
 * step so the fixed 0x1A selection stands, and it assumes it is starting from
 * white -- so painting it straight over existing content leaves the old image
 * ghosting through and the levels short of fully developed. That is exactly how
 * this looked on first bring-up: the selftest stripes still visible under the
 * next frame, and everything fuzzy.
 *
 * Seeed's own grayscale examples do this and it is easy to miss, because it
 * lives in their example flow rather than their driver:
 *
 *     epaper.fillScreen(TFT_WHITE);
 *     epaper.update();                    // mono clear, THEN
 *     epaper.initGrayMode(GRAY_LEVEL4);
 *
 * Costs one extra refresh per wake. Correctness first; if that proves too slow
 * on battery, the place to optimise is skipping it when the panel is known to
 * already be white, not dropping it. */
#if SSD1677_CONDITION_CLEAR
static void panel_condition_white(void)
{
    bus_hold();
    /* White is (0,0) in both planes -- see the encoding table above. */
    gpio_set_level(EPD_PIN_CS, 0);
    send_cmd(SSD_DTM1);
    gray_send_solid_rows(GRAY_P1_BIT(3) ? 0xFF : 0x00, EPD_PANEL_SCAN_H);
    gpio_set_level(EPD_PIN_CS, 1);

    gpio_set_level(EPD_PIN_CS, 0);
    send_cmd(SSD_DTM2);
    gray_send_solid_rows(GRAY_P2_BIT(3) ? 0xFF : 0x00, EPD_PANEL_SCAN_H);
    gpio_set_level(EPD_PIN_CS, 1);

    trigger_refresh_mode(SSD_UPD_MONO, "conditioning clear");
    bus_release();
}
#endif /* SSD1677_CONDITION_CLEAR */


static void ssd1677_display(const uint8_t *image)
{
#if EPD_HAVE_SSD2677
    if (IS_SSD2677()) { ssd2677_display(image); return; }
#endif
    bus_hold();
#ifdef EPD_MONO
    mono_bypass_second_plane();
    mono_send_plane(image);
    trigger_refresh_mode(SSD_UPD_MONO, "refresh");
#else
    fast_power_settled();
    if (s_lut_dirty) {
        /* A fast partial left its own waveform and voltages in the registers.
         * The 4-gray refresh reads the panel's own, so start from a reset. */
        bus_release();
        ssd1677_init();
        bus_hold();
    }
    s_ram_mono = false;   /* the RAM takes the two grey planes */
    s_ram_codes = false;
    gray_send_plane(SSD_DTM1, image, 1);
    gray_send_plane(SSD_DTM2, image, 2);
    /* A partial refresh (0xFF) reloads the measured temperature and parks the
     * border at VCOM; both would make this gray pass pick the wrong waveform
     * and drive the border oddly, so put the 4-gray selection back first.
     * Cheap, and harmless when nothing changed. */
    {
        static const uint8_t TW[] = {EPD_SSD1677_GRAY_TEMP, 0x00};
        static const uint8_t BG[] = {SSD_BORDER_GRAY};
        cmd_data(SSD_BORDER, BG, sizeof BG);
        cmd_data(SSD_TEMP_WRITE, TW, sizeof TW);
    }
    trigger_refresh();
    shadow_rebuild(image);
    s_partial_since_full = false;
#endif
    bus_release();
}

#if defined(EPD_MONO) && defined(EPD_DUAL_DEPTH)
static bool ssd1677_gray_enable_planes(void)
{
    static const uint8_t CTRL1_NORMAL[] = {0x00};
    return cmd_data(SSD_CTRL1, CTRL1_NORMAL, sizeof CTRL1_NORMAL) == ESP_OK;
}

static bool ssd1677_gray_refresh(void)
{
#ifdef EPD_SSD1677_X4_FACTORY_GRAY
    const uint8_t *lut = ssd1677_x4_gray_lut;
    static const uint8_t BORDER_GRAY[] = {0xc0};
    static const uint8_t BORDER_PARK[] = {0x80};
    if (cmd_data(SSD_WRITE_LUT, lut, 105) != ESP_OK ||
        cmd_data(SSD_GATE_VOLTAGE, lut + 105, 1) != ESP_OK ||
        cmd_data(SSD_SOURCE_VOLTAGE, lut + 106, 3) != ESP_OK ||
        cmd_data(SSD_WRITE_VCOM, lut + 109, 1) != ESP_OK ||
        cmd_data(SSD_BORDER, BORDER_GRAY, sizeof BORDER_GRAY) != ESP_OK)
        return false;

    bool refreshed = trigger_refresh_mode(SSD_UPD_X4_GRAY, "4-gray refresh");
    cmd_data(SSD_BORDER, BORDER_PARK, sizeof BORDER_PARK);
    bool powered_off = trigger_refresh_mode(SSD_UPD_X4_OFF, "4-gray power off");
    return refreshed && powered_off;
#else
    static const uint8_t TW[] = {EPD_SSD1677_GRAY_TEMP, 0x00};
    static const uint8_t BG[] = {SSD_BORDER_GRAY};
    return cmd_data(SSD_BORDER, BG, sizeof BG) == ESP_OK &&
           cmd_data(SSD_TEMP_WRITE, TW, sizeof TW) == ESP_OK &&
           trigger_refresh_mode(SSD_UPD_GRAY, "refresh");
#endif
}

/* Buffered 2bpp path for selftest and callers that already own a full frame.
 * Use the same RAM encoding and waveform as the streamed path. */
static void ssd1677_display_gray(const uint8_t *image)
{
    bus_hold();
    ssd1677_gray_enable_planes();
    gray_send_plane(SSD_DTM1, image, 1);
    gray_send_plane(SSD_DTM2, image, 2);
    ssd1677_gray_refresh();
    bus_release();
}

#if !EPD_SSD1677_TRANSPOSE
static bool ssd1677_gray_stream_begin(void)
{
    bus_hold();
    bool ready = ssd1677_gray_enable_planes();
    bus_release();
    return ready;
}

static bool ssd1677_gray_write_row(uint8_t plane, int cy, const uint8_t *row)
{
    static const uint8_t x[] = {0x00, 0x00};
    const uint8_t y[] = {(uint8_t)cy, (uint8_t)(cy >> 8)};

    /* Each RAM write advances the shared cursor. Address both planes before
     * writing them, keeping the full-frame RAM window set by init(). */
    return cmd_data(SSD_RAM_X_ADDR, x, sizeof x) == ESP_OK &&
           cmd_data(SSD_RAM_Y_ADDR, y, sizeof y) == ESP_OK &&
           cmd_data(plane, row, EPD_PANEL_SCAN_W / 8) == ESP_OK;
}

static bool ssd1677_gray_stream_row(const uint8_t *row2bpp, int y, uint8_t *plane2_row)
{
    (void)plane2_row;   /* both planes go straight into controller RAM */
    _Alignas(4) uint8_t p1[EPD_PANEL_SCAN_W / 8];
    _Alignas(4) uint8_t p2[EPD_PANEL_SCAN_W / 8];

    for (int b = 0; b < EPD_PANEL_SCAN_W / 8; b++) {
        uint8_t o1 = 0, o2 = 0;
        for (int k = 0; k < 8; k++) {
            uint8_t g = frame_px(row2bpp, b * 8 + k, 0);
            o1 = (uint8_t)((o1 << 1) | GRAY_P1_BIT(g));
            o2 = (uint8_t)((o2 << 1) | GRAY_P2_BIT(g));
        }
        p1[b] = o1;
        p2[b] = o2;
    }

    const int cy = mirror_y(y);
    bus_hold();
    bool written = ssd1677_gray_write_row(SSD_DTM1, cy, p1) &&
                   ssd1677_gray_write_row(SSD_DTM2, cy, p2);
    bus_release();
    return written;
}

static bool ssd1677_gray_stream_end(const uint8_t *plane2, bool complete)
{
    (void)plane2;
    /* On a short download the caller sleeps the panel; no waveform runs. */
    if (!complete) return false;
    bus_hold();
    bool refreshed = ssd1677_gray_refresh();
    bus_release();
    return refreshed;
}
#endif /* !EPD_SSD1677_TRANSPOSE */
#endif

static void ssd1677_clear(uint8_t color)
{
#if EPD_HAVE_SSD2677
    if (IS_SSD2677()) { ssd2677_clear(color); return; }
#endif
    bus_hold();
#ifdef EPD_MONO
    mono_bypass_second_plane();
    mono_send_solid(MONO_SOLID(color & 1));
    trigger_refresh_mode(SSD_UPD_MONO, "clear");
    bus_release();
    return;
#else
    uint8_t g  = (uint8_t)(color & 0x3);
    uint8_t p1 = GRAY_P1_BIT(g) ? 0xFF : 0x00;
    uint8_t p2 = GRAY_P2_BIT(g) ? 0xFF : 0x00;

    gpio_set_level(EPD_PIN_CS, 0);
    send_cmd(SSD_DTM1);
    fast_power_settled();
    s_ram_mono = false;   /* the RAM takes two solid planes */
    s_ram_codes = false;
    gray_send_solid_rows(p1, EPD_PANEL_SCAN_H);
    gpio_set_level(EPD_PIN_CS, 1);

    gpio_set_level(EPD_PIN_CS, 0);
    send_cmd(SSD_DTM2);
    gray_send_solid_rows(p2, EPD_PANEL_SCAN_H);
    gpio_set_level(EPD_PIN_CS, 1);

    trigger_refresh();
    bus_release();
#endif /* EPD_MONO */
}

#ifdef EPD_MONO
/* Bring-up, mono: four alternating bands starting BLACK, a white wedge in the
 * frame's top-left, and a 1px stripe block. Bands prove geometry, the wedge
 * proves orientation, the stripes prove packing. Starting white means
 * EPD_MONO_INVERT is wrong for this glass. */
static void ssd1677_show_color_bars(void)
{
    uint8_t *frame = malloc(EPD_BUF_BYTES);
    if (!frame) return;
    const int BAND_H = EPD_HEIGHT / 4;
    const int stride = EPD_WIDTH / 8;      /* 1bpp: 8 px/byte */

    for (int fy = 0; fy < EPD_HEIGHT; fy++) {
        int band = fy / BAND_H;
        if (band > 3) band = 3;
        /* bit 1 = white, so an even band is black (0x00). */
        memset(frame + (size_t)fy * stride, (band & 1) ? 0xff : 0x00, stride);
    }

    /* Bottom half: fine detail, which bands cannot test -- a uniform block hides
     * a wrong stride or reversed bit order (the Sticky's bands passed while real
     * content came out as snow). Left: vertical stripes, bit order within a
     * byte. Right: horizontal stripes, row stride. */
    for (int fy = EPD_HEIGHT / 2; fy < EPD_HEIGHT; fy++) {
        for (int fx = 0; fx < EPD_WIDTH; fx++) {
            int black = (fx < EPD_WIDTH / 2) ? (fx & 1) : (fy & 1);
            size_t i = (size_t)fy * stride + (fx >> 3);
            uint8_t m = (uint8_t)(1u << (7 - (fx & 7)));
            if (black) frame[i] &= (uint8_t)~m;
            else       frame[i] |= m;
        }
    }

    /* Orientation wedge: WHITE, so it shows against black band 0. */
    const int WEDGE = (EPD_WIDTH < EPD_HEIGHT ? EPD_WIDTH : EPD_HEIGHT) / 10;
    for (int fy = 0; fy < WEDGE; fy++)
        memset(frame + (size_t)fy * stride, 0xff, WEDGE / 8);

    ssd1677_display(frame);
    free(frame);

#if defined(EPD_DUAL_DEPTH) && defined(EPD_SELFTEST)
    /* Dual-depth: then the 4-gray ramp through display_gray, black, dark,
     * light, white from the top, with the same white wedge. Even steps between
     * the two greys are what this pass judges. */
    vTaskDelay(pdMS_TO_TICKS(5000));
    uint8_t *gray = malloc(EPD_GRAY_BUF_BYTES);
    if (!gray) return;
    static const uint8_t LEVEL_BYTE[4] = {0x00, 0x55, 0xAA, 0xFF};
    const int gstride = EPD_WIDTH / 4;
    for (int fy = 0; fy < EPD_HEIGHT; fy++) {
        int band = fy / BAND_H;
        if (band > 3) band = 3;
        memset(gray + (size_t)fy * gstride, LEVEL_BYTE[band], gstride);
    }
    for (int fy = 0; fy < WEDGE; fy++)
        memset(gray + (size_t)fy * gstride, 0xff, WEDGE / 4);
    ssd1677_init();
    ssd1677_display_gray(gray);
    free(gray);
#endif
}

/* Transport check: alternating pixels across the whole frame. */
static void ssd1677_show_palette_sweep(void)
{
    uint8_t *frame = malloc(EPD_BUF_BYTES);
    if (!frame) return;
    memset(frame, 0xAA, EPD_BUF_BYTES);   /* 1px vertical stripes */
    ssd1677_display(frame);
    free(frame);
}

#else /* !EPD_MONO */

/* Bring-up, in FRAME coordinates. Top half: four bands, black, dark grey,
 * light grey, white from the top, each an eighth of the height, with a white
 * square in the top-left corner. Bottom half: 1px stripes.
 *
 * All four levels sit in the top half so the stripes below do not cover any
 * of them: the order of the two mid greys can only be judged with both on
 * the glass at once.
 *
 * Built as a real frame and pushed through ssd1677_display() rather than
 * streamed straight at the controller, so the selftest exercises the SAME
 * rotation the production path uses. A selftest that bypasses the transform
 * cannot tell you the transform is right, which is exactly the gap the first
 * bring-up hit: bands drawn in controller space came out as columns and could
 * not say which way round the other axis went.
 *
 * What to look for, with the panel upright:
 *   bands top to bottom, black first  -> frame Y is correct
 *   white square at the TOP-LEFT      -> frame X is correct, no mirror
 *   second band darker than the third -> the mid greys are the right way round
 * Either of the first two wrong pins which axis to invert. */
static void ssd1677_show_color_bars(void)
{
    uint8_t *frame = malloc(EPD_BUF_BYTES);
    if (!frame) {
        ESP_LOGE(TAG, "selftest: out of memory for a %u byte frame",
                 (unsigned)EPD_BUF_BYTES);
        return;
    }
    const int BAND_H = EPD_HEIGHT / 8;
    const int stride = EPD_WIDTH / 4;

    for (int fy = 0; fy < EPD_HEIGHT; fy++) {
        int band = fy / BAND_H;
        if (band > 3) band = 3;                 /* lower half: stripes, below */
        uint8_t g = (uint8_t)band;              /* 0 = black .. 3 = white */
        uint8_t fill = (uint8_t)((g << 6) | (g << 4) | (g << 2) | g);
        memset(frame + (size_t)fy * stride, fill, stride);
    }
    /* Bottom half: FINE detail, which is the thing bands cannot test.
     *
     * A uniform block has every byte in the row identical, so a wrong stride,
     * a reversed bit order or an off-by-one in the transpose is completely
     * invisible in it -- the bands rendered perfectly while real content came
     * out as snow, which is exactly that gap.
     *
     * Left column pair: 1px vertical black/white stripes, which exercise bit
     * ORDER within a byte. Right: 1px horizontal stripes, which exercise the
     * row STRIDE. Clean lines mean the packing is right; moire, smearing or
     * noise localises which of the two is wrong. */
    for (int fy = EPD_HEIGHT / 2; fy < EPD_HEIGHT; fy++) {
        for (int fx = 0; fx < EPD_WIDTH; fx++) {
            int black = (fx < EPD_WIDTH / 2) ? (fx & 1) : (fy & 1);
            uint8_t g = black ? 0 : 3;
            size_t i = (size_t)fy * stride + (fx >> 2);
            int sh = (3 - (fx & 3)) * 2;
            frame[i] = (uint8_t)((frame[i] & ~(0x3 << sh)) | (g << sh));
        }
    }

    /* Orientation wedge: a WHITE square in the frame's top-left corner.
     *
     * White, not black: it sits inside band 0, which is black, so a black wedge
     * is invisible -- which is exactly how the first version of this shipped.
     * Against band 0 it reads in every orientation, so its position identifies
     * both axes at once however the glass turns out to be mounted. */
    int WEDGE = (EPD_WIDTH < EPD_HEIGHT ? EPD_WIDTH : EPD_HEIGHT) / 10;
    if (WEDGE > BAND_H / 2) WEDGE = BAND_H / 2;   /* stay inside the black band */
    for (int fy = 0; fy < WEDGE; fy++)
        memset(frame + (size_t)fy * stride, 0xff, WEDGE / 4);

    ssd1677_display(frame);
    free(frame);
}

/* Transport check: alternating pixels across the whole frame. */
static void ssd1677_show_palette_sweep(void)
{
    uint8_t *frame = malloc(EPD_BUF_BYTES);
    if (!frame) return;
    memset(frame, 0x36, EPD_BUF_BYTES);   /* 00 11 01 10 -> visible texture */
    ssd1677_display(frame);
    free(frame);
}

#endif /* EPD_MONO */

static void ssd1677_sleep(void)
{
#if EPD_HAVE_SSD2677
    if (IS_SSD2677()) {
        ssd2677_sleep_cmds();
    } else
#endif
    {
#ifndef EPD_MONO
        fast_power_settled();
#endif
#ifdef EPD_SSD1677_X4_FACTORY_GRAY
        static const uint8_t DEEP[] = {0x03};  /* X4 factory deep sleep */
#else
        static const uint8_t DEEP[] = {0x01};
#endif
        cmd_data(SSD_SLEEP, DEEP, sizeof DEEP);
    }
#ifndef EPD_MONO
    s_ram_mono = false;   /* the rail is cut below: the RAM does not survive it */
    s_ram_codes = false;
#endif
    vTaskDelay(pdMS_TO_TICKS(100));
#if EPD_HAVE_EN
#  ifdef BOARD_FRONTLIGHT_M5PM1
    /* The PaperMono's frontlight LEDs hang off this same rail: keep it up
     * while a light level is set, or the light only ever shows during a
     * refresh. The controller is already in deep sleep mode 1 by now, so
     * the rail carries only the LEDs and the controller's sleep current. */
    if (!m5pm1_frontlight_active()) EN_SET(0);
#  else
    EN_SET(0);    /* cut panel power */
#  endif
#endif
}

#ifndef EPD_MONO
/* ---------- partial refresh (overlay feature) ----------
 *
 * Windowed two-tone repaint inside the 4-gray frame, for tap echo, touch-v3
 * primitives and frame patches. The controller's partial waveform is a
 * DIFFERENTIAL one: it drives each pixel from the pair (old bit in 0x26, new
 * bit in 0x24), so both planes of the window have to hold black-and-white
 * content when it runs. After a gray paint they hold the two gray planes
 * instead, which is why the driver keeps s_shadow: a 1bpp controller-layout
 * copy of what the glass shows, thresholded from every full paint and updated
 * by every partial, and writes the window's OLD bits from it.
 *
 * Coordinates arrive in FRAME space and go through the same transpose as the
 * full path: a frame rect (x,y,w,h) is controller columns [y, y+h) on rows
 * [x, x+w), widened so the column range is byte-aligned (RAM writes are byte
 * wide along X). The rest of the panel is untouched.
 *
 * Polarity: the mono waveform reads 1 = white, so the threshold is the frame
 * value's high bit (levels 2 and 3 -> white). SSD1677_PARTIAL_INVERT flips it
 * for a glass that comes out negative in the -overlaytest env.
 *
 * Only in the 4-gray build: the mono build's frame is already the plane the
 * waveform wants, and no mono board advertises overlay today. */
#ifndef SSD1677_PARTIAL_INVERT
#define SSD1677_PARTIAL_INVERT 0
#endif

static inline uint8_t mono_bit_of_gray(uint8_t g)
{
    uint8_t b = (uint8_t)((g >> 1) & 1);
    return SSD1677_PARTIAL_INVERT ? (uint8_t)(b ^ 1) : b;
}

/* Frame pixel at CONTROLLER coordinates, through the same mapping as
 * gray_send_plane(): controller row cy, column cx. */
static inline uint8_t scan_px(const uint8_t *image, int cx, int cy)
{
    const int my = mirror_y(cy);
#if EPD_SSD1677_TRANSPOSE
    return frame_px(image, my, cx);
#else
    return frame_px(image, cx, my);
#endif
}

/* Rebuild the shadow from a frame that has just been painted in full. */
static void shadow_rebuild(const uint8_t *image)
{
    if (!s_shadow) {
        s_shadow = heap_caps_malloc(SHADOW_BYTES, TESSERAE_FB_CAPS);
        if (!s_shadow) { ESP_LOGW(TAG, "no memory for the partial shadow"); return; }
    }
    for (int cy = 0; cy < EPD_PANEL_SCAN_H; cy++) {
        uint8_t *row = s_shadow + (size_t)cy * SHADOW_STRIDE;
        for (int b = 0; b < SHADOW_STRIDE; b++) {
            uint8_t o = 0;
            for (int k = 0; k < 8; k++)
                o = (uint8_t)((o << 1) | mono_bit_of_gray(scan_px(image, b * 8 + k, cy)));
            row[b] = o;
        }
    }
#if FAST_PARTIAL_BUILT
    if (s_fast_partial) {
        if (!s_shown) s_shown = heap_caps_malloc(EPD_BUF_BYTES, TESSERAE_FB_CAPS);
        if (!s_shown) { ESP_LOGW(TAG, "no memory for the shown frame"); s_shadow_valid = false; return; }
        memcpy(s_shown, image, EPD_BUF_BYTES);
    }
#endif
    s_shadow_valid = true;
}

/* RAM window + write counters, in controller pixels. cx0 must be a multiple
 * of 8 and cx1 the last pixel of a whole byte (data entry 0x03: X then Y). */
static void set_ram_window(int cx0, int cx1, int cy0, int cy1)
{
    const uint8_t xw[] = {(uint8_t)(cx0 & 0xff), (uint8_t)(cx0 >> 8),
                          (uint8_t)(cx1 & 0xff), (uint8_t)(cx1 >> 8)};
    const uint8_t yw[] = {(uint8_t)(cy0 & 0xff), (uint8_t)(cy0 >> 8),
                          (uint8_t)(cy1 & 0xff), (uint8_t)(cy1 >> 8)};
    const uint8_t xa[] = {(uint8_t)(cx0 & 0xff), (uint8_t)(cx0 >> 8)};
    const uint8_t ya[] = {(uint8_t)(cy0 & 0xff), (uint8_t)(cy0 >> 8)};
    cmd_data(SSD_RAM_X, xw, sizeof xw);
    cmd_data(SSD_RAM_Y, yw, sizeof yw);
    cmd_data(SSD_RAM_X_ADDR, xa, sizeof xa);
    cmd_data(SSD_RAM_Y_ADDR, ya, sizeof ya);
}

/* ---------- fast partial (opt-in: -DSSD1677_FAST_PARTIAL=1) ----------
 *
 * The two-tone partial below runs the panel's own partial waveform, which
 * takes about 620 ms whatever changed and prints black and white only. This
 * one loads short waveforms of its own into the controller's registers and
 * drives only the pixels that change, in up to two steps:
 *
 * 1. To the ends. A pixel that changed and is not yet at the black or white
 *    end of its new ink's half is driven there:
 *
 *      code  0x26 0x24   drive
 *       0     0    0     none (the pixel keeps what it shows)
 *       1     0    1     towards black, SSD1677_FAST_BLACK_FRAMES frames
 *       2     1    0     towards white, SSD1677_FAST_WHITE_FRAMES frames
 *
 * 2. Greys, only when a changed pixel is to be grey. From the end step 1 left
 *    it at, a short pulse the other way: towards black for the light grey
 *    (SSD1677_FAST_LIGHT_FRAMES, code 1), towards white for the dark one
 *    (SSD1677_FAST_DARK_FRAMES, code 2).
 *
 * The two planes of RAM say each pixel's code, so outside the window both are
 * zero. The register layout (0x32: five rows of ten bytes of voltage choices,
 * two bits a frame, 01 towards black and 10 towards white on this panel; ten
 * groups of five timing bytes; five frame rates), the voltages and the update
 * byte 0xCF are those of the open-x4-epaper community SDK's grey pass for
 * this controller (MIT). Making greys as a second step after a black-and-white
 * one, and the two pulse lengths (five frames for the light grey, four for
 * the dark one), follow Tessera's SSD1677 grey-parts driver
 * (github.com/MaxGramser/homeassistant_espscreen,
 * components/paper_glass/grey_parts.h, AGPL-3.0). The frame counts of step 1
 * are this driver's own, and all four counts were checked by camera on a
 * reTerminal Sticky against the levels the panel's own waveform prints; the
 * numbers are below. The waveform itself is put together by fast_lut_build().
 *
 * What a code drives in a waveform's LAST frame it goes on driving after the
 * waveform, for as long as the controller keeps its voltages up: until the
 * next step starts or the power-down ends. Measured with a camera on a unit
 * (2026-12-18, 27 C, black 0 and white 1 as a full refresh leaves them):
 *
 *   - a grey pulse that ended on the last frame overshot by far (5 frames
 *     towards black gave 0.15 where 4 gave 0.88), so step 2 ends with a frame
 *     in which nothing is driven. With it, 5 frames give a light grey of
 *     0.74 to 0.80 (full refresh 0.80) and 4 a dark grey of 0.27 to 0.33
 *     (0.37; 5 frames gave 0.45).
 *   - step 1 is helped by it. Alone, 8 to 16 frames all end at black 0.01 to
 *     0.08 and white 0.90 to 0.95, so it runs 12. With step 2 to follow, how
 *     much help it got depended on how long the codes of step 2 took to
 *     send, and the dark grey moved with it. So there it ends on an undriven
 *     frame too and runs 32, which reaches black by itself.
 *
 * Known gap: a dark grey on a pixel that is black already is pulsed from a
 * black that has sat, and comes out too dark (about 0.2). Driving that black
 * again first made it worse (0.10).
 *
 * Greys made by a pulse are a little less even than a full refresh's. Not
 * temperature compensated. */
#if FAST_PARTIAL_BUILT
/* Step 1 when step 2 follows it. 32 and not 24: on a unit warming from 15
 * to 26 C, black to white read 0.82 cold and 0.95 warm at 24 frames, 0.91
 * and 0.99 at 32, for 41 ms. */
#ifndef SSD1677_FAST_BLACK_FRAMES
#define SSD1677_FAST_BLACK_FRAMES 32
#endif
#ifndef SSD1677_FAST_WHITE_FRAMES
#define SSD1677_FAST_WHITE_FRAMES 32
#endif
/* Step 1 when it is the whole update, black and white alike. */
#ifndef SSD1677_FAST_ENDS_ONLY_FRAMES
#define SSD1677_FAST_ENDS_ONLY_FRAMES 12
#endif
#ifndef SSD1677_FAST_LIGHT_FRAMES
#define SSD1677_FAST_LIGHT_FRAMES 5
#endif
#ifndef SSD1677_FAST_DARK_FRAMES
#define SSD1677_FAST_DARK_FRAMES 4
#endif
#define FAST_LUT_BYTES 105
#define FAST_MAX_FRAMES 40   /* ten groups of four one-frame phases */

/* Update bytes for the register waveform. Most of a short refresh is not the
 * driving but the controller bringing its drive voltages up and taking them
 * down again (measured on a unit, 2026-12-02: with 0xCF, which does both, 16
 * frames took 313 ms and 5 frames 256 ms: about 5 ms a frame and 230 ms around
 * them). So each step displays and leaves the voltages up, and after the last
 * one the controller is told to take them down without being waited for
 * (fast_power_settled). */
#define FAST_UPD_STAY  0xcc   /* clock and analog on, display, stay on */
#define FAST_UPD_SHOW  0x0c   /* display, with what is already on */
#define FAST_UPD_DOWN  0x03   /* analog off, clock off */

/* Register 0x32 as this controller lays it out, 105 bytes:
 *
 *   0..49     what to drive. A row of ten bytes for each of the four codes,
 *             then one for the common electrode. A byte is a group of four
 *             slots, two bits a slot, the first slot in the top bits.
 *   50..99    how long. Ten groups of five bytes: the frames each of the
 *             group's four slots lasts, then how often the group repeats.
 *   100..104  the frame rate, a byte for two groups.
 *
 * Every slot is used as one frame here, so slot n is frame n. */
enum {
    FAST_LUT_DRIVE      = 0,    /* first byte of code 0's row */
    FAST_LUT_ROW        = 10,   /* bytes a row */
    FAST_LUT_TIME       = 50,   /* first byte of group 0's timing */
    FAST_LUT_TIME_GROUP = 5,    /* bytes a group */
    FAST_LUT_RATE       = 100,
    FAST_LUT_RATES      = 5,
    FAST_LUT_SLOTS      = 4,    /* slots a group */
};
#define FAST_TO_BLACK   1       /* a slot's two bits, on this panel */
#define FAST_TO_WHITE   2
#define FAST_FRAME_RATE 0x8f

/* One code's pulse: what it drives, and for how many frames from the start. */
typedef struct {
    uint8_t code;
    uint8_t drive;
    uint8_t frames;
} fast_pulse_t;

/* Set what `code` drives during frame `frame`. */
static void fast_lut_slot(uint8_t *lut, int code, int frame, uint8_t drive)
{
    uint8_t *group = lut + FAST_LUT_DRIVE + code * FAST_LUT_ROW + frame / FAST_LUT_SLOTS;
    const int shift = 2 * (FAST_LUT_SLOTS - 1 - frame % FAST_LUT_SLOTS);
    *group = (uint8_t)((*group & ~(3u << shift)) | ((unsigned)drive << shift));
}

/* A waveform of `n` pulses that start together, followed by `idle` frames in
 * which nothing is driven. A code without a pulse is not driven at all. */
static void fast_lut_build(uint8_t lut[FAST_LUT_BYTES], const fast_pulse_t *pulses, int n, int idle)
{
    memset(lut, 0, FAST_LUT_BYTES);
    int length = 0;
    for (int i = 0; i < n; i++) {
        for (int frame = 0; frame < pulses[i].frames; frame++)
            fast_lut_slot(lut, pulses[i].code, frame, pulses[i].drive);
        if (pulses[i].frames > length) length = pulses[i].frames;
    }
    length += idle;
    for (int frame = 0; frame < length; frame++) {
        uint8_t *timing = lut + FAST_LUT_TIME + (frame / FAST_LUT_SLOTS) * FAST_LUT_TIME_GROUP;
        timing[frame % FAST_LUT_SLOTS] = 1;
    }
    memset(lut + FAST_LUT_RATE, FAST_FRAME_RATE, FAST_LUT_RATES);
}

/* Load a waveform that drives code 1 towards black and code 2 towards white
 * for the given numbers of frames, and refresh with it. */
static void fast_refresh(int black, int white, bool rest, uint8_t update, const char *what)
{
    if (black > FAST_MAX_FRAMES - 1) black = FAST_MAX_FRAMES - 1;
    if (white > FAST_MAX_FRAMES - 1) white = FAST_MAX_FRAMES - 1;
    const fast_pulse_t pulses[] = {
        {.code = 1, .drive = FAST_TO_BLACK, .frames = (uint8_t)black},
        {.code = 2, .drive = FAST_TO_WHITE, .frames = (uint8_t)white},
    };
    /* `rest`: one more frame in which nothing is driven. Whatever a code
     * drives in the waveform's last frame, it goes on driving while the
     * controller keeps its voltages up afterwards, for as long as that is. */
    uint8_t lut[FAST_LUT_BYTES];
    fast_lut_build(lut, pulses, 2, rest ? 1 : 0);

    static const uint8_t BORDER_HIZ[] = {0xc0};
    static const uint8_t VGH[] = {0x17};
    static const uint8_t VSH_VSL[] = {0x41, 0xa8, 0x32};
    static const uint8_t VCOM[] = {0x30};
    cmd_data(SSD_BORDER, BORDER_HIZ, sizeof BORDER_HIZ);
    cmd_data(0x32, lut, sizeof lut);
    cmd_data(0x03, VGH, sizeof VGH);
    cmd_data(0x04, VSH_VSL, sizeof VSH_VSL);
    cmd_data(0x2c, VCOM, sizeof VCOM);
    s_lut_dirty = true;
    trigger_refresh_mode(update, what);
}

/* Zero one window of both planes: code 0, not driven. */
static void fast_zero_window(int cx0, int cx1, int cy0, int cy1)
{
    static const uint8_t ZEROS[EPD_PANEL_SCAN_W / 8] = {0};
    static const uint8_t PLANES[] = {SSD_DTM1, SSD_DTM2};
    for (size_t p = 0; p < sizeof PLANES; p++) {
        set_ram_window(cx0, cx1 - 1, cy0, cy1 - 1);
        gpio_set_level(EPD_PIN_CS, 0);
        send_cmd(PLANES[p]);
        for (int cy = cy0; cy < cy1; cy++) send_data(ZEROS, (size_t)((cx1 - cx0) / 8));
        gpio_set_level(EPD_PIN_CS, 1);
    }
}

/* What each pixel of the window is to be driven with, a byte a pixel in the
 * controller's order: bit 0 towards black in step 1, bit 1 towards white in
 * step 1, bit 2 the light grey's pulse (towards black) in step 2, bit 3 the
 * dark grey's (towards white). Zero for a pixel that stays as it is. Sorted
 * once, in the frame's own order where four pixels that stay cost one
 * compare, and then sent as planes: walking the frame pixel by pixel for each
 * plane took 1.7 s of a 480 x 640 update, against 0.2 s of driving. */
#define FAST_K1 1
#define FAST_W1 2
#define FAST_L2 4
#define FAST_D2 8

/* The frame rect a controller window covers. */
static void fast_frame_rect(int cx0, int cx1, int cy0, int cy1, int *fx0, int *fx1, int *fy0, int *fy1)
{
    const int my0 = EPD_MIRROR_Y ? EPD_PANEL_SCAN_H - cy1 : cy0, my1 = EPD_MIRROR_Y ? EPD_PANEL_SCAN_H - cy0 : cy1;
#if EPD_SSD1677_TRANSPOSE
    *fx0 = my0; *fx1 = my1; *fy0 = cx0; *fy1 = cx1;
#else
    *fx0 = cx0; *fx1 = cx1; *fy0 = my0; *fy1 = my1;
#endif
}

/* Returns NULL without memory. *found: bit 0 when step 1 has a pixel to
 * drive, bit 1 when step 2 has. */
static uint8_t *fast_sort(const uint8_t *image, int cx0, int cx1, int cy0, int cy1, int *found)
{
    const int cw = cx1 - cx0;
    uint8_t *kind = heap_caps_calloc(1, (size_t)cw * (cy1 - cy0), TESSERAE_FB_CAPS);
    *found = 0;
    if (!kind) return NULL;
    int fx0, fx1, fy0, fy1;
    fast_frame_rect(cx0, cx1, cy0, cy1, &fx0, &fx1, &fy0, &fy1);
    for (int fy = fy0; fy < fy1; fy++) {
        const uint8_t *a = s_shown + (size_t)fy * (EPD_WIDTH / 4), *b = image + (size_t)fy * (EPD_WIDTH / 4);
        for (int fx = fx0; fx < fx1;) {
            if (!(fx & 3) && fx + 4 <= fx1 && a[fx >> 2] == b[fx >> 2]) { fx += 4; continue; }
            const int shift = (3 - (fx & 3)) * 2;
            const uint8_t was = (uint8_t)((a[fx >> 2] >> shift) & 3), now = (uint8_t)((b[fx >> 2] >> shift) & 3);
            if (was != now) {
#if EPD_SSD1677_TRANSPOSE
                const int cx = fy, cy = mirror_y(fx);
#else
                const int cx = fx, cy = mirror_y(fy);
#endif
                uint8_t k = 0;
                if (now <= 1 && was != 0) k |= FAST_K1;
                if (now >= 2 && was != 3) k |= FAST_W1;
                if (now == 2) k |= FAST_L2;
                if (now == 1) k |= FAST_D2;
                kind[(size_t)(cy - cy0) * cw + (cx - cx0)] = k;
                if (k & (FAST_K1 | FAST_W1)) *found |= 1;
                if (k & (FAST_L2 | FAST_D2)) *found |= 2;
            }
            fx++;
        }
    }
    return kind;
}

/* One step's codes into both planes of the window: 0x24 from `black`, 0x26
 * from `white`, each a bit of the sorted bytes. */
static void fast_write_codes(const uint8_t *kind, int cx0, int cx1, int cy0, int cy1, uint8_t black, uint8_t white)
{
    const int cw = cx1 - cx0, nb = cw / 8;
    for (int plane = 0; plane < 2; plane++) {
        const uint8_t bit = plane == 0 ? black : white;
        set_ram_window(cx0, cx1 - 1, cy0, cy1 - 1);
        gpio_set_level(EPD_PIN_CS, 0);
        send_cmd(plane == 0 ? SSD_DTM1 : SSD_DTM2);
        for (int cy = cy0; cy < cy1; cy++) {
            uint8_t row[EPD_PANEL_SCAN_W / 8];
            const uint8_t *k = kind + (size_t)(cy - cy0) * cw;
            for (int b = 0; b < nb; b++, k += 8) {
                uint8_t bits = 0;
                for (int i = 0; i < 8; i++) bits = (uint8_t)((bits << 1) | ((k[i] & bit) ? 1 : 0));
                row[b] = bits;
            }
            send_data(row, (size_t)nb);
        }
        gpio_set_level(EPD_PIN_CS, 1);
    }
}

/* The window in controller pixels, column range byte-aligned, ends exclusive. */
static void ssd1677_partial_fast(const uint8_t *image, int cx0, int cx1, int cy0, int cy1)
{
    int64_t t0 = esp_timer_get_time();
    int found = 0;
    uint8_t *kind = fast_sort(image, cx0, cx1, cy0, cy1, &found);
    if (!kind) {
        ESP_LOGW(TAG, "no memory for the fast partial; full repaint");
        ssd1677_display(image);
        return;
    }
    if (!found) { free(kind); return; }   /* the glass already shows it */
    const bool greys = (found & 2) != 0;
    int64_t t1 = esp_timer_get_time();

    bus_hold();
    fast_power_settled();

    if (s_ram_codes) fast_zero_window(s_ram_win.cx0, s_ram_win.cx1, s_ram_win.cy0, s_ram_win.cy1);
    else             fast_zero_window(0, EPD_PANEL_SCAN_W, 0, EPD_PANEL_SCAN_H);
    s_ram_codes = true;
    s_ram_mono = false;
    s_ram_win.cx0 = cx0; s_ram_win.cx1 = cx1; s_ram_win.cy0 = cy0; s_ram_win.cy1 = cy1;

    if (found & 1) {
        fast_write_codes(kind, cx0, cx1, cy0, cy1, FAST_K1, FAST_W1);
        /* With step 2 to follow, step 1 is the longer one and ends on an
         * undriven frame; see the note on a waveform's last frame above. */
        if (greys)
            fast_refresh(BENCH_KNOB(5, SSD1677_FAST_BLACK_FRAMES), BENCH_KNOB(5, SSD1677_FAST_WHITE_FRAMES), true, FAST_UPD_STAY,
                         "fast partial, to the ends");
        else
            fast_refresh(SSD1677_FAST_ENDS_ONLY_FRAMES, SSD1677_FAST_ENDS_ONLY_FRAMES, false, FAST_UPD_STAY,
                         "fast partial, to the ends");
    }
    if (greys) {
        fast_write_codes(kind, cx0, cx1, cy0, cy1, FAST_L2, FAST_D2);
        /* With the voltages already up from step 1, display alone. */
        fast_refresh(BENCH_KNOB(6, SSD1677_FAST_LIGHT_FRAMES), BENCH_KNOB(7, SSD1677_FAST_DARK_FRAMES), true,
                     (found & 1) ? FAST_UPD_SHOW : FAST_UPD_STAY, "fast partial, greys");
    }
    /* Leave the window at the full panel for whatever paints next, before the
     * controller is busy again. */
    set_ram_window(0, EPD_PANEL_SCAN_W - 1, 0, EPD_PANEL_SCAN_H - 1);
    {
        /* Voltages down, in the controller's own time. */
        static const uint8_t DOWN[] = {FAST_UPD_DOWN};
        cmd_data(SSD_UPD_CTRL, DOWN, sizeof DOWN);
        cmd_data(SSD_TRIGGER, NULL, 0);
        s_power_down_pending = true;
    }
    bus_release();

    /* What the glass shows now, for the next partial: the shadow, then the frame. */
    const int cw = cx1 - cx0;
    for (int cy = cy0; cy < cy1; cy++) {
        const uint8_t *k = kind + (size_t)(cy - cy0) * cw;
        uint8_t *sh = s_shadow + (size_t)cy * SHADOW_STRIDE + cx0 / 8;
        for (int i = 0; i < cw; i++) {
            if (!k[i]) continue;
            const uint8_t m = (uint8_t)(0x80 >> (i & 7));
            const bool light = (k[i] & (FAST_W1 | FAST_L2)) != 0;
            if (SSD1677_PARTIAL_INVERT ? !light : light) sh[i >> 3] |= m;
            else                                         sh[i >> 3] &= (uint8_t)~m;
        }
    }
    free(kind);
    int fx0, fx1, fy0, fy1;
    fast_frame_rect(cx0, cx1, cy0, cy1, &fx0, &fx1, &fy0, &fy1);
    for (int fy = fy0; fy < fy1; fy++) {
        uint8_t *a = s_shown + (size_t)fy * (EPD_WIDTH / 4);
        const uint8_t *b = image + (size_t)fy * (EPD_WIDTH / 4);
        for (int fx = fx0; fx < fx1;) {
            if (!(fx & 3) && fx + 4 <= fx1) { a[fx >> 2] = b[fx >> 2]; fx += 4; continue; }
            const int shift = (3 - (fx & 3)) * 2;
            a[fx >> 2] = (uint8_t)((a[fx >> 2] & ~(3 << shift)) | (b[fx >> 2] & (3 << shift)));
            fx++;
        }
    }

    s_partial_since_full = true;
    ESP_LOGI(TAG, "fast partial scan cols %d..%d rows %d..%d: sorting %d ms, %d ms in all%s%s",
             cx0, cx1 - 1, cy0, cy1 - 1, (int)((t1 - t0) / 1000), (int)((esp_timer_get_time() - t0) / 1000),
             (found & 1) ? "" : ", nothing to the ends", greys ? ", greys" : "");
}
#endif /* FAST_PARTIAL_BUILT */

static void ssd1677_partial_two_tone(const uint8_t *image, int x, int y, int w, int h)
{
#if EPD_HAVE_SSD2677
    if (IS_SSD2677()) {
#if S26_PARTIAL_BUILT
#if EPD_SSD2677_GREY_PARTIAL
        if (s_s26_partial) { ssd2677_partial_grey(image, x, y, w, h); return; }
#else
        if (s_s26_partial) { ssd2677_partial_two_tone(image, x, y, w, h); return; }
#endif
#endif
        ssd2677_display(image);   /* see EPD_SSD2677_PARTIAL */
        return;
    }
#endif
    /* Clamp to the frame. */
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > EPD_WIDTH)  w = EPD_WIDTH - x;
    if (y + h > EPD_HEIGHT) h = EPD_HEIGHT - y;
    if (w <= 0 || h <= 0) return;

    if (!s_shadow_valid) {
        /* Nothing trustworthy to diff against (first paint after init went
         * through some other path): repaint the whole frame instead. */
        ESP_LOGW(TAG, "partial without a shadow; full repaint");
        ssd1677_display(image);
        return;
    }

    /* Frame rect -> controller rect, then byte-align the column range. */
#if EPD_SSD1677_TRANSPOSE
    int cx0 = y, cxw = h, cy0 = x, cyh = w;
#else
    int cx0 = x, cxw = w, cy0 = y, cyh = h;
#endif
    if (EPD_MIRROR_Y) cy0 = EPD_PANEL_SCAN_H - cy0 - cyh;
    int cx1 = cx0 + cxw;                 /* exclusive */
    cx0 &= ~7;
    cx1 = (cx1 + 7) & ~7;
    if (cx1 > EPD_PANEL_SCAN_W) cx1 = EPD_PANEL_SCAN_W;
    const int nb = (cx1 - cx0) / 8;      /* bytes per window row */
    const int cy1 = cy0 + cyh;           /* exclusive */

#if FAST_PARTIAL_BUILT
    if (s_fast_partial && s_shown) {
        ssd1677_partial_fast(image, cx0, cx1, cy0, cy1);
        return;
    }
#endif

    int64_t t0 = esp_timer_get_time();
    bus_hold();

    if (SSD1677_PARTIAL_KEEP_RAM && s_ram_mono) {
        /* The RAM is as the last partial left it (see s_ram_mono): only that
         * partial's window of 0x26 is behind, so only it is written. This is
         * the common case while the panel stays up between partials, and it
         * saves the two panel-wide plane writes below (about 200 ms). */
        const int pnb = (s_ram_win.cx1 - s_ram_win.cx0) / 8;
        set_ram_window(s_ram_win.cx0, s_ram_win.cx1 - 1, s_ram_win.cy0, s_ram_win.cy1 - 1);
        gpio_set_level(EPD_PIN_CS, 0);
        send_cmd(SSD_DTM2);
        for (int cy = s_ram_win.cy0; cy < s_ram_win.cy1; cy++)
            send_data(s_shadow + (size_t)cy * SHADOW_STRIDE + s_ram_win.cx0 / 8, (size_t)pnb);
        gpio_set_level(EPD_PIN_CS, 1);
    } else {
        /* Seed BOTH planes, panel-wide, from the shadow first. The partial
         * waveform runs over the whole panel, not just the window we write:
         * every pixel whose 0x24 and 0x26 bits differ gets driven. After a gray
         * paint the RAM holds the two gray planes, which differ for every grey
         * pixel, so a window update dimmed the rest of the page (seen on the
         * bench). With both planes equal to the mono shadow everywhere, every
         * pixel outside the window is "no change" and keeps whatever grey the
         * glass shows. Two plane writes cost about 200 ms on this bus, paid on
         * the first partial after a full paint or an init, and on every
         * partial where the panel is power-cycled between them. */
        set_ram_window(0, EPD_PANEL_SCAN_W - 1, 0, EPD_PANEL_SCAN_H - 1);
        gpio_set_level(EPD_PIN_CS, 0);
        send_cmd(SSD_DTM1);
        for (int cy = 0; cy < EPD_PANEL_SCAN_H; cy++)
            send_data(s_shadow + (size_t)cy * SHADOW_STRIDE, SHADOW_STRIDE);
        gpio_set_level(EPD_PIN_CS, 1);
        set_ram_window(0, EPD_PANEL_SCAN_W - 1, 0, EPD_PANEL_SCAN_H - 1);
        gpio_set_level(EPD_PIN_CS, 0);
        send_cmd(SSD_DTM2);
        for (int cy = 0; cy < EPD_PANEL_SCAN_H; cy++)
            send_data(s_shadow + (size_t)cy * SHADOW_STRIDE, SHADOW_STRIDE);
        gpio_set_level(EPD_PIN_CS, 1);
    }

    /* New bits into 0x24 for the window only, row by row (the row buffer
     * lives on the stack, in internal RAM, which is what the SPI path wants).
     * 0x26 already holds the old bits from the seed above. */
    set_ram_window(cx0, cx1 - 1, cy0, cy1 - 1);
    gpio_set_level(EPD_PIN_CS, 0);
    send_cmd(SSD_DTM1);
    for (int cy = cy0; cy < cy1; cy++) {
        uint8_t row[EPD_PANEL_SCAN_W / 8];
        for (int b = 0; b < nb; b++) {
            uint8_t o = 0;
            for (int k = 0; k < 8; k++)
                o = (uint8_t)((o << 1) | mono_bit_of_gray(scan_px(image, cx0 + b * 8 + k, cy)));
            row[b] = o;
        }
        send_data(row, (size_t)nb);
    }
    gpio_set_level(EPD_PIN_CS, 1);

    /* Now the shadow may take the new bits. */
    for (int cy = cy0; cy < cy1; cy++) {
        uint8_t *sh = s_shadow + (size_t)cy * SHADOW_STRIDE + cx0 / 8;
        for (int b = 0; b < nb; b++) {
            uint8_t o = 0;
            for (int k = 0; k < 8; k++)
                o = (uint8_t)((o << 1) | mono_bit_of_gray(scan_px(image, cx0 + b * 8 + k, cy)));
            sh[b] = o;
        }
    }

    static const uint8_t BORDER_P[] = {SSD_BORDER_PARTIAL};
    cmd_data(SSD_BORDER, BORDER_P, sizeof BORDER_P);
    trigger_refresh_mode(SSD_UPD_PARTIAL, "partial");

    /* Leave the window at the full panel for whatever paints next. */
    set_ram_window(0, EPD_PANEL_SCAN_W - 1, 0, EPD_PANEL_SCAN_H - 1);
    bus_release();
    s_partial_since_full = true;
    s_ram_mono = true;
    s_ram_win.cx0 = cx0; s_ram_win.cx1 = cx1; s_ram_win.cy0 = cy0; s_ram_win.cy1 = cy1;
    ESP_LOGI(TAG, "partial (%d,%d %dx%d) -> scan cols %d..%d rows %d..%d in %lld ms",
             x, y, w, h, cx0, cx1 - 1, cy0, cy1 - 1,
             (long long)((esp_timer_get_time() - t0) / 1000));
}

static void ssd1677_display_partial(const uint8_t *image, int x, int y, int w,
                                    int h, bool fast)
{
    /* No grayscale partial exists on this glass: a quality request is a
     * full 4-gray repaint, which is what the overlay hygiene pass wants. */
    if (fast) ssd1677_partial_two_tone(image, x, y, w, h);
    else      ssd1677_display(image);
}

static void ssd1677_display_partial_mode(const uint8_t *image, int x, int y,
                                         int w, int h, epd_refresh_t mode)
{
    if (mode == EPD_RF_A2 || mode == EPD_RF_DU)
        ssd1677_partial_two_tone(image, x, y, w, h);
    else
        ssd1677_display(image);
}

/* Only the two-tone path with a shadow stays inside the rect; everything else
 * above is a full repaint. The shadow does not survive the MCU's deep sleep.
 * On an SSD2677 every partial is a full repaint (EPD_SSD2677_PARTIAL). */
static bool ssd1677_partial_rect_safe(epd_refresh_t mode)
{
#if EPD_HAVE_SSD2677
    if (IS_SSD2677() && !s_s26_partial) return false;
#endif
    return (mode == EPD_RF_A2 || mode == EPD_RF_DU) && s_shadow_valid;
}
#endif /* !EPD_MONO */

#if EPD_HAVE_SSD2677
/* ---------- SSD2677 (later Sticky units) ----------
 *
 * Same glass, same pins, a different controller. Despite the name it does not
 * speak the SSD16xx command set at all. It is driven like a UC8179: panel
 * setting 0x00, power on 0x04, one data command 0x10, refresh 0x12, power off
 * 0x02, deep sleep 0x07. The differences that matter here:
 *
 *   BUSY     active LOW (0 = busy), the opposite of the SSD1677.
 *   Data     ONE stream of 2 bits per pixel, 4 px/byte MSB-first, 200 bytes a
 *            row, where the SSD1677 takes two 1bpp planes.
 *   Waveform chosen from OTP by a code written to 0xE6 and latched with 0xA5,
 *            in temperature buckets. Nothing is uploaded.
 *   Partial  the controller's own: the same 0x10 stream, each pixel carrying
 *            (old bit, new bit), the whole frame sent. It wrecks greys and is
 *            replaced by "the grey partial" below, which also uses the
 *            partial window (0x83).
 *
 * Sequences and constants follow Seeed's own driver for this part: the init
 * table, the reset timing (20 ms low, 10 ms high), the waveform codes and
 * their temperature buckets, and the 0x70 identity read.
 *
 * Checked on glass (#71): detection, init, the 4-gray full paint, orientation
 * and the order of the mid greys. The two-tone partial has the right polarity
 * but is switched off, see EPD_SSD2677_PARTIAL. The switches stay for the
 * bench: EPD_SSD2677_MIRROR_X / _Y, EPD_SSD2677_GRAY_MID_SWAP and
 * EPD_SSD_FORCE_IC. */

/* Orientation relative to the SSD1677 path's mapping (controller row cy,
 * column cx reads frame pixel fx = cy, fy = cx on the Sticky). The glass is
 * the same, so the default is no extra mirror. */
#ifndef EPD_SSD2677_MIRROR_X
#define EPD_SSD2677_MIRROR_X 0
#endif
#ifndef EPD_SSD2677_MIRROR_Y
#define EPD_SSD2677_MIRROR_Y 0
#endif

/* The 4-gray waveform's pixel codes run in the frame's own order: 0 = black,
 * 1 = dark, 2 = light, 3 = white, so nothing swaps on the way out. Checked on
 * glass (#71): with the two mid codes exchanged the selftest's second band
 * came out lighter than its third. Set to 1 to exchange them. */
#ifndef EPD_SSD2677_GRAY_MID_SWAP
#define EPD_SSD2677_GRAY_MID_SWAP 0
#endif

/* Force the choice and skip the probe, for the bench: 1677 or 2677. */
#ifndef EPD_SSD_FORCE_IC
#define EPD_SSD_FORCE_IC 0
#endif

#define S26_PANEL_SETTING 0x00
#define S26_POWER_OFF     0x02
#define S26_POWER_ON      0x04
#define S26_BOOSTER       0x06
#define S26_DEEP_SLEEP    0x07
#define S26_DATA          0x10
#define S26_REFRESH       0x12
#define S26_PLL           0x30
#define S26_CDI           0x50
#define S26_RESOLUTION    0x61
#define S26_TIMING        0x62
#define S26_GSST          0x65
#define S26_READ_ID       0x70
#define S26_WF_LATCH      0xa5
#define S26_WF_MODE       0xe0
#define S26_WF_CODE       0xe6
#define S26_ID            0x07   /* what an SSD2677 answers to 0x70 */

#define S26_ROW_BYTES     (EPD_PANEL_SCAN_W / 4)
#define S26_BUSY_TIMEOUT_MS 45000

static bool s26_powered;   /* high voltage on: a partial leaves it up */
/* The controller runs a waveform of ours from its registers (the grey
 * partial), not one of its own: whatever paints with its own next starts from
 * a reset. */
static bool s26_custom;

/* BUSY low = busy. Bounded like wait_idle(), for the same reason. */
static bool s26_wait_ready(void)
{
    int waited = 0;
    bool warned = false;
    while (gpio_get_level(EPD_PIN_BUSY) == 0) {
        waited += epd_busy_sleep(EPD_PIN_BUSY, 1, 10);
        if (!warned && waited >= 10000) {
            ESP_LOGW(TAG, "SSD2677: BUSY still low after 10 s; panel may be stuck");
            warned = true;
        }
        if (waited >= S26_BUSY_TIMEOUT_MS) {
            ESP_LOGE(TAG, "SSD2677: BUSY never released in %d ms; continuing so "
                          "the panel still gets powered down", S26_BUSY_TIMEOUT_MS);
            diag_note_paint(DIAG_PAINT_READY_TIMEOUT);
            return false;
        }
    }
    return true;
}

static void s26_reset(void)
{
    RST_SET(0); vTaskDelay(pdMS_TO_TICKS(20));
    RST_SET(1); vTaskDelay(pdMS_TO_TICKS(10));
}

/* Send a command (0x70 for the identity) and read one byte back on the data line. 0 when the bus gave us
 * no read handle or the transfer failed, which the caller treats as "no
 * answer" and settles by BUSY instead. */
static uint8_t s26_read_byte(uint8_t cmd)
{
    if (!s_spi_rd) return 0;
    uint8_t id = 0;

    spi_device_acquire_bus(s_spi_rd, portMAX_DELAY);
    gpio_set_level(EPD_PIN_CS, 0);
    gpio_set_level(EPD_PIN_DC, 0);
    spi_transaction_t tx = {
        .flags = SPI_TRANS_USE_TXDATA,
        .length = 8,
        .tx_data = {cmd},
    };
    esp_err_t err = spi_device_polling_transmit(s_spi_rd, &tx);
    if (err == ESP_OK) {
        gpio_set_level(EPD_PIN_DC, 1);
        spi_transaction_t rx = {
            .flags = SPI_TRANS_USE_RXDATA,
            .rxlength = 8,
        };
        err = spi_device_polling_transmit(s_spi_rd, &rx);
        if (err == ESP_OK) id = rx.rx_data[0];
    }
    gpio_set_level(EPD_PIN_CS, 1);
    gpio_set_level(EPD_PIN_DC, 0);
    spi_device_release_bus(s_spi_rd);

    if (err != ESP_OK) ESP_LOGW(TAG, "read of 0x%02x failed: %s", cmd, esp_err_to_name(err));
    return id;
}

static uint8_t s26_read_id(void) { return s26_read_byte(S26_READ_ID); }

/* Which controller is behind the glass? Panel power must already be up.
 *
 * Two independent signs, either of which selects the SSD2677:
 *   - it answers 0x07 to command 0x70 (Seeed's own test);
 *   - BUSY rests HIGH once the reset has settled. The SSD1677 rests LOW,
 *     because the two parts use opposite BUSY polarity.
 * The second covers a read that returns nothing, and it is the same symptom
 * the SSD1677 sequence shows on the new part ("BUSY still high after 10 s").
 * Both are taken 150 ms after reset, so neither part is still in its reset
 * busy phase: there each BUSY looks like the other's, and an SSD2677 has been
 * seen to answer 0x00 instead of its ID. The read is tried up to three times
 * for the same reason. */
static bool ssd2677_detect(void)
{
    if (s_ic != IC_UNKNOWN) return s_ic == IC_SSD2677;

#if EPD_SSD_FORCE_IC == 2677
    s_ic = IC_SSD2677;
    ESP_LOGW(TAG, "controller forced to SSD2677 at build time");
#elif EPD_SSD_FORCE_IC == 1677
    s_ic = IC_SSD1677;
    ESP_LOGW(TAG, "controller forced to SSD1677 at build time");
#else
    if (s_ic_rtc == IC_SSD1677 || s_ic_rtc == IC_SSD2677) {
        s_ic = s_ic_rtc;
        return s_ic == IC_SSD2677;
    }
    s26_reset();
    vTaskDelay(pdMS_TO_TICKS(150));
    const int busy = gpio_get_level(EPD_PIN_BUSY);
    uint8_t id = 0;
    int reads = 0;
    while (reads < 3) {
        id = s26_read_id();
        reads++;
        if (id == S26_ID) break;
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    s_ic = (id == S26_ID || busy) ? IC_SSD2677 : IC_SSD1677;
    /* Always logged: a wrong pick shows up as a BUSY timeout, and this line
     * is what says why. */
    ESP_LOGI(TAG, "controller probe: 0x70 -> 0x%02x (read %d of 3), BUSY rests %s: %s",
             id, reads, busy ? "high" : "low",
             s_ic == IC_SSD2677 ? "SSD2677" : "SSD1677");
#endif
    s_ic_rtc = s_ic;
    return s_ic == IC_SSD2677;
}

static void ssd2677_init(void)
{
    s26_reset();
    s26_wait_ready();

    static const uint8_t PSR[]     = {0x2f, 0x0e};
    static const uint8_t BOOSTER[] = {0x0f, 0x8b, 0x93, 0xc1};
    static const uint8_t E7[]      = {0xc1};
    static const uint8_t PLL[]     = {0x08};
    static const uint8_t CDI[]     = {0x77};
    static const uint8_t TIMING[]  = {0x76, 0x76, 0x76, 0x5a, 0x9d, 0x8a, 0x76, 0x62};
    /* 800 x 680 as Seeed writes it, although 480 rows are sent. The value is
     * theirs and is kept as is. */
    static const uint8_t RES[]     = {0x03, 0x20, 0x02, 0xa8};
    static const uint8_t WF_INIT[] = {0x10};
    static const uint8_t GSST[]    = {0x00, 0x00, 0x00, 0x00};
    static const uint8_t E9[]      = {0x01};

    cmd_data(S26_PANEL_SETTING, PSR, sizeof PSR);
    s26_wait_ready();
    cmd_data(S26_BOOSTER, BOOSTER, sizeof BOOSTER);
    cmd_data(0xe7, E7, sizeof E7);
    cmd_data(S26_PLL, PLL, sizeof PLL);
    cmd_data(S26_CDI, CDI, sizeof CDI);
    cmd_data(S26_TIMING, TIMING, sizeof TIMING);
    cmd_data(S26_RESOLUTION, RES, sizeof RES);
    cmd_data(S26_WF_MODE, WF_INIT, sizeof WF_INIT);
    cmd_data(S26_GSST, GSST, sizeof GSST);
    cmd_data(0xe9, E9, sizeof E9);
    s26_wait_ready();

    s26_powered = false;
    s26_custom = false;
    s_partial_since_full = false;   /* the shadow survives; see ssd1677_init() */
    ESP_LOGI(TAG, "init complete (SSD2677 4-gray, scan %dx%d, frame %dx%d)",
             EPD_PANEL_SCAN_W, EPD_PANEL_SCAN_H, EPD_WIDTH, EPD_HEIGHT);
}

/* Ambient temperature for the waveform bucket, whole degrees, 0..127. From
 * the board's SHT40 rather than the controller's own sensor (command 0x40),
 * which would need a second read on the data line in the middle of a paint.
 * Seeed's driver takes an external reading the same way when it is given one.
 * 25 when the sensor does not answer, which lands in the room-temperature
 * bucket of every table below. */
static uint8_t s26_temperature(void)
{
#ifdef BOARD_HAS_SHT4X
    sht4x_sample_t s;
    if (sht4x_read(&s) == ESP_OK) {
        if (!(s.temperature_c > 0.0f)) return 0;
        if (s.temperature_c >= 127.0f) return 127;
        return (uint8_t)(s.temperature_c + 0.5f);
    }
#endif
    return 25;
}

/* The four-grey waveform, one code at every temperature. Up to 15 C this
 * used to be 0xf1, which on the unit measured is a two-tone waveform: it
 * printed dark grey as white and light grey as black, at 15 C and at 26 C
 * alike. 0xfa keeps four levels in the cold, with the greys darker than at
 * room temperature (dark 0.10, light 0.35 at 11 C; 0.31 and 0.65 at 24 C,
 * black 0 and white 1, by camera on one unit). */
static uint8_t s26_gray_code(uint8_t t)    { (void)t; return 0xfa; }
#if S26_PARTIAL_BUILT
static uint8_t s26_partial_code(uint8_t t)
{
    if (t <= 10) return 0x08;
    if (t <= 20) return 0x0f;
    if (t <= 30) return 0x19;
    return 0x23;
}
#endif

/* Select the OTP waveform for the frame that follows. */
static void s26_latch_waveform(uint8_t code)
{
    static const uint8_t MODE[] = {0x12};
    cmd_data(S26_WF_MODE, MODE, sizeof MODE);
    cmd_data(S26_WF_CODE, &code, 1);
    cmd_data(S26_WF_LATCH, NULL, 0);
    s26_wait_ready();
    vTaskDelay(pdMS_TO_TICKS(10));
}

/* Power on if needed, refresh, and optionally power off again. A partial
 * keeps the high voltage up so the next one starts sooner; sleep drops it. */
static void s26_refresh(bool power_off, const char *what)
{
    static const uint8_t ZERO[] = {0x00};
    int64_t t0 = esp_timer_get_time();
    if (!s26_powered) {
        cmd_data(S26_POWER_ON, NULL, 0);
        s26_wait_ready();
        s26_powered = true;
    }
    cmd_data(S26_REFRESH, ZERO, sizeof ZERO);
    s26_wait_ready();
    if (power_off) {
        cmd_data(S26_POWER_OFF, ZERO, sizeof ZERO);
        s26_wait_ready();
        s26_powered = false;
    }
    ESP_LOGI(TAG, "SSD2677 %s done (%lld ms)", what,
             (long long)((esp_timer_get_time() - t0) / 1000));
}

/* Frame coordinates of controller pixel (cx, cy). */
static inline void s26_frame_xy(int cx, int cy, int *fx, int *fy)
{
    const int mx = EPD_SSD2677_MIRROR_X ? (EPD_PANEL_SCAN_W - 1 - cx) : cx;
    const int my = EPD_SSD2677_MIRROR_Y ? (EPD_PANEL_SCAN_H - 1 - cy) : cy;
#if EPD_SSD1677_TRANSPOSE
    *fx = my; *fy = mx;
#else
    *fx = mx; *fy = my;
#endif
}

/* Frame level (0 = black .. 3 = white) to the waveform's pixel code. */
static inline uint8_t s26_level(uint8_t g)
{
#if EPD_SSD2677_GRAY_MID_SWAP
    static const uint8_t MAP[4] = {0, 2, 1, 3};
    return MAP[g & 3];
#else
    return (uint8_t)(g & 3);
#endif
}

/* Rebuild the 1bpp shadow (controller layout, 1 = white) from a frame that
 * has just been painted in full, through THIS controller's mapping. */
static void s26_shadow_rebuild(const uint8_t *image)
{
    if (!s_shadow) {
        s_shadow = heap_caps_malloc(SHADOW_BYTES, TESSERAE_FB_CAPS);
        if (!s_shadow) { ESP_LOGW(TAG, "no memory for the partial shadow"); return; }
    }
    for (int cy = 0; cy < EPD_PANEL_SCAN_H; cy++) {
        uint8_t *row = s_shadow + (size_t)cy * SHADOW_STRIDE;
        for (int b = 0; b < SHADOW_STRIDE; b++) {
            uint8_t o = 0;
            for (int k = 0; k < 8; k++) {
                int fx, fy;
                s26_frame_xy(b * 8 + k, cy, &fx, &fy);
                o = (uint8_t)((o << 1) | mono_bit_of_gray(frame_px(image, fx, fy)));
            }
            row[b] = o;
        }
    }
#if S26_PARTIAL_BUILT
    if (s_s26_partial && EPD_SSD2677_GREY_PARTIAL) {
        if (!s_shown) s_shown = heap_caps_malloc(EPD_BUF_BYTES, TESSERAE_FB_CAPS);
        if (!s_shown) { ESP_LOGW(TAG, "no memory for the shown frame"); s_shadow_valid = false; return; }
        memcpy(s_shown, image, EPD_BUF_BYTES);
    }
#endif
    s_shadow_valid = true;
}

#if S26_PARTIAL_BUILT && EPD_SSD2677_GREY_PARTIAL
static void s26_vcom_before_paint(void);
#else
static inline void s26_vcom_before_paint(void) {}
#endif

static void ssd2677_display(const uint8_t *image)
{
    uint8_t row[S26_ROW_BYTES];

    s26_vcom_before_paint();
    if (s26_custom) ssd2677_init();
    bus_hold();
    s26_latch_waveform(s26_gray_code(s26_temperature()));

    gpio_set_level(EPD_PIN_CS, 0);
    send_cmd(S26_DATA);
    for (int cy = 0; cy < EPD_PANEL_SCAN_H; cy++) {
        for (int b = 0; b < S26_ROW_BYTES; b++) {
            uint8_t o = 0;
            for (int k = 0; k < 4; k++) {
                int fx, fy;
                s26_frame_xy(b * 4 + k, cy, &fx, &fy);
                o = (uint8_t)((o << 2) | s26_level(frame_px(image, fx, fy)));
            }
            row[b] = o;
        }
        send_data(row, sizeof row);
    }
    gpio_set_level(EPD_PIN_CS, 1);

    s26_refresh(true, "refresh");
    s26_shadow_rebuild(image);
    s_partial_since_full = false;
    bus_release();
}

static void ssd2677_clear(uint8_t color)
{
    const uint8_t g = (uint8_t)(color & 0x3);
    uint8_t row[S26_ROW_BYTES];
    memset(row, (uint8_t)(s26_level(g) * 0x55), sizeof row);

    if (s26_custom) ssd2677_init();
    bus_hold();
    s26_latch_waveform(s26_gray_code(s26_temperature()));
    gpio_set_level(EPD_PIN_CS, 0);
    send_cmd(S26_DATA);
    for (int cy = 0; cy < EPD_PANEL_SCAN_H; cy++) send_data(row, sizeof row);
    gpio_set_level(EPD_PIN_CS, 1);
    s26_refresh(true, "clear");
    if (s_shadow) {
        memset(s_shadow, mono_bit_of_gray(g) ? 0xff : 0x00, SHADOW_BYTES);
        s_shadow_valid = true;
    }
#if S26_PARTIAL_BUILT
    if (s_shown) memset(s_shown, (uint8_t)(g * 0x55), EPD_BUF_BYTES);
#endif
    s_partial_since_full = false;
    bus_release();
}

#if S26_PARTIAL_BUILT
/* Two-tone repaint of a frame rect. Off unless asked for, because on glass
 * it disturbed the greys outside the rect (see EPD_SSD2677_PARTIAL).
 *
 * The controller takes the whole frame as (old, new) bit pairs. Outside the
 * rect both bits come from the shadow, which was meant to leave those pixels
 * alone; the first partial after a 4-gray paint drives them anyway. */
static void ssd2677_partial_two_tone(const uint8_t *image, int x, int y, int w, int h)
{
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > EPD_WIDTH)  w = EPD_WIDTH - x;
    if (y + h > EPD_HEIGHT) h = EPD_HEIGHT - y;
    if (w <= 0 || h <= 0) return;

    if (!s_shadow_valid) {
        ESP_LOGW(TAG, "partial without a shadow; full repaint");
        ssd2677_display(image);
        return;
    }

    int64_t t0 = esp_timer_get_time();
    uint8_t row[S26_ROW_BYTES];

    if (s26_custom) ssd2677_init();
    bus_hold();
    s26_latch_waveform(s26_partial_code(s26_temperature()));

    gpio_set_level(EPD_PIN_CS, 0);
    send_cmd(S26_DATA);
    /* A byte of pixels that stay as they are, as its sixteen bits of
     * (old, new) pairs: each bit twice. Most of a frame is this. */
    static uint16_t same[256];
    if (!same[255])
        for (int v = 0; v < 256; v++) {
            uint16_t pairs = 0;
            for (int i = 7; i >= 0; i--) pairs = (uint16_t)((pairs << 2) | (((v >> i) & 1) * 3));
            same[v] = pairs;
        }

    for (int cy = 0; cy < EPD_PANEL_SCAN_H; cy++) {
        uint8_t *sh = s_shadow + (size_t)cy * SHADOW_STRIDE;
        for (int b = 0; b < SHADOW_STRIDE; b++) {
            const uint8_t oldb = sh[b];
            /* The scan runs along one side of the frame, so a byte's eight
             * pixels lie in a line: with both its ends on one side of the
             * rectangle, none of it is inside. */
            int ax, ay, bx, by;
            s26_frame_xy(b * 8, cy, &ax, &ay);
            s26_frame_xy(b * 8 + 7, cy, &bx, &by);
            if ((ax < x && bx < x) || (ax >= x + w && bx >= x + w) || (ay < y && by < y) ||
                (ay >= y + h && by >= y + h)) {
                row[b * 2]     = (uint8_t)(same[oldb] >> 8);
                row[b * 2 + 1] = (uint8_t)same[oldb];
                continue;
            }
            uint8_t newb = oldb;
            for (int k = 0; k < 8; k++) {
                int fx, fy;
                s26_frame_xy(b * 8 + k, cy, &fx, &fy);
                if (fx < x || fx >= x + w || fy < y || fy >= y + h) continue;
                const uint8_t m = (uint8_t)(0x80 >> k);
                if (mono_bit_of_gray(frame_px(image, fx, fy))) newb |= m;
                else                                           newb &= (uint8_t)~m;
            }
            /* 8 pixels of old + new -> 16 bits, old in the high bit of each
             * pair, first pixel in the top bits. */
            uint16_t v = 0;
            for (int i = 7; i >= 0; i--)
                v = (uint16_t)((v << 2) | (((oldb >> i) & 1) << 1) | ((newb >> i) & 1));
            row[b * 2]     = (uint8_t)(v >> 8);
            row[b * 2 + 1] = (uint8_t)v;
            sh[b] = newb;
        }
        send_data(row, sizeof row);
    }
    gpio_set_level(EPD_PIN_CS, 1);

    s26_refresh(false, "partial");
    bus_release();
    s_partial_since_full = true;
    ESP_LOGI(TAG, "SSD2677 partial (%d,%d %dx%d) in %lld ms", x, y, w, h,
             (long long)((esp_timer_get_time() - t0) / 1000));
}
#if EPD_SSD2677_GREY_PARTIAL
/* ---------- the grey partial ----------
 *
 * The controller's own partial waveform has no code for "leave this pixel
 * alone": its four codes are black-to-black, black-to-white, white-to-black
 * and white-to-white, and each of them drives. That is what wrecked the greys.
 * So this partial does not use it. It puts the controller in its register
 * mode (panel setting bit LUT_EN) and loads a small waveform of our own, in
 * which code 0 drives nothing at all, and it confines the scan to the rect
 * with the partial window (0x83), which also shortens the data to the window.
 *
 * A changed pixel is taken to black or to white first, then a grey is made
 * from white by a short pulse towards black, as on the SSD1677's fast partial:
 *
 *   pass 1   14 frames: to black (12), to white (14). A pixel that is to be
 *            grey and is not black gets 7 frames of white instead, whether it
 *            is the other grey or white already.
 *   pass 2    5 frames: the grey pulses, one for light and one for dark.
 *
 * The white before a pulse is what makes the grey repeatable. White that has
 * sat for a minute answers a pulse more weakly than white of a few seconds
 * ago (light came out at 0.78 for 0.70), and a grey whitened for the full 14
 * frames is left too white for its pulse (dark at 0.50 for 0.33). With 7
 * frames of white first, white that had rested 3 s and 90 s gave the same
 * greys to 0.01. A rect with nothing to take to black or white runs a pass 1
 * of those 7 frames alone (EPD_SSD2677_GREY_WHITEN).
 *
 * Measured with a camera on one unit at 27 C, 85 frames a second, black 0 and
 * white 1 as the controller's own grey refresh leaves them: pass 1 177 ms (82
 * ms in its short form), pass 2 72 ms; the sixteen level changes within 0.07
 * of the controller's own levels; pixels that are not asked to change moved
 * by 0.02 or less after twenty partials, inside the window and outside it.
 *
 * The register mode does not take the VCOM voltage from the controller's
 * one-time memory, and with it unset the blacks lift at every refresh. The
 * controller can measure it (0x80), which takes five seconds and disturbs the
 * picture, so it is done once a device, just before a whole refresh, and kept
 * in NVS. On the unit measured, pixels held best 0.45 V below the measured
 * value (EPD_SSD2677_VCOM_OFFSET, in steps of 0.05 V).
 *
 * Ink slows in the cold, so outside EPD_SSD2677_GREY_T_MIN..MAX a partial is
 * a whole refresh instead. The pulses were set at 27 C and hold from 18 C up
 * on a unit warming from 15 to 26 C. Longer pulses for colder glass are in
 * ssd2677_partial_grey(): the 14 to 18 C ones were seen to help, the ones
 * below 14 C are a prediction, and neither counts until the limit is lowered.
 *
 * The table layout was worked out on the bench by reading the controller's
 * loaded table back (0xA1) and trying each bit. That such a table can be read
 * and replaced at all is known from the E-paper LUT research project
 * (epaper-lut-research) on Spectra 6 panels, whose controllers take the same
 * two commands. */
#include "nvs.h"

#define S26_POWER_SETTING 0x01
#define S26_LUT           0x20
#define S26_AUTO_VCOM     0x80
#define S26_VCOM_VALUE    0x81
#define S26_VCOM_DC       0x82
#define S26_WINDOW        0x83
#define S26_LUT_BYTES     536

#ifndef EPD_SSD2677_GREY_T_MIN
#define EPD_SSD2677_GREY_T_MIN 18
#endif
#ifndef EPD_SSD2677_GREY_T_MAX
#define EPD_SSD2677_GREY_T_MAX 32
#endif
#ifndef EPD_SSD2677_VCOM_OFFSET
#define EPD_SSD2677_VCOM_OFFSET 9
#endif
/* VCOM codes are 0.05 V a step. A measurement outside these is not believed,
 * and with none the value that suited the unit measured is used. */
#define S26_VCOM_MIN      8
#define S26_VCOM_MAX      60
#define S26_VCOM_FALLBACK 0x24
/* The grey pulses, as levels over phases of 1, 2 and 2 frames: K towards
 * black, k a weaker push towards black, '.' not driven. */
#ifndef EPD_SSD2677_GREY_LIGHT
#define EPD_SSD2677_GREY_LIGHT ".K..."
#endif
#ifndef EPD_SSD2677_GREY_DARK
#define EPD_SSD2677_GREY_DARK ".KK.."
#endif
/* Frames of white before a pulse, for a pixel that is not black (1..11). */
#ifndef EPD_SSD2677_GREY_WHITEN
#define EPD_SSD2677_GREY_WHITEN 7
#endif

static RTC_DATA_ATTR uint8_t s26_vcom_rtc;        /* the measured code, 0 = none yet */
static RTC_DATA_ATTR bool    s26_vcom_tried_rtc;  /* one attempt a power-up */
static uint32_t s26_table_sig;  /* which table the registers hold, 0 = none */

static uint8_t s26_vcom_measured(void)
{
    if (s26_vcom_rtc) return s26_vcom_rtc;
    nvs_handle_t h;
    uint8_t v = 0;
    if (nvs_open("epd_s26", NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u8(h, "vcom", &v);
        nvs_close(h);
    }
    if (v >= S26_VCOM_MIN && v <= S26_VCOM_MAX) s26_vcom_rtc = v;
    return s26_vcom_rtc;
}

/* Called at the start of a whole refresh, which paints over the disturbance
 * the measurement leaves. Not with the bus held: the read takes it itself. */
static void s26_vcom_before_paint(void)
{
    if (!s_s26_partial || s26_vcom_tried_rtc || s26_vcom_measured()) return;
    s26_vcom_tried_rtc = true;
    static const uint8_t ZERO[] = {0x00}, GO[] = {0x01};
    int64_t t0 = esp_timer_get_time();
    if (s26_custom) ssd2677_init();
    s26_latch_waveform(s26_gray_code(s26_temperature()));
    cmd_data(S26_POWER_ON, NULL, 0);
    s26_wait_ready();
    cmd_data(S26_AUTO_VCOM, GO, sizeof GO);
    vTaskDelay(pdMS_TO_TICKS(20));
    s26_wait_ready();
    const uint8_t v = (uint8_t)(s26_read_byte(S26_VCOM_VALUE) & 0x7f);
    cmd_data(S26_POWER_OFF, ZERO, sizeof ZERO);
    s26_wait_ready();
    /* The controller now paints with the measured value where it used its
     * own, and its greys come out darker: back to how a reset leaves it. */
    ssd2677_init();
    if (v < S26_VCOM_MIN || v > S26_VCOM_MAX) {
        ESP_LOGW(TAG, "SSD2677 VCOM measurement gave 0x%02x, not believed; using 0x%02x", v, S26_VCOM_FALLBACK);
        return;
    }
    s26_vcom_rtc = v;
    nvs_handle_t h;
    if (nvs_open("epd_s26", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "vcom", v);
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGI(TAG, "SSD2677 VCOM measured: 0x%02x (-%d.%02d V) in %lld ms", v, v / 20, (v % 20) * 5,
             (long long)((esp_timer_get_time() - t0) / 1000));
}

/* A count of frames (or of repeats) as the table writes it: active low, the
 * bits weighted in an order of the controller's own. */
static uint8_t s26_count(int n)
{
    static const uint8_t BIT[8]    = {5, 2, 3, 0, 1, 6, 7, 4};
    static const uint8_t WEIGHT[8] = {128, 64, 32, 16, 8, 4, 2, 1};
    uint8_t x = 0xff;
    for (int i = 0; i < 8; i++)
        if (n >= WEIGHT[i]) { n -= WEIGHT[i]; x &= (uint8_t)~(1 << BIT[i]); }
    return x;
}

/* The register table: 8 header bytes, then six blocks (the timeline, pixel
 * codes 0..3, the border) of 8 rows of 11 bytes. Only the first row is used:
 * up to five phases of t[i] frames, and for each code one level a phase:
 * 'W' towards white, 'K' towards black, 'k' a weaker push towards black,
 * '.' not driven. Every block carries the same times. */
static void s26_build_table(uint8_t out[S26_LUT_BYTES], const uint8_t t[5], const char *const codes[4])
{
    static const uint8_t HEADER[7] = {0xff, 0xa5, 0xfa, 0xf0, 0xa5, 0xff, 0xbf};
    static const uint8_t WBIT[3] = {5, 3, 1}, KBIT[3] = {2, 0, 6};
    memset(out, 0xff, S26_LUT_BYTES);
    memcpy(out, HEADER, sizeof HEADER);
    out[7] = s26_count(1);
    for (int blk = 0; blk < 6; blk++) {
        uint8_t *r = out + 8 + blk * 88;
        const char *lv = (blk >= 1 && blk <= 4) ? codes[blk - 1] : ".....";
        for (int i = 0; i < 5; i++) {
            const int half = i < 3 ? 0 : 1, ph = i < 3 ? i : i - 3;
            r[(half ? 6 : 2) + ph] = s26_count(t[i]);
            if (lv[i] == 'W' || lv[i] == 'k') r[half] &= (uint8_t)~(1 << WBIT[ph]);
            if (lv[i] == 'K' || lv[i] == 'k') r[half] &= (uint8_t)~(1 << KBIT[ph]);
        }
        r[5] = s26_count(1);
        r[9] = s26_count((t[3] || t[4]) ? 1 : 0);
        if (blk < 5) r[7 * 11 + 10] = s26_count(1);   /* the next block's first row runs once */
    }
    for (int row = 1; row < 8; row++) out[8 + 11 * row] = 0x7f;   /* unused timeline rows, as the stock tables have them */
    out[S26_LUT_BYTES - 1] = 0xb7;
}

static void s26_load_table(const uint8_t t[5], const char *const codes[4])
{
    static uint8_t tab[S26_LUT_BYTES];
    uint32_t sig = 2166136261u;
    for (int i = 0; i < 5; i++) sig = (sig ^ t[i]) * 16777619u;
    for (int c = 0; c < 4; c++)
        for (int i = 0; i < 5; i++) sig = (sig ^ (uint8_t)codes[c][i]) * 16777619u;
    if (sig == s26_table_sig) return;
    s26_build_table(tab, t, codes);
    cmd_data(S26_LUT, tab, sizeof tab);
    s26_table_sig = sig;
}

/* From a fresh init into the register mode. The panel setting puts the
 * resolution back to the controller's own, so that is sent again after it;
 * and without the power setting a refresh never ends. */
static void s26_enter_custom(void)
{
    static const uint8_t PSR[] = {0x2f, 0x8e};
    static const uint8_t RES[] = {0x03, 0x20, 0x02, 0xa8};
    static const uint8_t PLL[] = {0x05};   /* 85 frames a second */
    static const uint8_t PWR[] = {0x07, 0xf0, 0x2d, 0x50, 0x78, 0x2d};   /* the rails of the stock partial */
    const uint8_t m = s26_vcom_measured();
    int code = m ? m + EPD_SSD2677_VCOM_OFFSET : S26_VCOM_FALLBACK;
    if (code > 0x7f) code = 0x7f;
    if (code < 0) code = 0;
    const uint8_t vdc = (uint8_t)(0x80 | code);

    ssd2677_init();
    s26_latch_waveform(0x19);
    cmd_data(S26_PANEL_SETTING, PSR, sizeof PSR);
    s26_wait_ready();
    cmd_data(S26_RESOLUTION, RES, sizeof RES);
    cmd_data(S26_PLL, PLL, sizeof PLL);
    cmd_data(S26_POWER_SETTING, PWR, sizeof PWR);
    cmd_data(S26_VCOM_DC, &vdc, 1);
    s26_custom = true;
    s26_table_sig = 0;
}

/* What a pixel needs: to black, to white, or a grey by way of white: from
 * black (W_), from the other grey (G_) or from white itself (S_). */
enum { S26_NONE, S26_K, S26_W, S26_W_L, S26_W_D, S26_G_L, S26_G_D, S26_S_L, S26_S_D, S26_KINDS };

static inline int s26_kind(uint8_t was, uint8_t now)
{
    if (was == now) return S26_NONE;
    if (now == 0) return S26_K;
    if (now == 3) return S26_W;
    if (now == 2) return was == 0 ? S26_W_L : was == 3 ? S26_S_L : S26_G_L;
    return was == 0 ? S26_W_D : was == 3 ? S26_S_D : S26_G_D;
}

/* Controller pixel of frame pixel (fx, fy): s26_frame_xy() the other way. */
static inline void s26_ctrl_xy(int fx, int fy, int *cx, int *cy)
{
#if EPD_SSD1677_TRANSPOSE
    const int mx = fy, my = fx;
#else
    const int mx = fx, my = fy;
#endif
    *cx = EPD_SSD2677_MIRROR_X ? (EPD_PANEL_SCAN_W - 1 - mx) : mx;
    *cy = EPD_SSD2677_MIRROR_Y ? (EPD_PANEL_SCAN_H - 1 - my) : my;
}

/* The window's pixels as codes, four a byte, from what each pixel needs
 * (`kind`, a byte a pixel in the controller's order). In window mode the
 * stream holds the window and nothing else. */
static void s26_stream_codes(const uint8_t *kind, int cw, int ch, const uint8_t code_of[S26_KINDS])
{
    uint8_t row[S26_ROW_BYTES];
    const int nb = cw / 4;
    gpio_set_level(EPD_PIN_CS, 0);
    send_cmd(S26_DATA);
    for (int r = 0; r < ch; r++) {
        const uint8_t *k = kind + (size_t)r * cw;
        for (int b = 0; b < nb; b++, k += 4)
            row[b] = (uint8_t)((code_of[k[0]] << 6) | (code_of[k[1]] << 4) | (code_of[k[2]] << 2) | code_of[k[3]]);
        send_data(row, (size_t)nb);
    }
    gpio_set_level(EPD_PIN_CS, 1);
}

static int s26_run(void)
{
    static const uint8_t ZERO[] = {0x00};
    int64_t t0 = esp_timer_get_time();
    cmd_data(S26_REFRESH, ZERO, sizeof ZERO);
    s26_wait_ready();
    return (int)((esp_timer_get_time() - t0) / 1000);
}

static void ssd2677_partial_grey(const uint8_t *image, int x, int y, int w, int h)
{
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > EPD_WIDTH)  w = EPD_WIDTH - x;
    if (y + h > EPD_HEIGHT) h = EPD_HEIGHT - y;
    if (w <= 0 || h <= 0) return;

    if (!s_shadow_valid || !s_shown) {
        ESP_LOGW(TAG, "partial without a shadow; full repaint");
        ssd2677_display(image);
        return;
    }
    const int temp = s26_temperature();
    if (temp < EPD_SSD2677_GREY_T_MIN || temp > EPD_SSD2677_GREY_T_MAX) {
        ESP_LOGW(TAG, "SSD2677: %d C is outside what the grey partial was measured for; full repaint", temp);
        ssd2677_display(image);
        return;
    }

    int64_t t0 = esp_timer_get_time();
    /* Frame rect -> controller window, its columns on whole bytes of the 1bpp
     * bookkeeping (and so of the 2bpp stream). Ends exclusive. */
    int cx0, cx1, cy0, cy1;
    {
        int ax, ay, bx, by;
        s26_ctrl_xy(x, y, &ax, &ay);
        s26_ctrl_xy(x + w - 1, y + h - 1, &bx, &by);
        if (ax > bx) { const int t = ax; ax = bx; bx = t; }
        if (ay > by) { const int t = ay; ay = by; by = t; }
        cx0 = ax & ~7;
        cx1 = (bx + 8) & ~7;
        cy0 = ay;
        cy1 = by + 1;
    }
    const int cw = cx1 - cx0, ch = cy1 - cy0;
    uint8_t *kind = heap_caps_calloc(1, (size_t)cw * ch, TESSERAE_FB_CAPS);
    if (!kind) {
        ESP_LOGW(TAG, "no memory for the grey partial; full repaint");
        ssd2677_display(image);
        return;
    }
    /* What each changed pixel needs. Walked in the frame's order, where four
     * pixels that stay as they are cost one compare. */
    unsigned kinds = 0;
    for (int fy = y; fy < y + h; fy++) {
        const uint8_t *a = s_shown + (size_t)fy * (EPD_WIDTH / 4), *b = image + (size_t)fy * (EPD_WIDTH / 4);
        for (int fx = x; fx < x + w;) {
            if (!(fx & 3) && fx + 4 <= x + w && a[fx >> 2] == b[fx >> 2]) { fx += 4; continue; }
            const int shift = (3 - (fx & 3)) * 2;
            const uint8_t was = (uint8_t)((a[fx >> 2] >> shift) & 3), now = (uint8_t)((b[fx >> 2] >> shift) & 3);
            if (was != now) {
                int cx, cy;
                s26_ctrl_xy(fx, fy, &cx, &cy);
                const int k = s26_kind(was, now);
                kind[(size_t)(cy - cy0) * cw + (cx - cx0)] = (uint8_t)k;
                kinds |= 1u << k;
            }
            fx++;
        }
    }
    if (!kinds) { free(kind); return; }   /* the glass already shows it */
#define HAS(k) ((kinds >> (k)) & 1u)
    const bool ends = HAS(S26_K) || HAS(S26_W) || HAS(S26_W_L) || HAS(S26_W_D) || HAS(S26_G_L) || HAS(S26_G_D);
    const bool greys = HAS(S26_W_L) || HAS(S26_W_D) || HAS(S26_G_L) || HAS(S26_G_D) || HAS(S26_S_L) || HAS(S26_S_D);
#undef HAS
    int64_t t1 = esp_timer_get_time();

    bus_hold();
    if (!s26_custom) s26_enter_custom();
    if (!s26_powered) {
        cmd_data(S26_POWER_ON, NULL, 0);
        s26_wait_ready();
        s26_powered = true;
    }
    {
        const int he = cx1 - 1, ve = cy1 - 1;
        const uint8_t win[] = {(uint8_t)(cx0 >> 8), (uint8_t)cx0, (uint8_t)(he >> 8), (uint8_t)he,
                               (uint8_t)(cy0 >> 8), (uint8_t)cy0, (uint8_t)(ve >> 8), (uint8_t)ve, 0x01};
        cmd_data(S26_WINDOW, win, sizeof win);
    }
    int64_t t2 = esp_timer_get_time();

    /* Pulse lengths in frames. The ink is slower in the cold, the black
     * pulses most of all: measured on one unit warming from 11 to 23 C, by
     * the board's sensor. The bands below 18 C are a prediction from raw
     * pulses and only count once EPD_SSD2677_GREY_T_MIN lets them in. */
    int n_light = 2, n_dark = 4, n_black = 12, n_white = 14, n_whiten = EPD_SSD2677_GREY_WHITEN;
    if (temp < 14)      { n_light = 3; n_dark = 6; n_black = 14; n_white = 16; n_whiten = EPD_SSD2677_GREY_WHITEN + 1; }
    else if (temp < 18) { n_dark = 5; }
    n_light = BENCH_KNOB(0, n_light); n_dark = BENCH_KNOB(1, n_dark); n_black = BENCH_KNOB(2, n_black);
    n_white = BENCH_KNOB(3, n_white); n_whiten = BENCH_KNOB(4, n_whiten);
    if (n_dark < n_light) n_dark = n_light;
    if (n_black < n_whiten) n_black = n_whiten;
    if (n_white < n_black) n_white = n_black;

    int ms1 = 0, ms2 = 0;
    if (ends) {
        /* Whiten a grey, the rest of black, the rest of white. */
        const uint8_t T[5] = {(uint8_t)n_whiten, (uint8_t)(n_black - n_whiten), (uint8_t)(n_white - n_black), 0, 0};
        static const char *const C[4] = {".....", "KK...", "WWW..", "W...."};
        static const uint8_t CODE[S26_KINDS] = {[S26_K] = 1, [S26_W] = 2, [S26_W_L] = 2, [S26_W_D] = 2,
                                                [S26_G_L] = 3, [S26_G_D] = 3};
        s26_load_table(T, C);
        s26_stream_codes(kind, cw, ch, CODE);
        ms1 = s26_run();
    }
    if (greys) {
        /* One idle frame, then towards black in two parts: the light grey
         * takes the first, the dark grey both. */
        const uint8_t T[5] = {1, (uint8_t)n_light, (uint8_t)(n_dark - n_light), 0, 0};
        static const char *const C[4] = {".....", EPD_SSD2677_GREY_LIGHT, EPD_SSD2677_GREY_DARK, "....."};
        static const uint8_t CODE[S26_KINDS] = {[S26_W_L] = 1, [S26_G_L] = 1, [S26_S_L] = 1,
                                                [S26_W_D] = 2, [S26_G_D] = 2, [S26_S_D] = 2};
        s26_load_table(T, C);
        s26_stream_codes(kind, cw, ch, CODE);
        ms2 = s26_run();
    }
    bus_release();

    /* What the glass shows now: the shadow, then the frame. */
    for (int r = 0; r < ch; r++) {
        const uint8_t *k = kind + (size_t)r * cw;
        uint8_t *sh = s_shadow + (size_t)(cy0 + r) * SHADOW_STRIDE + cx0 / 8;
        for (int i = 0; i < cw; i++) {
            if (!k[i]) continue;
            const uint8_t m = (uint8_t)(0x80 >> (i & 7));
            const bool light = k[i] == S26_W || k[i] == S26_W_L || k[i] == S26_G_L || k[i] == S26_S_L;
            if (SSD1677_PARTIAL_INVERT ? !light : light) sh[i >> 3] |= m;
            else                                         sh[i >> 3] &= (uint8_t)~m;
        }
    }
    free(kind);
    for (int fy = y; fy < y + h; fy++) {
        uint8_t *a = s_shown + (size_t)fy * (EPD_WIDTH / 4);
        const uint8_t *b = image + (size_t)fy * (EPD_WIDTH / 4);
        for (int fx = x; fx < x + w;) {
            if (!(fx & 3) && fx + 4 <= x + w) { a[fx >> 2] = b[fx >> 2]; fx += 4; continue; }
            const int shift = (3 - (fx & 3)) * 2;
            a[fx >> 2] = (uint8_t)((a[fx >> 2] & ~(3 << shift)) | (b[fx >> 2] & (3 << shift)));
            fx++;
        }
    }
    s_partial_since_full = true;
    const int64_t t3 = esp_timer_get_time();
    const int all = (int)((t3 - t0) / 1000), sort = (int)((t1 - t0) / 1000), setup = (int)((t2 - t1) / 1000);
    ESP_LOGI(TAG, "SSD2677 grey partial (%d,%d %dx%d): sorting %d ms, set-up %d ms, to the ends %d ms, greys %d ms, "
                  "sending and the rest %d ms; %d ms in all",
             x, y, w, h, sort, setup, ms1, ms2, all - sort - setup - ms1 - ms2, all);
}
#endif /* EPD_SSD2677_GREY_PARTIAL */
#endif /* S26_PARTIAL_BUILT */

/* Controller half of sleep; the caller drops the panel rail afterwards. */
static void ssd2677_sleep_cmds(void)
{
    static const uint8_t ZERO[]  = {0x00};
    static const uint8_t CHECK[] = {0xa5};
    if (s26_powered) {
        cmd_data(S26_POWER_OFF, ZERO, sizeof ZERO);
        s26_wait_ready();
        s26_powered = false;
    }
    cmd_data(S26_DEEP_SLEEP, CHECK, sizeof CHECK);
}
#endif /* EPD_HAVE_SSD2677 */

/* ---------- exported vtable ---------- */

const epd_driver_t ssd1677_gray_driver = {
    .info = {
#ifdef EPD_MONO
        .name      = "SSD1677 (mono 1bpp)",
        .bpp       = 1,
        .grayscale = false,
#else
        .name      = "SSD1677 3.97\" (800x480, 4-gray 2bpp)",
        .bpp       = 2,
        .grayscale = true,
#endif
        .width     = EPD_WIDTH,
        .height    = EPD_HEIGHT,
        .buf_bytes = EPD_BUF_BYTES,
    },
    .port_init          = ssd1677_port_init,
    .init               = ssd1677_init,
    .clear              = ssd1677_clear,
    .display            = ssd1677_display,
#if defined(EPD_MONO) && defined(EPD_DUAL_DEPTH)
    .display_gray       = ssd1677_display_gray,
#if !EPD_SSD1677_TRANSPOSE
    .gray_stream_begin  = ssd1677_gray_stream_begin,
    .gray_stream_row    = ssd1677_gray_stream_row,
    .gray_stream_end    = ssd1677_gray_stream_end,
#endif
#endif
    .show_color_bars    = ssd1677_show_color_bars,
    .show_palette_sweep = ssd1677_show_palette_sweep,
    .sleep              = ssd1677_sleep,
#ifndef EPD_MONO
    .display_partial      = ssd1677_display_partial,
    .display_partial_mode = ssd1677_display_partial_mode,
    .partial_rect_safe    = ssd1677_partial_rect_safe,
#endif
};

#endif /* PANEL_DRIVER_SSD1677_GRAY */
