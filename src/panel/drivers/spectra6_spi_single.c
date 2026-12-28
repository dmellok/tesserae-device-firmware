/*
 * Seeed reTerminal E1002 -- single-controller Spectra-6 (800x480), Family B.
 *
 * Ported from a confirmed-working ESP-IDF Spectra-6 update transport for the
 * BOARD_SEEED_RETERMINAL_E1002 spectra6_* path -- a direct ESP-IDF SPI update
 * confirmed working on real E1002 hardware. The reference is already ESP-IDF
 * SPI/GPIO; only the Arduino glue
 * (the delay, logging, and framebuffer accessor) is translated here. The
 * init/refresh register values and the transport quirks (command via the
 * SPI command phase;
 * 128-byte, CS-framed data chunks) are reproduced exactly.
 *
 * Split across the epd_driver_t vtable: port_init = spectra6_init_spi; init =
 * reset + the init command block; display = DTM + framebuffer + PON/DRF/POF;
 * sleep = deep sleep. main.c calls them consecutively, so the emitted sequence
 * matches the reference's monolithic spectra6_update().
 *
 * Shared with the Waveshare PhotoPainter 7.3" (same ED2208-GCA init, byte for
 * byte). Two board macros tailor it there:
 *   - EPD_ROTATE_180: reverse the byte stream + swap nibbles on the full-frame
 *     send (the PhotoPainter mounts the panel 180 degrees in its case).
 *   - BOARD_HAS_PMIC: panel power is an AXP2101 LDO rail, so port_init/init
 *     bring the rails up via pmic_*() instead of relying on a GPIO gate.
 *   - EPD_PIN_PWR: boards with a GPIO panel-power gate (EE04) define it; the
 *     driver raises it before init and cuts it on sleep, like the dual driver.
 *
 * Also drives the 7-colour ACeP 7.3" (Waveshare e-Paper (F)) behind
 * EPD_INIT_ACEP_7IN3F: the same controller family and transport with its own
 * init block, see run_init_sequence_acep().
 */
#include "app_config.h"          /* board.h -> PANEL_DRIVER_* selection */

#if defined(PANEL_DRIVER_SPECTRA6_SPI_SINGLE)

#include "drivers/spectra6_spi_single.h"
#include "../busy_sleep.h"
#include "diag_run.h"           /* BUSY timeouts latch a report for the next status */

#include <string.h>

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#ifdef BOARD_HAS_PMIC
#include "pmic.h"                 /* AXP2101 panel rails (PhotoPainter) */
#endif

static const char *TAG = "epd_s6single";

static spi_device_handle_t s_spi;
static bool s_port_inited = false;
#ifdef EPD_S6_WAVEFORM
#include "esp_timer.h"
/* The panel has no data-out pin: it answers a read on the data line itself.
 * A 3-wire half-duplex device on the same bus reads it there (the SSD1677
 * driver does the same for its identity read). Slow clock: the line turns
 * around through whatever sits between the MCU and the FPC. */
static spi_device_handle_t s_spi_rd;
#endif

/* Block while BUSY is low (panel busy); UC81xx idle == BUSY high. ~60 s cap. */
static bool wait_busy(const char *label)
{
    vTaskDelay(pdMS_TO_TICKS(10));
    uint32_t waited_ms = 0;   /* real time: naps can outlast the nominal poll */
    while (gpio_get_level(EPD_PIN_BUSY) == 0) {
        waited_ms += epd_busy_sleep(EPD_PIN_BUSY, 1, 10);   /* light-sleep until BUSY high */
        if (waited_ms > 60000) {
            ESP_LOGE(TAG, "%s BUSY timeout", label);
            diag_note_paint(DIAG_PAINT_READY_TIMEOUT);
            return false;
        }
    }
    return true;
}

static bool spi_tx(const uint8_t *data, size_t len)
{
    spi_transaction_t t = {0};
    t.length = len * 8;
    t.tx_buffer = data;
    return spi_device_polling_transmit(s_spi, &t) == ESP_OK;
}

/* One command, framed by CS, with the opcode on the SPI command phase (DC low)
 * and optional data bytes after (DC high). Matches spectra6_command_data(). */
static bool cmd_data(uint8_t command, const uint8_t *data, size_t len)
{
    if (!s_spi) return false;

    spi_device_acquire_bus(s_spi, portMAX_DELAY);
    gpio_set_level(EPD_PIN_DC, 0);
    gpio_set_level(EPD_PIN_CS, 0);

    spi_transaction_ext_t ct = {0};
    ct.command_bits = 8;
    ct.base.flags = SPI_TRANS_VARIABLE_CMD;
    ct.base.cmd = command;
    esp_err_t err = spi_device_polling_transmit(s_spi, &ct.base);

    if (err == ESP_OK && data && len) {
        gpio_set_level(EPD_PIN_DC, 1);
        err = spi_tx(data, len) ? ESP_OK : ESP_FAIL;
    }

    gpio_set_level(EPD_PIN_CS, 1);
    spi_device_release_bus(s_spi);
    return err == ESP_OK;
}

static bool cmd(uint8_t command) { return cmd_data(command, NULL, 0); }

/* Stream frame data in 128-byte, CS-framed chunks (DC high). Reproduces
 * spectra6_send_buffer() exactly, including the per-chunk CS toggle. */
static bool send_buffer(const uint8_t *data, size_t len)
{
    if (!s_spi) return false;
    const uint8_t *cur = data;
    size_t remaining = len;
    while (remaining) {
        const size_t chunk = remaining > 128 ? 128 : remaining;
        spi_device_acquire_bus(s_spi, portMAX_DELAY);
        gpio_set_level(EPD_PIN_DC, 1);
        gpio_set_level(EPD_PIN_CS, 0);
        const bool ok = spi_tx(cur, chunk);
        gpio_set_level(EPD_PIN_CS, 1);
        spi_device_release_bus(s_spi);
        if (!ok) return false;
        cur += chunk;
        remaining -= chunk;
    }
    return true;
}

#ifdef EPD_ROTATE_180
/* Stream a full frame rotated 180 degrees: panel byte i is pulled from source
 * byte (len-1-i) (reverses row + column-pair order in one shot on this flat
 * scanline-major buffer) and each byte's nibbles are swapped (flips the two
 * pixels packed in it). Copies each chunk through a stack-local buffer, which
 * also keeps the SPI DMA off a PSRAM source. Matches the PhotoPainter port. */
static bool send_buffer_rot180(const uint8_t *data, size_t len)
{
    if (!s_spi) return false;
    uint8_t local[128];
    const uint8_t *src_end = data + len;
    size_t remaining = len;
    while (remaining) {
        const size_t chunk = remaining > 128 ? 128 : remaining;
        const uint8_t *src = src_end - chunk;
        for (size_t i = 0; i < chunk; i++) {
            uint8_t b = src[chunk - 1 - i];
            local[i] = (uint8_t)((b << 4) | (b >> 4));
        }
        spi_device_acquire_bus(s_spi, portMAX_DELAY);
        gpio_set_level(EPD_PIN_DC, 1);
        gpio_set_level(EPD_PIN_CS, 0);
        const bool ok = spi_tx(local, chunk);
        gpio_set_level(EPD_PIN_CS, 1);
        spi_device_release_bus(s_spi);
        if (!ok) return false;
        src_end   -= chunk;
        remaining -= chunk;
    }
    return true;
}
#endif /* EPD_ROTATE_180 */

static void reset_panel(void)
{
    gpio_set_level(EPD_PIN_RST, 1); vTaskDelay(pdMS_TO_TICKS(50));
    gpio_set_level(EPD_PIN_RST, 0); vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(EPD_PIN_RST, 1); vTaskDelay(pdMS_TO_TICKS(50));
}

/* ---------- driver entry points ---------- */

static esp_err_t s6s_port_init(void)
{
    if (s_port_inited) return ESP_OK;

#ifdef BOARD_HAS_PMIC
    /* Panel power is an AXP2101 rail on this board -- bring it up (and the I2C
     * bus) before we touch RST/CS. Idempotent; battery.c may have run it
     * already. Non-fatal if the PMIC is MIA (logged inside). */
    pmic_init();
    pmic_rails_set(true);
#endif

    gpio_config_t out = {0};
    out.pin_bit_mask = (1ULL << EPD_PIN_RST) | (1ULL << EPD_PIN_DC) | (1ULL << EPD_PIN_CS);
#ifdef EPD_PIN_PWR
    out.pin_bit_mask |= (1ULL << EPD_PIN_PWR);
#endif
    out.mode = GPIO_MODE_OUTPUT;
    out.pull_up_en = GPIO_PULLUP_ENABLE;
    ESP_ERROR_CHECK(gpio_config(&out));

    gpio_config_t in = {0};
    in.pin_bit_mask = (1ULL << EPD_PIN_BUSY);
    in.mode = GPIO_MODE_INPUT;
    in.pull_up_en = GPIO_PULLUP_ENABLE;
    ESP_ERROR_CHECK(gpio_config(&in));

    gpio_set_level(EPD_PIN_CS, 1);
    gpio_set_level(EPD_PIN_DC, 0);
#ifdef EPD_PIN_PWR
    gpio_set_level(EPD_PIN_PWR, 0);
#endif

    spi_bus_config_t bus = {0};
    bus.mosi_io_num = EPD_PIN_MOSI;
    bus.miso_io_num = -1;
    bus.sclk_io_num = EPD_PIN_SCLK;
    bus.quadwp_io_num = -1;
    bus.quadhd_io_num = -1;
    bus.max_transfer_sz = 4096;

    esp_err_t err = spi_bus_initialize(EPD_SPI_HOST, &bus, SPI_DMA_CH_AUTO);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "spi_bus_initialize failed: %s", esp_err_to_name(err));
        return err;
    }

    spi_device_interface_config_t dev = {0};
    dev.clock_speed_hz = EPD_SPI_HZ;
    dev.mode = 0;
    dev.spics_io_num = -1;            /* we drive CS by hand */
    dev.queue_size = 1;
    dev.flags = SPI_DEVICE_HALFDUPLEX | SPI_DEVICE_NO_DUMMY;

    err = spi_bus_add_device(EPD_SPI_HOST, &dev, &s_spi);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "spi_bus_add_device failed: %s", esp_err_to_name(err));
        s_spi = NULL;
        return err;
    }

#ifdef EPD_S6_WAVEFORM
    spi_device_interface_config_t rd = {0};
    rd.clock_speed_hz = 1 * 1000 * 1000;
    rd.mode = 0;
    rd.spics_io_num = -1;
    rd.queue_size = 1;
    rd.flags = SPI_DEVICE_3WIRE | SPI_DEVICE_HALFDUPLEX;
    if (spi_bus_add_device(EPD_SPI_HOST, &rd, &s_spi_rd) != ESP_OK) {
        ESP_LOGW(TAG, "no read handle on the panel bus; custom waveforms unavailable");
        s_spi_rd = NULL;
    }
#endif

    s_port_inited = true;
    ESP_LOGI(TAG, "SPI initialized");
    return ESP_OK;
}

/* Canned init parameter blobs (from the reference init; do NOT edit). */
static const uint8_t CMD_H[] = {0x49, 0x55, 0x20, 0x08, 0x09, 0x18};
static const uint8_t PWR[]   = {0x3f};
static const uint8_t PSR[]   = {0x5f, 0x69};
static const uint8_t PFS[]   = {0x00, 0x54, 0x00, 0x44};
static const uint8_t BTST1[] = {0x40, 0x1f, 0x1f, 0x2c};
static const uint8_t BTST2[] = {0x6f, 0x1f, 0x17, 0x49};
static const uint8_t BTST3[] = {0x6f, 0x1f, 0x1f, 0x22};
static const uint8_t PLL[]   = {0x03};
static const uint8_t CDI[]   = {0x3f};
static const uint8_t TCON[]  = {0x02, 0x00};
static const uint8_t TRES[]  = {0x03, 0x20, 0x01, 0xe0};   /* 0x0320=800 x 0x01e0=480 */
static const uint8_t TVDCS[] = {0x01};
static const uint8_t PWS[]   = {0x2f};

static bool run_init_sequence(void) __attribute__((unused));
static bool run_init_sequence(void)
{
#ifdef EPD_PIN_PWR
    gpio_set_level(EPD_PIN_PWR, 1);   /* EN: enable panel power */
    vTaskDelay(pdMS_TO_TICKS(10));
#endif
    reset_panel();
    if (!wait_busy("reset")) return false;

    if (!cmd_data(0xaa, CMD_H, sizeof CMD_H)) return false;
    if (!cmd_data(0x01, PWR,   sizeof PWR))   return false;
    if (!cmd_data(0x00, PSR,   sizeof PSR))   return false;
    if (!cmd_data(0x03, PFS,   sizeof PFS))   return false;
    if (!cmd_data(0x05, BTST1, sizeof BTST1)) return false;
    if (!cmd_data(0x06, BTST2, sizeof BTST2)) return false;
    if (!cmd_data(0x08, BTST3, sizeof BTST3)) return false;
    if (!cmd_data(0x30, PLL,   sizeof PLL))   return false;
    if (!cmd_data(0x50, CDI,   sizeof CDI))   return false;
    if (!cmd_data(0x60, TCON,  sizeof TCON))  return false;
    if (!cmd_data(0x61, TRES,  sizeof TRES))  return false;
    if (!cmd_data(0x84, TVDCS, sizeof TVDCS)) return false;
    if (!cmd_data(0xe3, PWS,   sizeof PWS))   return false;
    return wait_busy("init");
}

#ifdef EPD_S6_INIT_GDEP073E01_V2
/* Good Display's 2024 GDEP073E01 reference init, as shipped for the
 * paperlesspaper OpenPaper 7 (their GxEPD2 fork, GxEPD2_730c_GDEP073E01::
 * _InitDisplay): a 6-byte PWR, IPC/TSE/VDCS/CCSET/TSSET in place of the PFS +
 * BTST1-3 block above, PLL 0x02. Same glass family as the E1002, different
 * vendor reference; a board opts in with EPD_S6_INIT_GDEP073E01_V2. Bytes
 * copied verbatim; do NOT edit. */
static const uint8_t V2_PWR[]   = {0x3f, 0x00, 0x32, 0x2a, 0x0e, 0x2a};
static const uint8_t V2_PSR[]   = {0x5f};
static const uint8_t V2_IPC[]   = {0x00, 0x04};
static const uint8_t V2_PLL[]   = {0x02};
static const uint8_t V2_TSE[]   = {0x00};
static const uint8_t V2_VDCS[]  = {0x1e};
static const uint8_t V2_AGID[]  = {0x00};
static const uint8_t V2_CCSET[] = {0x00};
static const uint8_t V2_TSSET[] = {0x00};

static bool run_init_sequence_v2(void)
{
#ifdef EPD_PIN_PWR
    gpio_set_level(EPD_PIN_PWR, 1);
    vTaskDelay(pdMS_TO_TICKS(10));
#endif
    reset_panel();
    if (!wait_busy("reset")) return false;

    if (!cmd_data(0xaa, CMD_H,    sizeof CMD_H))    return false;
    if (!cmd_data(0x01, V2_PWR,   sizeof V2_PWR))   return false;
    if (!cmd_data(0x00, V2_PSR,   sizeof V2_PSR))   return false;
    if (!cmd_data(0x13, V2_IPC,   sizeof V2_IPC))   return false;
    if (!cmd_data(0x30, V2_PLL,   sizeof V2_PLL))   return false;
    if (!cmd_data(0x41, V2_TSE,   sizeof V2_TSE))   return false;
    if (!cmd_data(0x50, CDI,      sizeof CDI))      return false;
    if (!cmd_data(0x60, TCON,     sizeof TCON))     return false;
    if (!cmd_data(0x61, TRES,     sizeof TRES))     return false;
    if (!cmd_data(0x82, V2_VDCS,  sizeof V2_VDCS))  return false;
    if (!cmd_data(0x84, TVDCS,    sizeof TVDCS))    return false;
    if (!cmd_data(0x86, V2_AGID,  sizeof V2_AGID))  return false;
    if (!cmd_data(0xe3, PWS,      sizeof PWS))      return false;
    if (!cmd_data(0xe0, V2_CCSET, sizeof V2_CCSET)) return false;
    if (!cmd_data(0xe6, V2_TSSET, sizeof V2_TSSET)) return false;
    return wait_busy("init");
}
#endif /* EPD_S6_INIT_GDEP073E01_V2 */

#ifdef EPD_INIT_ACEP_7IN3F
/* Waveshare 7.3" e-Paper (F), the 7-colour ACeP glass (AC073TC1A), from
 * Waveshare's EPD_7in3f reference driver (EPD_7IN3F_Init). Same UC81xx command
 * set and transport as the Spectra panels this driver was written for, so only
 * the init block differs: the PFS + BTST1-3 block AND the IPC/TSE/VDCS/CCSET
 * extras, PLL 0x3c, TVDCS 0x00. The refresh tail (PON, DRF 0x00, POF) and deep
 * sleep (0x07 0xa5) are the reference's as well. The frame is 4bpp ACeP
 * indices in the panel's own order (0 black, 1 white, 2 green, 3 blue, 4 red,
 * 5 yellow, 6 orange), which is what the server's inky_7colour gamut sends, so
 * it goes to DTM unchanged. A board opts in with EPD_INIT_ACEP_7IN3F. Bytes
 * copied from the reference; NOT confirmed on glass yet. */
static const uint8_t F_PWR[]   = {0x3f, 0x00, 0x32, 0x2a, 0x0e, 0x2a};
static const uint8_t F_PSR[]   = {0x5f, 0x69};
static const uint8_t F_PFS[]   = {0x00, 0x54, 0x00, 0x44};
static const uint8_t F_BTST1[] = {0x40, 0x1f, 0x1f, 0x2c};
static const uint8_t F_BTST2[] = {0x6f, 0x1f, 0x1f, 0x22};
static const uint8_t F_BTST3[] = {0x6f, 0x1f, 0x1f, 0x22};
static const uint8_t F_IPC[]   = {0x00, 0x04};
static const uint8_t F_PLL[]   = {0x3c};
static const uint8_t F_TSE[]   = {0x00};
static const uint8_t F_VDCS[]  = {0x1e};
static const uint8_t F_TVDCS[] = {0x00};
static const uint8_t F_AGID[]  = {0x00};
static const uint8_t F_CCSET[] = {0x00};
static const uint8_t F_TSSET[] = {0x00};

static bool run_init_sequence_acep(void)
{
#ifdef EPD_PIN_PWR
    gpio_set_level(EPD_PIN_PWR, 1);
    vTaskDelay(pdMS_TO_TICKS(10));
#endif
    reset_panel();
    if (!wait_busy("reset")) return false;
    vTaskDelay(pdMS_TO_TICKS(30));

    if (!cmd_data(0xaa, CMD_H,    sizeof CMD_H))    return false;
    if (!cmd_data(0x01, F_PWR,    sizeof F_PWR))    return false;
    if (!cmd_data(0x00, F_PSR,    sizeof F_PSR))    return false;
    if (!cmd_data(0x03, F_PFS,    sizeof F_PFS))    return false;
    if (!cmd_data(0x05, F_BTST1,  sizeof F_BTST1))  return false;
    if (!cmd_data(0x06, F_BTST2,  sizeof F_BTST2))  return false;
    if (!cmd_data(0x08, F_BTST3,  sizeof F_BTST3))  return false;
    if (!cmd_data(0x13, F_IPC,    sizeof F_IPC))    return false;
    if (!cmd_data(0x30, F_PLL,    sizeof F_PLL))    return false;
    if (!cmd_data(0x41, F_TSE,    sizeof F_TSE))    return false;
    if (!cmd_data(0x50, CDI,      sizeof CDI))      return false;
    if (!cmd_data(0x60, TCON,     sizeof TCON))     return false;
    if (!cmd_data(0x61, TRES,     sizeof TRES))     return false;
    if (!cmd_data(0x82, F_VDCS,   sizeof F_VDCS))   return false;
    if (!cmd_data(0x84, F_TVDCS,  sizeof F_TVDCS))  return false;
    if (!cmd_data(0x86, F_AGID,   sizeof F_AGID))   return false;
    if (!cmd_data(0xe3, PWS,      sizeof PWS))      return false;
    if (!cmd_data(0xe0, F_CCSET,  sizeof F_CCSET))  return false;
    if (!cmd_data(0xe6, F_TSSET,  sizeof F_TSSET))  return false;
    return wait_busy("init");
}
#endif /* EPD_INIT_ACEP_7IN3F */

static void s6s_init(void)
{
#if defined(EPD_INIT_ACEP_7IN3F)
    const bool ok = run_init_sequence_acep();
#elif defined(EPD_S6_INIT_GDEP073E01_V2)
    const bool ok = run_init_sequence_v2();
#else
    const bool ok = run_init_sequence();
#endif
    if (!ok) ESP_LOGE(TAG, "init sequence failed");
    else ESP_LOGI(TAG, "init complete");
}

/* PON -> DRF -> POF, framing an already-sent frame. Same tail as the
 * reference's spectra6_update() after the data write. */
static bool trigger_refresh(void)
{
    if (!cmd(0x04)) return false;                 /* power on */
    if (!wait_busy("power on")) return false;

    static const uint8_t DRF_V[] = {0x00};
    if (!cmd_data(0x12, DRF_V, sizeof DRF_V)) return false;   /* display refresh */
    if (!wait_busy("refresh")) return false;

    static const uint8_t POF_V[] = {0x00};
    if (!cmd_data(0x02, POF_V, sizeof POF_V)) return false;   /* power off */
    bool ok = wait_busy("power off");
    ESP_LOGI(TAG, "refresh done");
    return ok;
}

static void s6s_display(const uint8_t *image)
{
    if (!cmd(0x10)) return;                        /* data transfer (DTM) */
#ifdef EPD_ROTATE_180
    if (!send_buffer_rot180(image, EPD_BUF_BYTES)) return;
#else
    if (!send_buffer(image, EPD_BUF_BYTES)) return;
#endif
    if (!wait_busy("data")) return;
    trigger_refresh();
}

static void s6s_clear(uint8_t color)
{
    uint8_t packed = (color << 4) | color;
    uint8_t row[EPD_WIDTH / 2];                    /* 400 bytes */
    memset(row, packed, sizeof row);

    if (!cmd(0x10)) return;
    for (int y = 0; y < EPD_HEIGHT; y++)
        if (!send_buffer(row, sizeof row)) return;
    if (!wait_busy("data")) return;
    trigger_refresh();
}

/* Diagnostic: one band per palette colour, top-to-bottom (see the base
 * driver). Six on Spectra glass, seven on ACeP, which adds orange. */
static void s6s_show_color_bars(void)
{
    static const uint8_t palette[] = {
        EPD_COL_BLACK, EPD_COL_WHITE,  EPD_COL_YELLOW,
        EPD_COL_RED,   EPD_COL_BLUE,   EPD_COL_GREEN,
#ifdef EPD_COL_ORANGE
        EPD_COL_ORANGE,
#endif
    };
    enum { BANDS = sizeof palette };
    uint8_t row[EPD_WIDTH / 2];                    /* 400 bytes/row */

    if (!cmd(0x10)) return;
    for (int b = 0; b < BANDS; b++) {
        uint8_t packed = (palette[b] << 4) | palette[b];
        memset(row, packed, sizeof row);
        int band_h = EPD_HEIGHT / BANDS;
        if (b == BANDS - 1) band_h += EPD_HEIGHT % BANDS;
        for (int y = 0; y < band_h; y++)
            if (!send_buffer(row, sizeof row)) return;
    }
    if (!wait_busy("data")) return;
    trigger_refresh();
}

static void s6s_show_palette_sweep(void)
{
    uint8_t row[EPD_WIDTH / 2];
    const int band_h = EPD_HEIGHT / 8;             /* 60 rows/band */

    if (!cmd(0x10)) return;
    for (uint8_t n = 0; n < 8; n++) {
        uint8_t packed = (n << 4) | n;
        memset(row, packed, sizeof row);
        for (int y = 0; y < band_h; y++)
            if (!send_buffer(row, sizeof row)) return;
    }
    if (!wait_busy("data")) return;
    trigger_refresh();
}

#ifdef EPD_S6_WAVEFORM
/* ---- EXPERIMENTAL: custom waveform tables (see the header) ---- */

/* A register read: opcode with DC low, then `n` bytes clocked in on the data
 * line with DC high. settle = wait for BUSY between the two, in separate CS
 * frames (a measurement the controller has to finish first); otherwise the
 * answer follows the opcode inside one CS frame. */
static bool wf_read(uint8_t command, uint8_t *out, size_t n, bool settle)
{
    if (!s_spi_rd) return false;
    spi_device_acquire_bus(s_spi_rd, portMAX_DELAY);
    gpio_set_level(EPD_PIN_DC, 0);
    gpio_set_level(EPD_PIN_CS, 0);

    spi_transaction_t tx = {0};
    tx.flags = SPI_TRANS_USE_TXDATA;
    tx.length = 8;
    tx.tx_data[0] = command;
    esp_err_t err = spi_device_polling_transmit(s_spi_rd, &tx);

    bool ready = true;
    if (settle) {
        gpio_set_level(EPD_PIN_CS, 1);
        ready = wait_busy("register read");
        gpio_set_level(EPD_PIN_CS, 0);
    }
    gpio_set_level(EPD_PIN_DC, 1);
    for (size_t off = 0; ready && err == ESP_OK && off < n; ) {
        uint8_t chunk[64];
        const size_t take = (n - off) > sizeof chunk ? sizeof chunk : (n - off);
        spi_transaction_t rx = {0};
        rx.rxlength = take * 8;
        rx.rx_buffer = chunk;
        err = spi_device_polling_transmit(s_spi_rd, &rx);
        if (err == ESP_OK) memcpy(out + off, chunk, take);
        off += take;
    }

    gpio_set_level(EPD_PIN_CS, 1);
    gpio_set_level(EPD_PIN_DC, 0);
    spi_device_release_bus(s_spi_rd);
    if (err != ESP_OK) ESP_LOGW(TAG, "register 0x%02x read failed: %s", command, esp_err_to_name(err));
    return ready && err == ESP_OK;
}

bool s6s_wf_read_temp_raw(uint8_t out[2])
{
    /* TSC: the controller measures while BUSY is low, then answers. */
    return wf_read(0x40, out, 2, true);
}

int s6s_wf_read_stock(uint8_t *raw)
{
    /* 0xA1 returned the table loaded at reset on the research's 7.3in panel. */
    if (!wf_read(0xa1, raw, S6S_WF_READ_BYTES, false)) return -1;
    return s6_lut_locate(raw, S6S_WF_READ_BYTES);
}

uint8_t s6s_wf_pll(void)
{
#if defined(EPD_S6_INIT_GDEP073E01_V2)
    return V2_PLL[0];
#else
    return PLL[0];
#endif
}

s6s_wf_result_t s6s_wf_display(const uint8_t *table, const s6s_wf_regs_t *regs,
                               s6_gate_params_t *gate, const uint8_t *image,
                               s6_gate_t *gate_out, uint32_t *busy_ms)
{
    if (busy_ms) *busy_ms = 0;

    /* The gate sees exactly the bytes about to be written. */
    memcpy(gate->pwr, regs->pwr, sizeof gate->pwr);
    gate->vdcs = regs->vdcs;
    gate->cdi = CDI[0];
    s6_gate_report_t rep;
    const s6_gate_t verdict = s6_lut_gate(table, gate, &rep);
    if (gate_out) *gate_out = verdict;
    if (verdict != S6_GATE_OK) {
        ESP_LOGE(TAG, "custom table refused: %s (slot %d)", s6_gate_name(verdict), rep.bad_slot);
        return S6S_WF_REFUSED;
    }

    /* In custom mode the rails come from PWR, VCOM from VDCS and the frame
     * time from PLL; the table header is ignored. PSR byte 2 bit 7 selects
     * the register table over the OTP waveform. From the upload to the
     * refresh nothing else is sent: no reset, no init, no temperature read. */
    static const uint8_t PSR_CUSTOM[] = {0x5f, 0xe9};
    if (!cmd_data(0x01, regs->pwr, sizeof regs->pwr)) return S6S_WF_IO;
    if (!cmd_data(0x82, &regs->vdcs, 1))              return S6S_WF_IO;
    /* PLL stays as the init left it (s6s_wf_pll). */
    if (!cmd_data(0x00, PSR_CUSTOM, sizeof PSR_CUSTOM)) return S6S_WF_IO;
    if (!cmd_data(0x20, table, S6_LUT_BYTES))         return S6S_WF_IO;

    if (!cmd(0x10)) return S6S_WF_IO;
#ifdef EPD_ROTATE_180
    if (!send_buffer_rot180(image, EPD_BUF_BYTES)) return S6S_WF_IO;
#else
    if (!send_buffer(image, EPD_BUF_BYTES)) return S6S_WF_IO;
#endif
    bool ok = wait_busy("data");

    if (ok) ok = cmd(0x04) && wait_busy("power on");
    if (ok) {
        static const uint8_t DRF_V[] = {0x00};
        const int64_t t0 = esp_timer_get_time();
        ok = cmd_data(0x12, DRF_V, sizeof DRF_V) && wait_busy("refresh");
        if (busy_ms) *busy_ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
    }
    /* Power off with its data byte, whatever happened above: a bare 0x02 is
     * ignored on this controller class and leaves the +-15 V rails up. */
    static const uint8_t POF_V[] = {0x00};
    const bool off = cmd_data(0x02, POF_V, sizeof POF_V) && wait_busy("power off");
    if (!ok || !off) {
        /* Only a reset ends a refresh that will not finish; it also reloads
         * the stock waveform, so the next paint is a stock one. */
        ESP_LOGE(TAG, "custom refresh did not complete; resetting the panel");
        reset_panel();
        return S6S_WF_TIMEOUT;
    }
    ESP_LOGI(TAG, "custom refresh done: %u frames", (unsigned)rep.refresh_frames);
    return S6S_WF_OK;
}
#endif /* EPD_S6_WAVEFORM */

static void s6s_sleep(void)
{
    static const uint8_t DS_V[] = {0xa5};
    cmd_data(0x07, DS_V, sizeof DS_V);             /* deep sleep */
#ifdef EPD_PIN_PWR
    gpio_set_level(EPD_PIN_PWR, 0);                /* EN low: cut panel power */
#endif
}

/* ---------- exported vtable ---------- */

const epd_driver_t spectra6_spi_single_driver = {
    .info = {
#ifdef EPD_INIT_ACEP_7IN3F
        .name      = "ACeP 7-colour single (800x480)",
#else
        .name      = "Spectra-6 single (800x480)",
#endif
        .width     = EPD_WIDTH,
        .height    = EPD_HEIGHT,
        .bpp       = 4,
        .buf_bytes = EPD_BUF_BYTES,
        .grayscale = false,    /* nibbles are indices into 6 (or 7) fixed colours */
    },
    .port_init          = s6s_port_init,
    .init               = s6s_init,
    .clear              = s6s_clear,
    .display            = s6s_display,
    .show_color_bars    = s6s_show_color_bars,
    .show_palette_sweep = s6s_show_palette_sweep,
    .sleep              = s6s_sleep,
};

#endif /* PANEL_DRIVER_SPECTRA6_SPI_SINGLE */
