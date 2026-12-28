/*
 * Seeed reTerminal E1001 -- 7.5" mono (black/white) 800x480, Family C.
 *
 * UC8179-class single-controller panel driven over SPI with a DC command/data
 * line. The init and refresh sequences are ported from bb_epaper's
 * EP75_800x480 panel (epd75_init_sequence_full; the panel for
 * BOARD_SEEED_RETERMINAL_E1001): PWR / PON / PSR=0x1F / TRES / dual-SPI-off /
 * CDI / TCON, then the 1bpp frame to DTM2 (0x13) and a DRF (0x12) refresh.
 * Transport mirrors the 13.3E6 base driver (DC pin, single CS, BUSY-low-busy),
 * just single-controller and monochrome.
 *
 * The frame is a packed 1bpp bitmap, EPD_BUF_BYTES = W*H/8 = 48000 bytes,
 * bit 1 = white. Every wake re-runs init() (full reset + init) before
 * display(), which is the "re-init before refresh" behaviour these
 * UC8179-class panels need, so no separate workaround is required.
 *
 * Beyond that full refresh the 1bpp build also carries bb_epaper's FAST
 * (no-flash) tables, selected at runtime with mono_spi_set_refresh_mode(), and
 * -- behind EPD_MONO_PARTIAL -- its PARTIAL path (old frame to DTM1, new to
 * DTM2, PTOU + DRF under register LUTs). Both are off unless asked for, and
 * the full-refresh bytes are untouched. See "1bpp refresh modes" below.
 */
#include "app_config.h"          /* board.h -> PANEL_DRIVER_* selection */

#if defined(PANEL_DRIVER_MONO_SPI)

#include "drivers/mono_spi.h"

#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#if !defined(EPD_BWR)
/* Bit-banging SCLK/MOSI for the OTP probe means detaching them from the SPI
 * peripheral and putting them back afterwards, which is GPIO-matrix work.
 * The probe is compiled for every E1001-glass build (4-gray AND 1bpp: the
 * fast/partial tables need the same answer); only the BWR panel, which is
 * different glass with no such OTP record, leaves it out. */
#include "esp_rom_gpio.h"
#include "esp_rom_sys.h"
#include "soc/gpio_sig_map.h"
#include "soc/spi_periph.h"
#include "nvs.h"
#include "nvs_flash.h"
#endif
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "panel/busy_sleep.h"
#include "diag_run.h"           /* BUSY timeouts latch a report for the next status */

static const char *TAG = "epd_mono";

/* The 4-gray machinery (LUTs, plane encoding, init) is compiled for EPD_GRAY4
 * builds, which paint only grey, and for EPD_DUAL_DEPTH builds, which keep the
 * 1bpp path exactly as it is and add a grey one beside it (display_gray). */
#if defined(EPD_GRAY4) || (defined(EPD_DUAL_DEPTH) && !defined(EPD_BWR))
#define GRAY4_PATH 1
#else
#define GRAY4_PATH 0
#endif
#if defined(EPD_DUAL_DEPTH) && !defined(EPD_GRAY4) && !defined(EPD_BWR)
#define DUAL_DEPTH 1
#else
#define DUAL_DEPTH 0
#endif
#if DUAL_DEPTH
/* Set by a grey paint until the next mono one; sleep floats the border after
 * it, as the 4-gray build always does. */
static bool s_last_paint_gray = false;
#endif

/* UC8179 opcodes */
#define PSR   0x00
#define PWR   0x01
#define POF   0x02
#define PON   0x04
#define DSLP  0x07
#define DTM1  0x10   /* data start transmission 1 (the "old" plane) */
#define DTM2  0x13   /* data start transmission 2 (the B/W image) */
#define DRF   0x12   /* display refresh */
#define CDI   0x50
#define TCON  0x60
#define TRES  0x61
#define BTST  0x06   /* booster soft start */
#define PTOU  0x92   /* partial out: the next DRF covers the whole panel */
#define CCSET 0xe0   /* cascade setting; 0x02 = TSFIX, use the TSSET value */
#define TSSET 0xe5   /* temperature-sensor value, selects an OTP waveform */
#define LUTC  0x20   /* register LUTs: VCOM, WW, BW (KW), WB (WK), BB (KK), border */
#define LUTWW 0x21
#define LUTBW 0x22
#define LUTWB 0x23
#define LUTBB 0x24
#define LUTBD 0x25

static spi_device_handle_t s_spi;
static bool s_port_inited = false;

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
            ESP_LOGE(TAG, "spi tx fail at off=%u: %s", (unsigned)off, esp_err_to_name(err));
            return err;
        }
    }
    return ESP_OK;
}

static void send_cmd(uint8_t cmd)
{
    gpio_set_level(EPD_PIN_DC, 0);
    spi_tx_raw(&cmd, 1);
}

static void send_data(const uint8_t *buf, size_t len)
{
    gpio_set_level(EPD_PIN_DC, 1);
    spi_tx_raw(buf, len);
}

/* One CS-framed command with optional trailing data. */
static void cmd_data(uint8_t cmd, const uint8_t *data, size_t len)
{
    gpio_set_level(EPD_PIN_CS, 0);
    send_cmd(cmd);
    if (len) send_data(data, len);
    gpio_set_level(EPD_PIN_CS, 1);
}

/* Block while BUSY is low (busy). UC81xx idle == BUSY high. ~60 s cap. */
/* Treat the panel as idle only after BUSY reads high on this many consecutive
 * samples. A single glitch high part-way through a multi-second refresh would
 * otherwise end the wait early and let the caller cut power mid-waveform. */
#define BUSY_IDLE_STABLE_SAMPLES 3

/* How long to allow for BUSY to ASSERT after a command that starts long work.
 * Normal assertion is a few ms; this only bounds the pathological case. */
#define BUSY_ASSERT_TIMEOUT_MS 1000

/* Wait for BUSY to clear. BUSY is active-LOW (0 = busy). */
/* Hard ceiling on any BUSY wait. The longest legitimate operation is a 4-gray
 * full refresh, ~20 s even at the tuner's maximum drive, so 45 s cannot cut a
 * healthy refresh short.
 *
 * It MUST be bounded. This loop previously warned at 60 s and then waited for
 * ever, which on a panel whose BUSY never clears means POF and DSLP are never
 * sent -- and on boards with no panel power-enable pin (the E1001 has none)
 * nothing else can cut the drive. The panel is then left energised
 * indefinitely, and a static field across the ink relaxes the image back to a
 * washed-out grey shortly after every otherwise-correct refresh. That is the
 * field report exactly, including why cutting power at the wall preserves full
 * contrast: it removes the field the firmware failed to remove.
 *
 * Timing out and CONTINUING is the safe failure. Powering the panel down after
 * a possibly-incomplete refresh costs one bad frame; hanging with it driven
 * costs the image and, over time, the panel. */
#define BUSY_WAIT_TIMEOUT_MS 45000

static bool wait_idle(void)
{
    int waited = 0, high = 0;
    bool warned = false;
    while (high < BUSY_IDLE_STABLE_SAMPLES) {
        high = (gpio_get_level(EPD_PIN_BUSY) == 0) ? 0 : high + 1;
        /* While the panel is busy, light-sleep the SoC until BUSY reads high
         * (ready_level 1: this pin is active-LOW) or 10 ms pass. Once it has
         * read high the remaining stable samples keep their 10 ms spacing:
         * epd_busy_sleep() returns at once when the pin is already at the
         * ready level, which would collapse the glitch filter above into
         * three back-to-back reads. */
        if (high) { vTaskDelay(pdMS_TO_TICKS(10)); waited += 10; }
        else      waited += epd_busy_sleep(EPD_PIN_BUSY, 1, 10);   /* real ms */
        if (!warned && waited >= 10000) {
            ESP_LOGW(TAG, "BUSY still low after 10 s; panel may be slow or stuck");
            warned = true;
        }
        if (waited >= BUSY_WAIT_TIMEOUT_MS) {
            ESP_LOGE(TAG, "BUSY never cleared in %d ms; powering the panel down "
                          "anyway rather than leaving it driven",
                     BUSY_WAIT_TIMEOUT_MS);
            diag_note_paint(DIAG_PAINT_READY_TIMEOUT);
            return false;
        }
    }
    return true;
}

/* Wait for the panel to ASSERT busy, i.e. to acknowledge that the work it was
 * just told to do has actually started. Returns false if it never did.
 *
 * This closes a real race. wait_idle() only waits WHILE busy, so if the
 * controller has not pulled BUSY low yet it returns instantly, the caller sends
 * POF, and power is cut part-way through the waveform -- leaving a partial or
 * inverted image on the glass. It is intermittent by nature, and worse on the
 * 4-gray path, which queues register LUTs and two full planes before the
 * refresh begins, so its assertion latency is longer and more variable than
 * mono's. The old fixed 1 ms delay was a guess at that latency; this waits for
 * the event instead of assuming a bound on it. */
static bool wait_busy_asserted(void)
{
    uint32_t waited = 0;
    while (waited < BUSY_ASSERT_TIMEOUT_MS) {
        if (gpio_get_level(EPD_PIN_BUSY) == 0) return true;
        /* Here the event we wait for is BUSY going LOW, so the wake level is
         * 0 -- the opposite of wait_idle(). */
        waited += epd_busy_sleep(EPD_PIN_BUSY, 0, 2);
    }
    return false;
}

static void hw_reset(void)
{
    gpio_set_level(EPD_PIN_RST, 1); vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(EPD_PIN_RST, 0); vTaskDelay(pdMS_TO_TICKS(5));
    gpio_set_level(EPD_PIN_RST, 1); vTaskDelay(pdMS_TO_TICKS(20));
}

#ifndef EPD_BWR
/* ------------------------------------------------------------------ */
/* Which 4-gray waveform this glass wants -- asked of the panel itself.
 *
 * (The 1bpp build compiles this too, since bb_epaper's fast and partial
 * tables differ between the two glass batches in exactly the same way. There
 * the probe runs LAZILY, the first time a non-FULL refresh is asked for, so a
 * device that never leaves FULL never runs it -- see mono_glass_probe_once.)
 *
 * Two batches of E1001 glass are in the field. Newer panels carry a BUILT-IN
 * OTP 4-gray waveform, selected with PSR 0x1F plus a fixed temperature reading;
 * older ones have no such table and can only be driven from register LUTs
 * uploaded over SPI (PSR 0x3F). Choosing wrong gives either no refresh at all
 * or a badly formed image, and until now we chose at BUILD time -- two firmware
 * targets, two device kinds, and an operator flashing both to see which one lit
 * up. The board header even claimed this was unavoidable ("the panel is
 * write-only, so nothing can probe which glass is fitted").
 *
 * It is not. The UC8179 SDA line is bidirectional and the controller will read
 * back its own OTP, which records whether a 4-gray table was burned in. Seeed's
 * own driver does exactly this (uc8179ProbeOtpSupport in Seeed_GFX's
 * TFT_eSPI.cpp), which is how the stock firmware serves both batches from one
 * image. This is a port of that probe.
 *
 * The SPI peripheral cannot do the read: SDA is wired to MOSI alone (MISO on
 * these boards belongs to the SD card), so it is bit-banged with MOSI turned
 * around. The SD card shares SCLK and MOSI, so the bus lock is held across the
 * whole probe and the pins are put back on the peripheral afterwards.
 *
 * Cost is one ~200 ms read per boot, in mono_port_init(), which is idempotent.
 */

/* Build-time override: -1 probes the panel, 0 forces register LUTs, 1 forces
 * the built-in OTP waveform. Kept as an escape hatch for a panel that ever
 * needs overriding; no board pins it any more. */
#ifndef GRAY4_WAVEFORM
#ifdef EPD_GRAY4_REG_LUTS
#define GRAY4_WAVEFORM 0
#else
#define GRAY4_WAVEFORM (-1)
#endif
#endif

/* What to use when the probe cannot answer: 1 = built-in OTP, 0 = register LUTs.
 *
 * This is per board, and it matters most where the two populations differ. A
 * device that has been running the legacy-glass target is KNOWN to be on glass
 * with no built-in table, so falling back to OTP there would break a unit that
 * works today. Its board header sets 0 and keeps that guarantee without pinning
 * the answer, which is what lets it take the probe at all.
 *
 * Everything else defaults to 1, the pre-probe shipped behaviour, so a probe
 * that cannot run is "no new information" rather than "new behaviour". Note
 * that both directions are the opposite of Seeed, who always fall back to
 * register LUTs; ours follows the field evidence per target instead.
 *
 * The 1bpp build is the exception and defaults to 0: there the answer only
 * chooses between bb_epaper's fast/partial tables, and the register-LUT ones
 * drive either batch (TRMNL's default temperature profile uses them on every
 * OG panel), whereas the OTP tables select a waveform legacy glass does not
 * have. A probe that cannot answer should land on the set that works
 * everywhere. */
#ifndef GRAY4_WAVEFORM_FALLBACK
#ifdef EPD_GRAY4
#define GRAY4_WAVEFORM_FALLBACK 1
#else
#define GRAY4_WAVEFORM_FALLBACK 0
#endif
#endif

/* What the panel said, seeded with the fallback above. */
static bool s_gray_use_otp = (GRAY4_WAVEFORM_FALLBACK != 0);

/* Half-period of the bit-banged clock, and the settling time allowed before
 * sampling. 3 us puts this near 160 kHz, comfortably SLOWER than Seeed's
 * digitalWrite-limited ~250-330 kHz rather than the ~500 kHz first shipped.
 * The probe runs at most once in the life of a device (see the NVS cache), so
 * there is nothing to buy by hurrying it. */
#define GRAY_OTP_CLK_US   3
#define GRAY_OTP_BUSY_MS  3000

/* Plausible on-die temperature, in whole degrees C. The controller reports
 * ambient; anything outside this is not a cold room, it is a read path that is
 * not returning real data. Deliberately wide -- the job is to catch a dead or
 * floating line, not to second-guess the sensor. */
#define GRAY_OTP_TEMP_MIN_C (-30)
#define GRAY_OTP_TEMP_MAX_C  85

/* OTP dump geometry: clock out `total` bytes and keep 10 from `skip`. These are
 * positions in the dump rather than documented register addresses -- they come
 * from Seeed's driver and there is no datasheet to re-derive them from, so do
 * not "tidy" them. Two locations are read because the flag lives at different
 * offsets across panel revisions; either one saying 0x01 is enough. */
#define GRAY_OTP_A_TOTAL  0x0BED
#define GRAY_OTP_A_SKIP   0x0BE3
#define GRAY_OTP_B_TOTAL  0x17ED
#define GRAY_OTP_B_SKIP   0x17E3

/* Take SCLK/MOSI off the SPI peripheral and drive them as plain GPIOs.
 * gpio_set_direction() alone is NOT enough: it flips the output enable but
 * leaves the peripheral's signal routed through the GPIO matrix, so the pin
 * would keep following SPI and every bit we clocked would be ignored. */
static void gray_otp_bus_detach(void)
{
    esp_rom_gpio_connect_out_signal(EPD_PIN_SCLK, SIG_GPIO_OUT_IDX, false, false);
    esp_rom_gpio_connect_out_signal(EPD_PIN_MOSI, SIG_GPIO_OUT_IDX, false, false);
    gpio_set_direction((gpio_num_t)EPD_PIN_SCLK, GPIO_MODE_OUTPUT);
    gpio_set_direction((gpio_num_t)EPD_PIN_MOSI, GPIO_MODE_OUTPUT);
    gpio_set_level(EPD_PIN_SCLK, 0);
    gpio_set_level(EPD_PIN_MOSI, 1);
}

/* Put them back exactly the way spi_common wires them for a master. */
static void gray_otp_bus_reattach(void)
{
    const spi_signal_conn_t *sig = &spi_periph_signal[EPD_SPI_HOST];

    gpio_set_direction((gpio_num_t)EPD_PIN_MOSI, GPIO_MODE_INPUT_OUTPUT);
    gpio_set_direction((gpio_num_t)EPD_PIN_SCLK, GPIO_MODE_INPUT_OUTPUT);
    esp_rom_gpio_connect_out_signal(EPD_PIN_MOSI, sig->spid_out, false, false);
    esp_rom_gpio_connect_in_signal(EPD_PIN_MOSI, sig->spid_in, false);
    esp_rom_gpio_connect_out_signal(EPD_PIN_SCLK, sig->spiclk_out, false, false);
    esp_rom_gpio_connect_in_signal(EPD_PIN_SCLK, sig->spiclk_in, false);
}

/* BUSY is active low; the probe wants it HIGH (idle) before each transfer. */
static bool gray_otp_wait_ready(void)
{
    for (int waited = 0; waited < GRAY_OTP_BUSY_MS; waited += 10) {
        if (gpio_get_level(EPD_PIN_BUSY)) return true;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return false;
}

/* Seeed resets before every read in the probe; the controller will not accept a
 * second read command without one. Their timings, not hw_reset()'s. */
static void gray_otp_reset(void)
{
    gpio_set_level(EPD_PIN_RST, 0); vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(EPD_PIN_RST, 1); vTaskDelay(pdMS_TO_TICKS(20));
}

static void gray_otp_cmd(uint8_t cmd)
{
    gpio_set_direction((gpio_num_t)EPD_PIN_MOSI, GPIO_MODE_OUTPUT);
    gpio_set_level(EPD_PIN_CS, 1);
    gpio_set_level(EPD_PIN_CS, 0);
    gpio_set_level(EPD_PIN_SCLK, 0);
    gpio_set_level(EPD_PIN_DC, 0);
    for (int i = 0; i < 8; i++) {
        gpio_set_level(EPD_PIN_MOSI, (cmd & 0x80) ? 1 : 0);
        cmd = (uint8_t)(cmd << 1);
        esp_rom_delay_us(GRAY_OTP_CLK_US);
        gpio_set_level(EPD_PIN_SCLK, 1);
        esp_rom_delay_us(GRAY_OTP_CLK_US);
        gpio_set_level(EPD_PIN_SCLK, 0);
    }
    gpio_set_level(EPD_PIN_CS, 1);
}

/* One CS-framed read byte, MSB first.
 *
 * The sample happens a full clock period AFTER the rising edge, which is the
 * whole point of this function's shape. Seeed's reference reads like this:
 *
 *     digitalWrite(TFT_SCLK, HIGH);
 *     if (digitalRead(TFT_MOSI) == HIGH) data |= 0x01;
 *
 * and looks as though it samples immediately. It does not: on Arduino-ESP32
 * those two calls carry roughly a microsecond of overhead between them, so the
 * panel gets that long to drive the bit. gpio_set_level() is ~100 ns, so the
 * direct translation samples almost on the edge, before the data line is valid.
 * That produced intermittently wrong OTP bytes, and one spurious 0x01 is enough
 * to make legacy glass claim a built-in waveform and render faded. The delays
 * belong between the edge and the sample, not either side of the edges. */
static uint8_t gray_otp_read_byte(void)
{
    uint8_t v = 0;

    gpio_set_level(EPD_PIN_CS, 0);
    gpio_set_level(EPD_PIN_DC, 1);
    gpio_set_level(EPD_PIN_SCLK, 0);
    gpio_set_direction((gpio_num_t)EPD_PIN_MOSI, GPIO_MODE_INPUT);
    for (int i = 0; i < 8; i++) {
        v = (uint8_t)(v << 1);
        gpio_set_level(EPD_PIN_SCLK, 1);
        esp_rom_delay_us(GRAY_OTP_CLK_US);   /* let the panel drive the bit */
        if (gpio_get_level(EPD_PIN_MOSI)) v |= 1;
        gpio_set_level(EPD_PIN_SCLK, 0);
        esp_rom_delay_us(GRAY_OTP_CLK_US);
    }
    gpio_set_direction((gpio_num_t)EPD_PIN_MOSI, GPIO_MODE_OUTPUT);
    gpio_set_level(EPD_PIN_MOSI, 1);
    gpio_set_level(EPD_PIN_CS, 1);
    return v;
}

/* Dump the OTP (command 0xA2) and keep the window we care about. The whole
 * prefix has to be clocked out; there is no seek. */
static void gray_otp_read_window(uint16_t total, uint16_t skip,
                                 uint8_t *buf, size_t len)
{
    size_t got = 0;

    memset(buf, 0, len);
    gray_otp_cmd(0xa2);
    for (uint16_t i = 0; i < total; i++) {
        uint8_t b = gray_otp_read_byte();
        if (i >= skip && got < len) buf[got++] = b;
    }
}

/* The probe's answer, cached in NVS.
 *
 * Which waveform the glass has is a permanent property of the hardware: it
 * cannot change without the panel being replaced. Reading it correctly once is
 * therefore enough for ever, and caching it means a later marginal read can
 * never flip a working panel to the wrong waveform -- which is exactly what
 * happened in the field, and is far worse than not probing at all, because it
 * breaks a display that was previously fine.
 *
 * Cleared by an NVS erase, which is also the escape hatch if a board is ever
 * moved to different glass. */
#define GRAY_NVS_NS   "epdcal"
#define GRAY_NVS_KEY  "gray4_otp"

static bool gray_cached_waveform(bool *use_otp)
{
    nvs_handle_t h;
    if (nvs_open(GRAY_NVS_NS, NVS_READONLY, &h) != ESP_OK) return false;
    uint8_t v = 0xff;
    esp_err_t err = nvs_get_u8(h, GRAY_NVS_KEY, &v);
    nvs_close(h);
    if (err != ESP_OK || v > 1) return false;
    *use_otp = (v != 0);
    return true;
}

static void gray_cache_waveform(bool use_otp)
{
    nvs_handle_t h;
    if (nvs_open(GRAY_NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    if (nvs_set_u8(h, GRAY_NVS_KEY, use_otp ? 1 : 0) == ESP_OK) nvs_commit(h);
    nvs_close(h);
}

static void gray_probe_waveform(void)
{
#if GRAY4_WAVEFORM >= 0
    s_gray_use_otp = (GRAY4_WAVEFORM != 0);
    ESP_LOGI(TAG, "4-gray waveform pinned by the board: %s",
             s_gray_use_otp ? "built-in OTP" : "register LUTs");
#else
    /* A good answer is permanent; do not re-read it and risk a worse one. */
    bool cached = false;
    if (gray_cached_waveform(&cached)) {
        s_gray_use_otp = cached;
        ESP_LOGI(TAG, "4-gray waveform from NVS: %s",
                 s_gray_use_otp ? "built-in OTP" : "register LUTs");
        return;
    }

    uint8_t a[10], a2[10], b[10], t_int = 0, t_frac = 0;
    bool complete = false;

    esp_err_t lock = spi_device_acquire_bus(s_spi, portMAX_DELAY);
    if (lock != ESP_OK) {
        ESP_LOGW(TAG, "4-gray probe skipped, SPI bus busy (%s); keeping %s",
                 esp_err_to_name(lock),
                 s_gray_use_otp ? "built-in OTP" : "register LUTs");
        return;
    }
    gray_otp_bus_detach();

    gray_otp_reset();
    if (gray_otp_wait_ready()) {
        gray_otp_cmd(0x40);
        if (gray_otp_wait_ready()) {
            t_int  = gray_otp_read_byte();
            t_frac = gray_otp_read_byte();
        }
        gray_otp_reset();
        if (gray_otp_wait_ready()) {
            gray_otp_read_window(GRAY_OTP_A_TOTAL, GRAY_OTP_A_SKIP, a, sizeof a);
            gray_otp_reset();
            /* Read the SAME window twice. One spurious bit in the decisive byte
             * is all it takes to send a panel down the wrong path, and a
             * repeatability check is the only thing that catches a read which is
             * marginal rather than absent. */
            if (gray_otp_wait_ready()) {
                gray_otp_read_window(GRAY_OTP_A_TOTAL, GRAY_OTP_A_SKIP,
                                     a2, sizeof a2);
                gray_otp_reset();
                if (gray_otp_wait_ready()) {
                    gray_otp_read_window(GRAY_OTP_B_TOTAL, GRAY_OTP_B_SKIP,
                                         b, sizeof b);
                    complete = true;
                }
            }
        }
    }

    gray_otp_bus_reattach();
    spi_device_release_bus(s_spi);

    if (!complete) {
        ESP_LOGW(TAG, "4-gray probe did not finish (BUSY never went idle); "
                      "keeping %s",
                 s_gray_use_otp ? "built-in OTP" : "register LUTs");
        return;
    }

    /* Sanity-gate the READ PATH before trusting anything it returned. This was
     * read and logged from the start and then never actually checked, which is
     * the check that would have caught the timing bug above. */
    int8_t temp_c = (int8_t)t_int;
    if (temp_c < GRAY_OTP_TEMP_MIN_C || temp_c > GRAY_OTP_TEMP_MAX_C) {
        ESP_LOGW(TAG, "4-gray probe: implausible panel temperature %d C "
                      "(raw %02x.%02x); distrusting the read, keeping %s",
                 temp_c, t_int, t_frac,
                 s_gray_use_otp ? "built-in OTP" : "register LUTs");
        return;
    }
    if (a[0] != a2[0]) {
        ESP_LOGW(TAG, "4-gray probe: unstable OTP read (%02x then %02x at "
                      "%04x); distrusting it, keeping %s",
                 a[0], a2[0], GRAY_OTP_A_SKIP,
                 s_gray_use_otp ? "built-in OTP" : "register LUTs");
        return;
    }

    s_gray_use_otp = (a[0] == 0x01) || (b[0] == 0x01);
    gray_cache_waveform(s_gray_use_otp);
    ESP_LOGI(TAG, "4-gray probe: otp[%04x]=%02x otp[%04x]=%02x temp=%d C -> %s "
                  "(cached)",
             GRAY_OTP_A_SKIP, a[0], GRAY_OTP_B_SKIP, b[0], temp_c,
             s_gray_use_otp ? "built-in OTP waveform" : "register LUTs");
#endif
}
#endif /* !EPD_BWR */

/* ---------- driver entry points ---------- */

static esp_err_t mono_port_init(void)
{
    if (s_port_inited) return ESP_OK;

    gpio_config_t out = {
        .intr_type = GPIO_INTR_DISABLE,
        .mode = GPIO_MODE_OUTPUT,
        .pin_bit_mask = (1ULL << EPD_PIN_RST) | (1ULL << EPD_PIN_DC) | (1ULL << EPD_PIN_CS)
#ifdef EPD_PIN_PWR
                      | (1ULL << EPD_PIN_PWR)
#endif
        ,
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
    gpio_set_level(EPD_PIN_RST, 1);
#ifdef EPD_PIN_PWR
    gpio_set_level(EPD_PIN_PWR, 0);
#endif

    spi_bus_config_t bus = {
        .miso_io_num = -1,
        .mosi_io_num = EPD_PIN_MOSI,
        .sclk_io_num = EPD_PIN_SCLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = EPD_BUF_BYTES,
    };
    spi_device_interface_config_t dev = {
        .clock_speed_hz = EPD_SPI_HZ,
        .mode = 0,
        .spics_io_num = -1,            /* we drive CS by hand */
        .queue_size = 1,
    };
    /* The SD card may share this bus (reTerminal boards) and have initialised
     * it already -- with a MISO line and a full-frame transfer cap, so
     * inheriting it is safe. Tolerate INVALID_STATE like spectra6_spi_single. */
    esp_err_t bus_err = spi_bus_initialize(EPD_SPI_HOST, &bus, SPI_DMA_CH_AUTO);
    if (bus_err != ESP_OK && bus_err != ESP_ERR_INVALID_STATE) {
        ESP_ERROR_CHECK(bus_err);
    }
    ESP_ERROR_CHECK(spi_bus_add_device(EPD_SPI_HOST, &dev, &s_spi));

#ifdef EPD_GRAY4
    /* Ask the glass which waveform it has before anything tries to drive it.
     * Here rather than in mono_init() because mono_init() runs before every
     * refresh, and the answer is a property of the panel, not of the frame. */
#ifdef EPD_PIN_PWR
    gpio_set_level(EPD_PIN_PWR, 1);   /* the probe talks to the panel */
    vTaskDelay(pdMS_TO_TICKS(10));
#endif
    gray_probe_waveform();
#endif

    s_port_inited = true;
    return ESP_OK;
}

/* Init parameter blobs (bb_epaper epd75_init_sequence_full; do NOT edit). */
static const uint8_t PWR_V[]  = {0x07, 0x07, 0x3f, 0x3f};
static const uint8_t PSR_V[]  = {0x1f};
static const uint8_t TRES_V[] = {0x03, 0x20, 0x01, 0xe0};   /* 0x0320=800 x 0x01e0=480 */
static const uint8_t DSPI_V[] = {0x00};                     /* cmd 0x15: dual-SPI off */
static const uint8_t CDI_V[]  = {0x21, 0x07};
static const uint8_t TCON_V[] = {0x22};

/* ------------------------------------------------------------------ */
/* 1bpp refresh modes: FULL, FAST and (behind EPD_MONO_PARTIAL) PARTIAL.
 *
 * All three are bb_epaper's tables for this panel, byte for byte, with their
 * source lines noted so they can be diffed against the library later:
 *
 *   FULL     epd75_init_sequence_full      (bb_ep.inl 3532-3541) -- the
 *            shipped sequence above; unchanged.
 *   FAST     epd75_init_fast_gen2          (826-835)  on glass with the OTP
 *            tables (the batch TRMNL calls EP75_800x480_GEN2, temperature
 *            profile "a"), or
 *            epd75_init_sequence_fast      (763-824)  register LUTs, legacy.
 *   PARTIAL  epd75_init_partial_gen2       (837-899)  OTP-batch glass, or
 *            epd75_init_sequence_partial   (702-761)  register LUTs, legacy.
 *
 * Which batch is fitted comes from the same OTP probe the 4-gray build runs
 * (gray_probe_waveform, cached in NVS), taken lazily on first use here.
 *
 * bb_epaper re-sends the mode's init table before EVERY refresh (bbepRefresh,
 * 4365ff), and the UC8179 needs PON again after each POF anyway, so the driver
 * tracks what the controller was last set up for and re-runs the matching init
 * (after a reset, as bb_epaper's partial table does with EPD_RESET) whenever
 * a paint asks for something else or arrives after a power-off. In the normal
 * wake -- init(), one display(), sleep() -- that check is a no-op and the wire
 * traffic is exactly what it was. */
#if !defined(EPD_GRAY4) && !defined(EPD_BWR)
#define MONO_1BPP 1
#else
#define MONO_1BPP 0
#endif

static int s_refresh_mode = MONO_SPI_REFRESH_FULL;

void mono_spi_set_refresh_mode(int mode)
{
#if MONO_1BPP
    if (mode != MONO_SPI_REFRESH_FULL && mode != MONO_SPI_REFRESH_FAST) {
        ESP_LOGW(TAG, "refresh mode %d unknown; keeping %s", mode,
                 s_refresh_mode == MONO_SPI_REFRESH_FAST ? "FAST" : "FULL");
        return;
    }
    if (mode != s_refresh_mode)
        ESP_LOGI(TAG, "refresh mode -> %s",
                 mode == MONO_SPI_REFRESH_FAST ? "FAST (no flash)" : "FULL");
    s_refresh_mode = mode;
#else
    /* The 4-gray and BWR waveforms are single-mode; there is no fast table. */
    if (mode != MONO_SPI_REFRESH_FULL)
        ESP_LOGW(TAG, "refresh mode %d ignored: only 1bpp builds have a fast "
                      "waveform", mode);
#endif
}

int mono_spi_get_refresh_mode(void)
{
    return s_refresh_mode;
}

#if MONO_1BPP
typedef enum {
    PANEL_UNINIT = 0,   /* reset / asleep: nothing configured */
    PANEL_FULL,         /* epd75_init_sequence_full */
    PANEL_FAST,         /* fast tables (OTP or register LUT) */
    PANEL_PARTIAL,      /* partial tables (register LUT, PSR 0x3F) */
} panel_mode_t;

static panel_mode_t s_panel_mode    = PANEL_UNINIT;  /* what the last init set up */
static bool         s_panel_powered = false;         /* PON sent, no POF since */

static const char *panel_mode_name(panel_mode_t m)
{
    switch (m) {
    case PANEL_FULL:    return "FULL";
    case PANEL_FAST:    return "FAST";
    case PANEL_PARTIAL: return "PARTIAL";
    default:            return "none";
    }
}

/* The glass probe, once per boot and only when a non-FULL mode is first used.
 * The 4-gray build runs it eagerly in mono_port_init() instead; here the
 * default path never touches it, so an E1001 that stays on FULL sees no new
 * boot-time behaviour (no bit-banged read, no NVS write). */
static void mono_glass_probe_once(void)
{
    static bool done = false;
    if (done) return;
    done = true;
    gray_probe_waveform();
}

/* Send one register LUT: `head_len` bytes of populated phase groups, zero-
 * padded to `total` (42 for the UC8179's 7 groups of 6; bb_epaper's GEN2
 * partial table sends 44 for VCOM and is copied as-is). Every bb_epaper mono
 * LUT for this panel is one or two populated groups followed by zeros, which
 * is why the tables below are written as heads. */
static void send_lut(uint8_t cmd, const uint8_t *head, size_t head_len, size_t total)
{
    uint8_t buf[44];
    if (total > sizeof buf) total = sizeof buf;
    if (head_len > total) head_len = total;
    memset(buf, 0, sizeof buf);
    memcpy(buf, head, head_len);
    cmd_data(cmd, buf, total);
}

/* Shared parameter bytes for the register-LUT modes. */
static const uint8_t PSR_REG_V[]     = {0x3f};        /* KW, LUTs from registers */
static const uint8_t CDI_LEGACY_FP[] = {0x29, 0x07};  /* legacy fast + partial */
static const uint8_t CDI_GEN2_PART[] = {0xa9, 0x07};  /* GEN2 partial */
static const uint8_t BTST_GEN2[]     = {0x27, 0x27, 0x18, 0x17};
static const uint8_t CCSET_TSFIX[]   = {0x02};
static const uint8_t TSSET_FAST[]    = {0x5a};        /* the OTP fast waveform */

/* epd75_init_sequence_fast LUT heads (bb_ep.inl 772-823): two populated
 * groups each, 34+1 / 34+1 frames then 34+1 / 0. */
static const uint8_t LUT_FAST_VCOM[12] = {0x00, 34, 1, 34, 1, 0x01,  0x00, 34, 1, 0, 0, 0x01};
static const uint8_t LUT_FAST_WW[12]   = {0x04, 34, 1, 34, 1, 0x01,  0x80, 34, 1, 0, 0, 0x01};
static const uint8_t LUT_FAST_BW[12]   = {0x04, 34, 1, 34, 1, 0x01,  0x80, 34, 1, 0, 0, 0x01};
static const uint8_t LUT_FAST_WB[12]   = {0x84, 34, 1, 34, 1, 0x01,  0x00, 34, 1, 0, 0, 0x01};
static const uint8_t LUT_FAST_BB[12]   = {0x84, 34, 1, 34, 1, 0x01,  0x00, 34, 1, 0, 0, 0x01};
static const uint8_t LUT_FAST_BD[12]   = {0x00, 34, 1, 34, 1, 0x01,  0x00, 34, 1, 0, 0, 0x01};

/* epd75_init_sequence_partial LUT heads (702-760): one populated group,
 * 30+1 / 30+1 frames. WW and BB are all zero -- a true differential update,
 * only pixels whose old and new bits differ are driven. */
static const uint8_t LUT_PART_VCOM[6] = {0x00, 30, 1, 30, 1, 0x01};
static const uint8_t LUT_PART_WW[6]   = {0x00, 30, 1, 30, 1, 0x01};
static const uint8_t LUT_PART_BW[6]   = {0x80, 30, 1, 30, 1, 0x01};
static const uint8_t LUT_PART_WB[6]   = {0x04, 30, 1, 30, 1, 0x01};
static const uint8_t LUT_PART_BB[6]   = {0x00, 30, 1, 30, 1, 0x01};
static const uint8_t LUT_PART_BD[6]   = {0x00, 30, 1, 30, 1, 0x01};

/* epd75_init_partial_gen2 LUT heads (851-898): one group of 30+1 frames.
 * WW == BW and WB == BB, so every pixel is driven toward its new value
 * regardless of the old plane (no inversion, hence no flash). VCOM is sent as
 * 44 bytes in the library's table; kept. */
static const uint8_t LUT_G2P_VCOM[6] = {0x00, 30, 1, 0, 0, 0x01};
static const uint8_t LUT_G2P_WW[6]   = {0x80, 30, 1, 0, 0, 0x01};
static const uint8_t LUT_G2P_BW[6]   = {0x80, 30, 1, 0, 0, 0x01};
static const uint8_t LUT_G2P_WB[6]   = {0x40, 30, 1, 0, 0, 0x01};
static const uint8_t LUT_G2P_BB[6]   = {0x40, 30, 1, 0, 0, 0x01};
static const uint8_t LUT_G2P_BD[6]   = {0x00, 30, 1, 0, 0, 0x01};

/* FULL: the shipped sequence, moved here verbatim from mono_init(). */
static void mono_init_full(void)
{
    cmd_data(PWR, PWR_V, sizeof PWR_V);
    cmd_data(PON, NULL, 0);            /* power on */
    wait_idle();
    cmd_data(PSR,  PSR_V,  sizeof PSR_V);
    cmd_data(TRES, TRES_V, sizeof TRES_V);
    cmd_data(0x15, DSPI_V, sizeof DSPI_V);
    cmd_data(CDI,  CDI_V,  sizeof CDI_V);
    cmd_data(TCON, TCON_V, sizeof TCON_V);

    ESP_LOGI(TAG, "init complete");
}

/* FAST on OTP-batch glass: epd75_init_fast_gen2 (826-835) in order. No PWR,
 * no LUTs: PSR stays 0x1F and TSSET 0x5A picks the built-in fast waveform,
 * the same TSFIX trick the 4-gray OTP init uses with 0x5F. TRES + dual-SPI-
 * off are appended after the library's bytes, as the field-verified 4-gray
 * OTP init does; both are the values the full init sends and the panel's
 * native geometry, so they change nothing bb_epaper relies on the OTP
 * defaults for. */
static void mono_init_fast_otp(void)
{
    cmd_data(PSR,   PSR_V,       sizeof PSR_V);
    cmd_data(CDI,   CDI_V,       sizeof CDI_V);
    cmd_data(PON,   NULL, 0);
    wait_idle();
    cmd_data(BTST,  BTST_GEN2,   sizeof BTST_GEN2);
    cmd_data(CCSET, CCSET_TSFIX, sizeof CCSET_TSFIX);
    cmd_data(TSSET, TSSET_FAST,  sizeof TSSET_FAST);
    cmd_data(TRES,  TRES_V,      sizeof TRES_V);
    cmd_data(0x15,  DSPI_V,      sizeof DSPI_V);
    ESP_LOGI(TAG, "init complete (fast, built-in OTP waveform)");
}

/* FAST on legacy glass: epd75_init_sequence_fast (763-824) in order. */
static void mono_init_fast_legacy(void)
{
    cmd_data(PWR,  PWR_V,         sizeof PWR_V);
    cmd_data(PON,  NULL, 0);
    wait_idle();
    cmd_data(PSR,  PSR_REG_V,     sizeof PSR_REG_V);
    cmd_data(TRES, TRES_V,        sizeof TRES_V);
    cmd_data(CDI,  CDI_LEGACY_FP, sizeof CDI_LEGACY_FP);
    cmd_data(0x15, DSPI_V,        sizeof DSPI_V);
    cmd_data(TCON, TCON_V,        sizeof TCON_V);
    send_lut(LUTC,  LUT_FAST_VCOM, sizeof LUT_FAST_VCOM, 42);
    send_lut(LUTWW, LUT_FAST_WW,   sizeof LUT_FAST_WW,   42);
    send_lut(LUTBW, LUT_FAST_BW,   sizeof LUT_FAST_BW,   42);
    send_lut(LUTWB, LUT_FAST_WB,   sizeof LUT_FAST_WB,   42);
    send_lut(LUTBB, LUT_FAST_BB,   sizeof LUT_FAST_BB,   42);
    send_lut(LUTBD, LUT_FAST_BD,   sizeof LUT_FAST_BD,   42);
    wait_idle();                                     /* table ends BUSY_WAIT */
    ESP_LOGI(TAG, "init complete (fast, register LUTs)");
}

/* PARTIAL on OTP-batch glass: epd75_init_partial_gen2 (837-899). The
 * library's table begins with EPD_RESET; mono_ensure() does that reset. */
static void mono_init_partial_otp(void)
{
    cmd_data(PWR,  PWR_V,         sizeof PWR_V);
    cmd_data(BTST, BTST_GEN2,     sizeof BTST_GEN2);
    cmd_data(PON,  NULL, 0);
    wait_idle();
    cmd_data(PSR,  PSR_REG_V,     sizeof PSR_REG_V);
    cmd_data(TRES, TRES_V,        sizeof TRES_V);
    cmd_data(0x15, DSPI_V,        sizeof DSPI_V);
    cmd_data(CDI,  CDI_GEN2_PART, sizeof CDI_GEN2_PART);
    send_lut(LUTC,  LUT_G2P_VCOM, sizeof LUT_G2P_VCOM, 44);
    send_lut(LUTWW, LUT_G2P_WW,   sizeof LUT_G2P_WW,   42);
    send_lut(LUTBW, LUT_G2P_BW,   sizeof LUT_G2P_BW,   42);
    send_lut(LUTWB, LUT_G2P_WB,   sizeof LUT_G2P_WB,   42);
    send_lut(LUTBB, LUT_G2P_BB,   sizeof LUT_G2P_BB,   42);
    send_lut(LUTBD, LUT_G2P_BD,   sizeof LUT_G2P_BD,   42);
    wait_idle();
    ESP_LOGI(TAG, "init complete (partial, GEN2 register LUTs)");
}

/* PARTIAL on legacy glass: epd75_init_sequence_partial (702-761). */
static void mono_init_partial_legacy(void)
{
    cmd_data(PWR,  PWR_V,         sizeof PWR_V);
    cmd_data(PON,  NULL, 0);
    wait_idle();
    cmd_data(PSR,  PSR_REG_V,     sizeof PSR_REG_V);
    cmd_data(TRES, TRES_V,        sizeof TRES_V);
    cmd_data(0x15, DSPI_V,        sizeof DSPI_V);
    cmd_data(CDI,  CDI_LEGACY_FP, sizeof CDI_LEGACY_FP);
    cmd_data(TCON, TCON_V,        sizeof TCON_V);
    send_lut(LUTC,  LUT_PART_VCOM, sizeof LUT_PART_VCOM, 42);
    send_lut(LUTWW, LUT_PART_WW,   sizeof LUT_PART_WW,   42);
    send_lut(LUTBW, LUT_PART_BW,   sizeof LUT_PART_BW,   42);
    send_lut(LUTWB, LUT_PART_WB,   sizeof LUT_PART_WB,   42);
    send_lut(LUTBB, LUT_PART_BB,   sizeof LUT_PART_BB,   42);
    send_lut(LUTBD, LUT_PART_BD,   sizeof LUT_PART_BD,   42);
    wait_idle();
    ESP_LOGI(TAG, "init complete (partial, legacy register LUTs)");
}

/* Run the init for `want` on a panel that has just been reset. */
static void mono_init_mode(panel_mode_t want)
{
    switch (want) {
    case PANEL_FAST:
        mono_glass_probe_once();
        if (s_gray_use_otp) mono_init_fast_otp();
        else                mono_init_fast_legacy();
        break;
    case PANEL_PARTIAL:
        mono_glass_probe_once();
        if (s_gray_use_otp) mono_init_partial_otp();
        else                mono_init_partial_legacy();
        break;
    default:
        want = PANEL_FULL;
        mono_init_full();
        break;
    }
    s_panel_mode    = want;
    s_panel_powered = true;
}

/* What a full-frame paint should use right now. */
static panel_mode_t mono_display_mode(void)
{
    return (s_refresh_mode == MONO_SPI_REFRESH_FAST) ? PANEL_FAST : PANEL_FULL;
}

/* Make sure the controller is configured for `want` and powered. A no-op
 * straight after mono_init() in the same mode; otherwise a reset + re-init,
 * which is also how a second paint in one wake gets its PON back after the
 * previous refresh's POF. */
static void mono_ensure(panel_mode_t want)
{
    if (s_panel_mode == want && s_panel_powered) return;
    ESP_LOGI(TAG, "re-init for %s (panel was %s, %s)", panel_mode_name(want),
             panel_mode_name(s_panel_mode),
             s_panel_powered ? "powered" : "powered off");
    hw_reset();
    mono_init_mode(want);
}
#endif /* MONO_1BPP */

#if GRAY4_PATH
/* ------------------------------------------------------------------ */
/* 4-level grayscale (EPD_GRAY4 builds, kind seeed_reterminal_e1001_gray; and
 * the grey side of EPD_DUAL_DEPTH builds)
 *
 * Either waveform sends BOTH image planes -- DTM1 (0x10, "old") and DTM2
 * (0x13, "new") -- so each pixel carries 2 bits that land on four optical
 * states in one refresh. On glass with no built-in 4-gray table (see
 * gray_probe_waveform) the waveform itself is uploaded as register LUTs and
 * PSR selects them; the encoding below is the register-LUT one:
 *
 *        white  light-gray  dark-gray  black          (g = 3    2    1    0)
 *   0x10:  1        0           1        0            (bit =  g       & 1)
 *   0x13:  1        1           0        0            (bit = (g >> 1) & 1)
 *
 * Wire format in: 2bpp packed, 4 px/byte, MSB-first (bits 7-6 = leftmost),
 * 0b00 = black .. 0b11 = white, 96000 bytes. 4-gray is always a full refresh.
 *
 * LUTs and init values are Seeed_GFX's (TFT_Drivers/UC8179_Defines.h, the
 * driver behind the stock reTerminal firmware), REPLACING the GoodDisplay
 * GDEY075T7 demo tables this shipped with. Those were not a weaker version of
 * these -- they are a different waveform: four populated phase groups with the
 * last three all zeros, against seven populated groups here. The zeros are why
 * the panel never settled, why every drive-time multiplier changed nothing, and
 * ultimately why a temperature-compensation layer got built on top. There is
 * nothing to compensate now: this is the waveform the working firmware uses. */
static const uint8_t LUT_VCOM_4G[42] = {   /* R20 */
    0x00, 0x00, 0x06, 0x08, 0x07, 0x01,
    0x00, 0x06, 0x0A, 0x0B, 0x0A, 0x01,
    0x00, 0x03, 0x03, 0x00, 0x00, 0x03,
    0x00, 0x05, 0x09, 0x06, 0x06, 0x01,
    0x00, 0x02, 0x02, 0x0A, 0x0A, 0x01,
    0x00, 0x0A, 0x11, 0x06, 0x07, 0x01,
    0x00, 0x02, 0x01, 0x02, 0x01, 0x01,
};
static const uint8_t LUT_WW_4G[42] = {   /* R21, white -> white */
    0x15, 0x00, 0x06, 0x08, 0x07, 0x01,
    0x54, 0x06, 0x0A, 0x0B, 0x0A, 0x01,
    0x90, 0x03, 0x03, 0x00, 0x00, 0x03,
    0x2A, 0x05, 0x09, 0x06, 0x06, 0x01,
    0xAA, 0x02, 0x02, 0x0A, 0x0A, 0x01,
    0x00, 0x0A, 0x11, 0x06, 0x07, 0x01,
    0x28, 0x02, 0x01, 0x02, 0x01, 0x01,
};
static const uint8_t LUT_BW_4G[42] = {   /* R22, black -> white (KW) */
    0x2A, 0x00, 0x06, 0x08, 0x07, 0x01,
    0x59, 0x06, 0x0A, 0x0B, 0x0A, 0x01,
    0x90, 0x03, 0x03, 0x00, 0x00, 0x03,
    0x5A, 0x05, 0x09, 0x06, 0x06, 0x01,
    0xA8, 0x02, 0x02, 0x0A, 0x0A, 0x01,
    0x45, 0x0A, 0x11, 0x06, 0x07, 0x01,
    0xA8, 0x02, 0x01, 0x02, 0x01, 0x01,
};
static const uint8_t LUT_WB_4G[42] = {   /* R23, white -> black (WK) */
    0x16, 0x00, 0x06, 0x08, 0x07, 0x01,
    0xA0, 0x06, 0x0A, 0x0B, 0x0A, 0x01,
    0x90, 0x03, 0x03, 0x00, 0x00, 0x03,
    0x99, 0x05, 0x09, 0x06, 0x06, 0x01,
    0xA0, 0x02, 0x02, 0x0A, 0x0A, 0x01,
    0x40, 0x0A, 0x11, 0x06, 0x07, 0x01,
    0x20, 0x02, 0x01, 0x02, 0x01, 0x01,
};
static const uint8_t LUT_BB_4G[42] = {   /* R24, black -> black (KK) */
    0x26, 0x00, 0x06, 0x08, 0x07, 0x01,
    0x6A, 0x06, 0x0A, 0x0B, 0x0A, 0x01,
    0x90, 0x03, 0x03, 0x00, 0x00, 0x03,
    0x65, 0x05, 0x09, 0x06, 0x06, 0x01,
    0x50, 0x02, 0x02, 0x0A, 0x0A, 0x01,
    0x10, 0x0A, 0x11, 0x06, 0x07, 0x01,
    0x10, 0x02, 0x01, 0x02, 0x01, 0x01,
};
/* Uniform drive-time gain for the register LUTs, in percent. 100 means "as
 * Seeed publishes them", and that is now the shipped value on every build.
 *
 * This knob and its temperature-driven twin both existed to rescue the
 * GoodDisplay tables, whose settling phases were empty: nothing the panel did
 * afterwards could hold the image, so the only lever left looked like drive
 * time. It was never the lever -- stretching it to 150 % changed nothing in the
 * field, which is the result that should have condemned the tables rather than
 * the theory. With Seeed's waveform there is nothing to rescue, so the
 * automatic scaling is gone: no SHT4x read, no ambient-dependent behaviour, the
 * same bytes down the wire every refresh.
 *
 * What remains is a manual override for the on-panel tuner build, which needs
 * to sweep something. Scaling is applied to ALL FIVE LUTs identically, VCOM
 * included: the common plane has to stay time-aligned with the pixel planes, so
 * stretching the pixel LUTs alone desynchronises VCOM and makes the result
 * worse rather than darker. */
#ifndef GRAY4_LUT_GAIN_PCT
#define GRAY4_LUT_GAIN_PCT 100
#endif

/* Send one 42-byte register LUT, scaling only the four phase-duration bytes of
 * each 6-byte group. The level byte (which rail each phase drives to) and the
 * repeat count are structural and must not be touched. */
static void gray_send_lut(uint8_t cmd, const uint8_t *lut, int gain_pct)
{
    if (gain_pct == 100) { cmd_data(cmd, lut, 42); return; }
    uint8_t scaled[42];
    for (int g = 0; g < 7; g++) {
        const uint8_t *src = lut + g * 6;
        uint8_t *dst = scaled + g * 6;
        dst[0] = src[0];                      /* phase level selector */
        for (int ph = 1; ph <= 4; ph++) {     /* four phase durations */
            int v = src[ph] * gain_pct / 100;
            dst[ph] = (uint8_t)(v > 255 ? 255 : v);
        }
        dst[5] = src[5];                      /* repeat count */
    }
    cmd_data(cmd, scaled, 42);
}

/* Register-LUT path init values, all from Seeed_GFX's EPD_INIT_GRAY.
 *
 * PWR is FIVE bytes here, not the four the mono path sends, and byte 1 is 0x17
 * rather than 0x07. Byte 4 is VDHR, which mono leaves at its OTP value; the
 * gray waveform drives the border and the "same level" transitions from that
 * rail, so it is not optional on this path.
 *
 * The booster is the other correction: this shipped as 17 17 28 17, mono's
 * setting, against Seeed's 27 27 28 17. Bytes 0 and 1 are the soft-start drive
 * strength and minimum off time for phases A and B, so ours started the rails
 * softer than the stock firmware does and then asked them to hold up through a
 * waveform three times longer than mono's. Faint output with erratic flashing
 * is what an undersupplied rail looks like. */
static const uint8_t PWR_4G[]  = {0x07, 0x17, 0x3f, 0x3f, 0x07};
static const uint8_t BTST_4G[] = {0x27, 0x27, 0x28, 0x17};
/* 0x3F = the proven mono 0x1F plus the REG bit (LUTs from registers). The GD
 * demo's 0xBF also sets PSR bit7 -- a RES[1:0] resolution-select bit on this
 * controller -- and produced NO refresh on the E1001 bench panel (2026-07-23);
 * Seeed_GFX, bb_epaper and GxEPD2_4G all drive this glass with 0x3F. */
static const uint8_t PSR_4G[]  = {0x3f};
static const uint8_t PLL_4G[]  = {0x06};        /* 50 Hz */
static const uint8_t PWS_4G[]  = {0x88};        /* 0xE3 power saving */
static const uint8_t LPD_4G[]  = {0x00};        /* 0x52 */

/* CDI (0x50) byte 0 at INIT time: VBD[7:6] | DDX[5:4] | CDI[3:0].
 *
 * The border is no longer handled here. It used to be: R25 (LUTBD) got a copy
 * of one of the pixel LUTs and VBD was left at 00 so the border followed it,
 * which drove the border with a full waveform on every refresh and settled it
 * dark. Seeed never writes R25 at all -- they set VBD at REFRESH time instead,
 * in the window preamble (see gray_frame_setup). So this is init-time only and
 * the refresh overwrites it. */
#ifndef GRAY4_CDI_BYTE0
#define GRAY4_CDI_BYTE0 0x10
#endif

/* VCOM DC (command 0x82). Seeed sends 0x12 on this path and always has; the
 * -1 "leave the factory OTP value alone" escape stays available to the tuner
 * build, because a panel that forms the image correctly and then cannot hold it
 * is the one symptom drive time cannot explain and VCOM can. */
#ifndef GRAY4_VDCS
#define GRAY4_VDCS 0x12
#endif

/* Live tuning values. Constant in a normal build (the compiler folds these to
 * the macros above); the EPD_GRAY_TUNER build lets the on-panel sweep change
 * them between refreshes so a whole parameter matrix can be judged on the glass
 * without a reflash per combination. */
static int     s_gray_gain = GRAY4_LUT_GAIN_PCT;
static uint8_t s_gray_cdi0 = GRAY4_CDI_BYTE0;
/* CDI byte 0 in force during the REFRESH, written by the per-frame window
 * preamble. This, not s_gray_cdi0, is the byte whose VBD field decides the
 * border, because the preamble runs after init. Seeed's value; the tuner
 * sweeps it (epd_gray_tune sets both, so a swept border byte is the one
 * actually applied rather than one init quietly overwrites). */
static uint8_t s_gray_frame_cdi0 = 0xa9;
/* Which LUT is uploaded to R25 (border): 0 = none, 1 = WW, 2 = BB. Now 0 --
 * matching Seeed, which leaves R25 alone entirely. Kept as a knob only so the
 * tuner build can still put it back and demonstrate the difference. */
static int     s_gray_border_lut = 0;
/* Runtime VCOM override for the sweep build: -1 keeps the compile-time value
 * (or the factory OTP value when that is -1 too). */
static int     s_gray_vdcs = -1;

void epd_gray_tune(int gain_pct, unsigned cdi_byte0, int border_lut)
{
    s_gray_gain = gain_pct;
    s_gray_cdi0 = (uint8_t)cdi_byte0;
    s_gray_frame_cdi0 = (uint8_t)cdi_byte0;
    s_gray_border_lut = border_lut;
}

void epd_gray_set_vcom(int vdcs)
{
    s_gray_vdcs = vdcs;
}

/* Plane encoding. The two waveform paths need DIFFERENT tables, and using one
 * for the other corrupts the image: feed the register-LUT path the OTP encoding
 * and pure white and pure black come out swapped while the mid-greys pass
 * through untouched, which on a dithered photo reads as a negative. That
 * happened once already, so the two tables live here side by side.
 *
 * The waveform is now chosen at RUNTIME (see gray_probe_waveform), so the
 * encoding has to be too. The two paths genuinely differ:
 *
 * Built-in OTP waveform -- mapped EMPIRICALLY on a production E1001 (bench
 * 2026-07-23). That bench result is the only evidence for this row:
 *
 *        white  light-gray  dark-gray  black         (g = 3    2    1    0)
 *   0x10:  0        1           0        1           (bit = (g & 1) ^ 1)
 *   0x13:  0        0           1        1           (bit = ((g >> 1) & 1) ^ 1)
 *
 * An earlier version of this comment cited Seeed's GxEPD2_reTerminal_E1001_
 * Gray4 example as corroboration. It is not one: that example is a REGISTER-
 * LUT program (it uploads LUTC/LUTWW/LUTKW/LUTWK/LUTKK with PSR 0x3F and never
 * sends CCSET or TSSET), so it says nothing about the OTP path. What it does
 * show is the inverted split for register LUTs -- gray = 3 - g before taking
 * the bits, so white -> (0,0) and black -> (1,1) on (0x10,0x13). That is the
 * COMPLEMENT of our register-LUT row below.
 *
 * Register LUTs -- Seeed_GFX's EPD_PUSH_NEW_GRAY_COLORS, which pairs with the
 * LUT tables uploaded below. It is self-consistent with the LUT names, and that
 * is the check that matters: the (old,new) bit pair selects the LUT, so white
 * must land on WW and black on KK or the waveform drives the wrong transition.
 *
 *        white  light-gray  dark-gray  black         (g = 3    2    1    0)
 *   0x10:  1        0           1        0           (bit = g & 1)
 *   0x13:  1        1           0        0           (bit = (g >> 1) & 1)
 *   LUT:   WW       KW          WK       KK
 *
 * This polarity is FIELD-verified (a user's legacy panel, 2026-08-20) against
 * Seeed_GFX's LUTs, not bench-compared with the GxEPD2 example's inverted
 * planes -- the two examples pair different LUT sets with opposite plane
 * polarities, and each is only meaningful next to its own waveform. Do not
 * "fix" one to match the other without glass in hand.
 *
 * The register-LUT row replaces a table derived on hardware against the
 * GoodDisplay LUTs. Those LUTs are gone, and an encoding is only meaningful
 * next to the waveform it was derived with, so it went with them. */
static inline uint8_t gray_plane_bit(uint8_t g, int plane)
{
    if (s_gray_use_otp)
        return (plane == 1) ? (uint8_t)((g & 1) ^ 1)
                            : (uint8_t)(((g >> 1) & 1) ^ 1);
    return (plane == 1) ? (uint8_t)(g & 1)
                        : (uint8_t)((g >> 1) & 1);
}

#define GRAY_P1_BIT(g) gray_plane_bit((uint8_t)(g), 1)   /* DTM1 (0x10) */
#define GRAY_P2_BIT(g) gray_plane_bit((uint8_t)(g), 2)   /* DTM2 (0x13) */

/* Stream one 1bpp plane derived from the 2bpp frame: plane bit =
 * 8 px/byte MSB-first, row by row. plane is 1 (DTM1) or 2 (DTM2) and the bit
 * comes from the macros above, NOT an open-coded shift -- hand-inlining it here
 * is exactly what let this path drift from mono_clear() and the test pattern,
 * which used the macros and so stayed correct while the image did not. */
static void gray_send_plane(uint8_t dtm_cmd, const uint8_t *image, int plane)
{
    uint8_t row[EPD_WIDTH / 8];
    const uint8_t *in = image;

    gpio_set_level(EPD_PIN_CS, 0);
    send_cmd(dtm_cmd);
    for (int y = 0; y < EPD_HEIGHT; y++) {
        for (int b = 0; b < EPD_WIDTH / 8; b++) {
            uint8_t o = 0;
            for (int k = 0; k < 2; k++) {           /* 2 input bytes -> 8 px */
                uint8_t v = *in++;
                for (int p = 0; p < 4; p++) {
                    uint8_t g = (uint8_t)((v >> (6 - 2 * p)) & 0x3);
                    o = (uint8_t)((o << 1) | (gray_plane_bit(g, plane) & 1));
                }
            }
            row[b] = o;
        }
        send_data(row, sizeof row);
    }
    gpio_set_level(EPD_PIN_CS, 1);
}

/* Preamble every 4-gray frame needs before its planes go down.
 *
 * On the register-LUT path this is Seeed's EPD_SET_WINDOW, which they issue
 * unconditionally at the top of every update: CDI is rewritten to 0xA9, then
 * partial-in (0x91) and a partial window (0x90) covering the whole panel.
 *
 * Two things come out of that, and the first is the one that matters. CDI byte
 * 0 carries VBD, so the border setting that is actually in force during the
 * refresh is 0xA9's VBD=10 -- a fixed level -- not whatever init left behind.
 * That is how the stock firmware gets a clean border without ever writing R25,
 * and it is the answer to the black frame this panel has been growing on every
 * refresh. The border was being driven by an uploaded waveform because we put
 * one in R25 and left VBD following it.
 *
 * The window itself is a no-op geometrically (0,0)-(799,479), but the
 * controller is in partial mode for the transfer, which is the mode Seeed's
 * LUTs were characterised in. The trailing 0x01 is theirs.
 *
 * The built-in OTP path is left alone: it is field-verified as it stands, and
 * Seeed's OTP branch does not share this preamble. */
static void gray_frame_setup(void)
{
    if (s_gray_use_otp) return;

    const uint8_t CDI_FRAME[] = {s_gray_frame_cdi0, 0x07};
    static const uint8_t PTL_FULL[]  = {
        0x00, 0x00,                                   /* x start = 0     */
        (EPD_WIDTH - 1) >> 8, (EPD_WIDTH - 1) & 0xff, /* x end   = 799   */
        0x00, 0x00,                                   /* y start = 0     */
        (EPD_HEIGHT - 1) >> 8, (EPD_HEIGHT - 1) & 0xff,
        0x01,
    };
    cmd_data(CDI, CDI_FRAME, sizeof CDI_FRAME);
    cmd_data(0x91, NULL, 0);                /* partial in */
    cmd_data(0x90, PTL_FULL, sizeof PTL_FULL);
}

/* Emit `rows` solid plane rows (caller has sent the DTM command, CS low). */
static void gray_send_solid_rows(uint8_t fill, int rows)
{
    uint8_t row[EPD_WIDTH / 8];
    memset(row, fill, sizeof row);
    for (int y = 0; y < rows; y++) send_data(row, sizeof row);
}

/* Configure the controller for a 4-gray refresh on a panel that has just been
 * reset: the built-in OTP waveform or the register LUTs, whichever the glass
 * has (s_gray_use_otp, from gray_probe_waveform). */
static void gray_init_panel(void)
{
    if (s_gray_use_otp) {
        /* Built-in OTP 4-gray waveform (bb_epaper epd75_gray_init; TRMNL "a"
         * profile; Seeed's UC8179_INIT_GRAY_OTP). Newer glass carries the table
         * already burned in, selected by fixing the temperature-sensor reading
         * (CCSET TSFIX + TSSET 0x5F). No register LUTs at all -- PSR stays 0x1F
         * exactly like the proven mono init. Verified on a production E1001
         * (bench 2026-07-23), so the ordering is left as it was even where
         * Seeed's OTP branch differs (Seeed sends the booster before PON).
         *
         * PWR is the one addition (#20). bb_epaper's sequence leaves it out,
         * which left VDH/VDL at whatever the panel's OTP holds; every other
         * init on this glass, and Seeed's own OTP 4-gray init, sends
         * 07 07 3F 3F before power-on, so this one does too. */
        static const uint8_t CDI_G2[]  = {0x90, 0x07};
        static const uint8_t BTST_G2[] = {0x27, 0x27, 0x18, 0x17};
        static const uint8_t CCSET_V[] = {0x02};   /* TSFIX: use TSSET value */
        static const uint8_t TSSET_V[] = {0x5f};   /* picks the OTP 4-gray LUT */

        cmd_data(PWR,  PWR_V,  sizeof PWR_V);      /* VDH/VDL +-15 V, as the mono init */
        cmd_data(PSR,  PSR_V,  sizeof PSR_V);      /* 0x1F: KW, OTP LUTs */
        cmd_data(CDI,  CDI_G2, sizeof CDI_G2);
        cmd_data(PON,  NULL, 0);
        wait_idle();
        cmd_data(0x06, BTST_G2, sizeof BTST_G2);
        cmd_data(0xe0, CCSET_V, sizeof CCSET_V);
        cmd_data(0xe5, TSSET_V, sizeof TSSET_V);
        cmd_data(TRES, TRES_V,  sizeof TRES_V);    /* proven on this glass */
        cmd_data(0x15, DSPI_V,  sizeof DSPI_V);
        ESP_LOGI(TAG, "init complete (4-gray built-in OTP waveform)");
    } else {
        /* Register LUTs, for glass with no built-in table. This is Seeed's
         * EPD_INIT_GRAY register-LUT branch in order.
         *
         * The ordering is not incidental. Everything that configures the rails
         * -- PWR, the PLL, VCOM DC and the booster -- goes down BEFORE power-on,
         * because that is when the DC-DC converter starts and latches them. The
         * old sequence set PSR, the PLL, VCOM and CDI after PON, which asked the
         * converter to come up on one set of values and then changed them under
         * it.
         *
         * 0x60 (TCON) and 0x15 (dual-SPI) are deliberately absent: Seeed sends
         * neither on this path, and TCON in particular sets source-to-gate
         * timing that the uploaded waveform assumes the default of. */
        const int vd = (s_gray_vdcs >= 0) ? s_gray_vdcs : GRAY4_VDCS;
        const uint8_t cdi_4g[2] = { s_gray_cdi0, 0x07 };
        const int lut_gain = s_gray_gain;

        cmd_data(PWR,  PWR_4G,  sizeof PWR_4G);
        cmd_data(0x30, PLL_4G,  sizeof PLL_4G);
        if (vd >= 0) { const uint8_t v = (uint8_t)vd; cmd_data(0x82, &v, 1); }
        cmd_data(0x06, BTST_4G, sizeof BTST_4G);   /* booster soft start */
        cmd_data(PON,  NULL, 0);
        wait_idle();
        cmd_data(PSR,  PSR_4G,  sizeof PSR_4G);
        cmd_data(0xe3, PWS_4G,  sizeof PWS_4G);
        cmd_data(CDI,  cdi_4g,  sizeof cdi_4g);
        cmd_data(0x52, LPD_4G,  sizeof LPD_4G);
        cmd_data(TRES, TRES_V,  sizeof TRES_V);

        gray_send_lut(0x20, LUT_VCOM_4G, lut_gain);
        gray_send_lut(0x21, LUT_WW_4G,   lut_gain);
        gray_send_lut(0x22, LUT_BW_4G,   lut_gain);
        gray_send_lut(0x23, LUT_WB_4G,   lut_gain);
        gray_send_lut(0x24, LUT_BB_4G,   lut_gain);
        /* R25 (LUTBD) stays unwritten unless the tuner build asks for it; the
         * border is set by VBD in the per-frame window preamble instead. */
        if (s_gray_border_lut == 1)      gray_send_lut(0x25, LUT_WW_4G, lut_gain);
        else if (s_gray_border_lut == 2) gray_send_lut(0x25, LUT_BB_4G, lut_gain);
        ESP_LOGI(TAG, "init complete (4-gray register LUTs, gain %d%%)",
                 lut_gain);
    }
}
#endif /* GRAY4_PATH */

#ifdef EPD_BWR
/* ------------------------------------------------------------------ */
/* Black/white/RED tri-color (EPD_BWR builds; kind xiao_epaper_75_bwr;
 * DKE DEPG0750RW / GoodDisplay GDEW075Z08-class glass on the UC8179).
 *
 * PSR 0x0F selects the built-in BWR OTP waveform (no register LUTs). Two
 * planes per frame: DTM1 (0x10) = B/W, bit 1 = white; DTM2 (0x13) = red,
 * bit 1 = red ink, red overrides B/W. Corroborated by GxEPD2 750c_Z08, the
 * GoodDisplay GDEY075Z08 demo, bb_epaper EP75R and a DEPG0750RW driver.
 * Full refresh is ~17 s of visible flashing -- normal for this glass.
 *
 * Wire format in: 2bpp packed, 4 px/byte MSB-first, 0b00 = black,
 * 0b01 = white, 0b10 = red, 0b11 reserved (rendered white). The per-plane
 * output bit for value g is (map >> g) & 1: */
#define BWR_KW_MAP   0x0E   /* black->0, white->1, red->1 (white under red), 3->1 */
#define BWR_RED_MAP  0x04   /* red->1, everything else -> 0 */
static const uint8_t PSR_BWR[] = {0x0f};        /* KWR mode, OTP LUTs */
static const uint8_t CDI_BWR[] = {0x11, 0x07};
static const uint8_t BTST_BWR[] = {0x17, 0x17, 0x28, 0x17};

/* Stream one 1bpp plane from the 2bpp frame via the value->bit map. */
static void bwr_send_plane(uint8_t dtm_cmd, const uint8_t *image, uint8_t map)
{
    uint8_t row[EPD_WIDTH / 8];
    const uint8_t *in = image;

    gpio_set_level(EPD_PIN_CS, 0);
    send_cmd(dtm_cmd);
    for (int y = 0; y < EPD_HEIGHT; y++) {
        for (int b = 0; b < EPD_WIDTH / 8; b++) {
            uint8_t o = 0;
            for (int k = 0; k < 2; k++) {           /* 2 input bytes -> 8 px */
                uint8_t v = *in++;
                for (int p = 0; p < 4; p++) {
                    uint8_t g = (uint8_t)((v >> (6 - 2 * p)) & 0x3);
                    o = (uint8_t)((o << 1) | ((map >> g) & 1));
                }
            }
            row[b] = o;
        }
        send_data(row, sizeof row);
    }
    gpio_set_level(EPD_PIN_CS, 1);
}

/* Emit `rows` solid plane rows (caller has sent the DTM command, CS low). */
static void bwr_send_solid_rows(uint8_t fill, int rows)
{
    uint8_t row[EPD_WIDTH / 8];
    memset(row, fill, sizeof row);
    for (int y = 0; y < rows; y++) send_data(row, sizeof row);
}
#endif /* EPD_BWR */

static void mono_init(void)
{
#ifdef EPD_PIN_PWR
    gpio_set_level(EPD_PIN_PWR, 1);   /* EN: enable panel power */
    vTaskDelay(pdMS_TO_TICKS(10));
#endif
    hw_reset();

#if defined(EPD_BWR)
    wait_idle();                               /* BUSY high before first cmd */
    cmd_data(PWR,  PWR_V,    sizeof PWR_V);
    cmd_data(0x06, BTST_BWR, sizeof BTST_BWR); /* booster ("enhanced drive") */
    cmd_data(PON,  NULL, 0);
    wait_idle();
    cmd_data(PSR,  PSR_BWR,  sizeof PSR_BWR);
    cmd_data(TRES, TRES_V,   sizeof TRES_V);
    cmd_data(0x15, DSPI_V,   sizeof DSPI_V);
    cmd_data(CDI,  CDI_BWR,  sizeof CDI_BWR);
    cmd_data(TCON, TCON_V,   sizeof TCON_V);
    ESP_LOGI(TAG, "init complete (BWR OTP waveform; full refresh ~17 s)");
#elif defined(EPD_GRAY4)
    gray_init_panel();
#else
    /* FULL unless a caller selected FAST (mono_spi_set_refresh_mode); the
     * FULL bytes live in mono_init_full(), unchanged. */
    mono_init_mode(mono_display_mode());
#endif
}

/* Refresh an already-loaded frame, then power off. gray4 says the frame went
 * down through the 4-gray path, whose OTP waveform wants DRF's parameter byte. */
static void refresh_power_off(bool gray4)
{
#if GRAY4_PATH
    /* bb_epaper sends DRF with one 0x00 parameter byte in 4-gray mode, and the
     * OTP path is field-verified that way, so it keeps it. Seeed's register-LUT
     * path sends a bare 0x12; with the panel in partial mode by then, a stray
     * data byte after the refresh opcode is not something to improvise on. */
    if (gray4 && s_gray_use_otp) {
        static const uint8_t DRF_V[] = {0x00};
        cmd_data(DRF, DRF_V, sizeof DRF_V);
    } else {
        cmd_data(DRF, NULL, 0);
    }
#else
    (void)gray4;
    cmd_data(DRF, NULL, 0);
#endif
    /* Confirm the refresh actually STARTED before waiting for it to finish.
     * Skipping this is what leaves a half-drawn or inverted image: wait_idle()
     * returns immediately while BUSY is still high, POF cuts power, and the
     * waveform never runs to completion. */
    int64_t t0 = esp_timer_get_time();
    if (!wait_busy_asserted())
        ESP_LOGW(TAG, "panel never asserted BUSY %d ms after DRF; "
                      "refresh may not have started",
                 BUSY_ASSERT_TIMEOUT_MS);
    wait_idle();
    cmd_data(POF, NULL, 0);
    wait_idle();
#if MONO_1BPP
    s_panel_powered = false;   /* the next paint in this wake must PON again */
#endif
    /* Duration is the tell if this ever regresses: a real full refresh is
     * seconds. Sub-second means the panel was powered down early. */
    ESP_LOGI(TAG, "refresh done (%lld ms)",
             (long long)((esp_timer_get_time() - t0) / 1000));
}

#ifdef EPD_GRAY4
#define trigger_refresh() refresh_power_off(true)
#else
#define trigger_refresh() refresh_power_off(false)
#endif

#if MONO_1BPP
/* ---------- 1bpp paint path (full / fast), plus the partial shadow ---------- */

#ifdef EPD_MONO_PARTIAL
/* The last frame this driver put on the glass, in wire layout. The partial
 * path writes it to DTM1 as the "old" plane so the differential LUTs (legacy
 * glass drives only pixels whose old and new bits differ) see the truth. Every
 * full/fast paint, clear and diagnostic pattern refreshes it. */
static uint8_t *s_shadow;
static bool     s_shadow_valid;
static int      s_partials_since_full;

/* TRMNL's hygiene: a flashing full refresh after this many partials
 * (display.cpp 1712-1715, "force full refresh every 8 partials"). */
#define MONO_PARTIALS_BEFORE_FULL 8

static bool shadow_alloc(void)
{
    if (s_shadow) return true;
    s_shadow = heap_caps_malloc(EPD_BUF_BYTES, TESSERAE_FB_CAPS);
    if (!s_shadow) ESP_LOGW(TAG, "no memory for the partial shadow");
    return s_shadow != NULL;
}

static void shadow_set(const uint8_t *image)
{
    if (!shadow_alloc()) return;
    memcpy(s_shadow, image, EPD_BUF_BYTES);
    s_shadow_valid = true;
}

/* Fill rows [y0, y0+n) of the shadow with one byte value (solid patterns). */
static void shadow_fill_rows(int y0, int n, uint8_t fill)
{
    if (!shadow_alloc()) return;
    memset(s_shadow + (size_t)y0 * (EPD_WIDTH / 8), fill, (size_t)n * (EPD_WIDTH / 8));
    if (y0 == 0 && n == EPD_HEIGHT) s_shadow_valid = true;
}
#define SHADOW_SET(img)             shadow_set(img)
#define SHADOW_FILL_ROWS(y0, n, v)  shadow_fill_rows(y0, n, v)
/* After a sequence of row fills that together cover the whole panel. */
#define SHADOW_MARK_VALID()         (s_shadow_valid = (s_shadow != NULL))
#define PARTIALS_RESET()            (s_partials_since_full = 0)
#else
#define SHADOW_SET(img)             ((void)0)
#define SHADOW_FILL_ROWS(y0, n, v)  ((void)0)
#define SHADOW_MARK_VALID()         ((void)0)
#define PARTIALS_RESET()            ((void)0)
#endif /* EPD_MONO_PARTIAL */

/* One 1bpp frame to DTM2 and a refresh in `mode` (FULL or FAST). */
static void mono_paint(const uint8_t *image, panel_mode_t mode)
{
    mono_ensure(mode);
    gpio_set_level(EPD_PIN_CS, 0);
    send_cmd(DTM2);
    send_data(image, EPD_BUF_BYTES);
    gpio_set_level(EPD_PIN_CS, 1);
    trigger_refresh();
    SHADOW_SET(image);
    PARTIALS_RESET();
}
#endif /* MONO_1BPP */

static void mono_display(const uint8_t *image)
{
#if defined(EPD_BWR)
    bwr_send_plane(0x10, image, BWR_KW_MAP);    /* DTM1: B/W, 1 = white */
    bwr_send_plane(DTM2, image, BWR_RED_MAP);   /* DTM2: red, 1 = red   */
    trigger_refresh();
#elif defined(EPD_GRAY4)
    /* Both planes, derived on the fly from the 2bpp buffer (see table). */
    gray_frame_setup();
    gray_send_plane(0x10, image, 1);   /* DTM1, per GRAY_P1_BIT */
    gray_send_plane(DTM2, image, 2);   /* DTM2, per GRAY_P2_BIT */
    trigger_refresh();
#else
    mono_paint(image, mono_display_mode());
#if DUAL_DEPTH
    s_last_paint_gray = false;
#endif
#endif
}

#if DUAL_DEPTH
/* A 2bpp frame on a board whose native frame is 1bpp (EPD_DUAL_DEPTH). The
 * glass probe runs once, on the first grey paint, so a unit that only ever
 * gets mono frames boots and paints exactly as before. The panel is reset into
 * the 4-gray setup and left uninitialised afterwards, so the next mono paint
 * re-runs its own init through mono_ensure(). Always a full refresh. A probe
 * that cannot answer leaves the 1bpp build's fallback in place, register LUTs,
 * which is also what Seeed falls back to for grey. */
static void mono_display_gray(const uint8_t *image)
{
    mono_glass_probe_once();
    hw_reset();
    gray_init_panel();
    gray_frame_setup();
    gray_send_plane(0x10, image, 1);
    gray_send_plane(DTM2, image, 2);
    refresh_power_off(true);
    s_panel_mode      = PANEL_UNINIT;
    s_panel_powered   = false;
    s_last_paint_gray = true;
}

/* The same paint for a caller that cannot hold the 2bpp frame (gray_stream_*
 * in epd_panel.h). The command sequence on the wire is mono_display_gray()'s,
 * byte for byte: same reset and init, DTM1 with plane 1, DTM2 with plane 2,
 * refresh. The only difference is where plane 2 comes from. Plane 1 is derived
 * and sent a row at a time as the frame downloads, so CS stays low with DTM1
 * open between rows; plane 2 is derived in the same pass into the caller's
 * buffer and sent once the last row is in. */
static bool mono_gray_stream_begin(void)
{
    mono_glass_probe_once();
    hw_reset();
    gray_init_panel();
    gray_frame_setup();
    gpio_set_level(EPD_PIN_CS, 0);
    send_cmd(0x10);
    return true;
}

static bool mono_gray_stream_row(const uint8_t *row2bpp, int y, uint8_t *plane2_row)
{
    (void)y;   /* the panel advances its write cursor */
    uint8_t p1[EPD_WIDTH / 8];
    const uint8_t *in = row2bpp;

    for (int b = 0; b < EPD_WIDTH / 8; b++) {
        uint8_t o1 = 0, o2 = 0;
        for (int k = 0; k < 2; k++) {               /* 2 input bytes -> 8 px */
            uint8_t v = *in++;
            for (int p = 0; p < 4; p++) {
                uint8_t g = (uint8_t)((v >> (6 - 2 * p)) & 0x3);
                o1 = (uint8_t)((o1 << 1) | (GRAY_P1_BIT(g) & 1));
                o2 = (uint8_t)((o2 << 1) | (GRAY_P2_BIT(g) & 1));
            }
        }
        p1[b]         = o1;
        plane2_row[b] = o2;
    }
    send_data(p1, sizeof p1);
    return true;
}

static bool mono_gray_stream_end(const uint8_t *plane2, bool complete)
{
    gpio_set_level(EPD_PIN_CS, 1);                  /* close DTM1 */
    if (complete) {
        gpio_set_level(EPD_PIN_CS, 0);
        send_cmd(DTM2);
        for (int y = 0; y < EPD_HEIGHT; y++)
            send_data(plane2 + (size_t)y * (EPD_WIDTH / 8), EPD_WIDTH / 8);
        gpio_set_level(EPD_PIN_CS, 1);
        refresh_power_off(true);
        s_last_paint_gray = true;
    } else {
        /* Abandoned part-way: no refresh was issued, so the glass still shows
         * the previous image. Reset so the half-written RAM and the open
         * partial window cannot leak into whatever paints next. */
        hw_reset();
    }
    s_panel_mode    = PANEL_UNINIT;
    s_panel_powered = false;
    return complete;
}
#endif /* DUAL_DEPTH */

#if MONO_1BPP && defined(EPD_MONO_PARTIAL)
/* ---------- partial refresh (overlay feature; EPD_MONO_PARTIAL builds) ----------
 *
 * bb_epaper's mono partial for this panel, as the official TRMNL firmware
 * drives it: the partial init table (register LUTs, PSR 0x3F; CDI 0xA9 0x07 on
 * OTP-batch glass, 0x29 0x07 on legacy), the old frame to DTM1 and the new
 * frame to DTM2, then PTOU (0x92) + DRF (bb_ep.inl 4414-4415: "partial out,
 * update the entire panel, not just the last memory window"). The rect is
 * therefore informational: the whole panel is refreshed under the partial
 * waveform, and on legacy glass only pixels that changed are driven at all
 * (WW and BB are zero LUTs); on OTP-batch glass every pixel is driven toward
 * its new value without inversion, which is what makes it flash-free.
 *
 * "Old" is the driver's shadow of the last frame it painted (s_shadow). TRMNL
 * instead writes the INVERTED new frame to DTM1 on GEN2 glass
 * (PLANE_FALSE_DIFF, display.cpp 1557-1565) so that every pixel counts as
 * changed; EPD_MONO_PARTIAL_FALSE_DIFF=1 reproduces that for a bench A/B.
 * With the GEN2 LUTs the two are equivalent unless the controller skips
 * pixels whose planes match; with the legacy LUTs only the true old frame
 * gives a correct result, so the default is the shadow on both.
 *
 * After MONO_PARTIALS_BEFORE_FULL partials the next one is promoted to a
 * flashing FULL paint of the same frame (TRMNL's hygiene), and any caller
 * asking for full quality (fast=false / GC16) gets that directly. Every
 * partial leaves the panel powered off in PARTIAL mode; the next full or fast
 * paint sees that in mono_ensure() and resets + re-inits for its own mode, so
 * no explicit restore step is needed here beyond bookkeeping.
 *
 * WHY THIS IS GATED: the overlay feature advertises itself to the server on
 * any board whose driver provides display_partial (overlay_run.c checks
 * epd_supports_partial()). Registering it unconditionally would flip every
 * shipped E1001 from "no overlay" to "overlay-capable" on the next OTA, on a
 * path that has not been seen on either glass batch yet. -DEPD_MONO_PARTIAL
 * (the -partialtest env) opts a bench unit in; once both batches are
 * confirmed the gate can move to the board header. */
#ifndef EPD_MONO_PARTIAL_FALSE_DIFF
#define EPD_MONO_PARTIAL_FALSE_DIFF 0
#endif

static void mono_partial(const uint8_t *image, int x, int y, int w, int h)
{
    /* Clamp to the frame (informational only, see above). */
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > EPD_WIDTH)  w = EPD_WIDTH - x;
    if (y + h > EPD_HEIGHT) h = EPD_HEIGHT - y;
    if (w <= 0 || h <= 0) return;

    if (!s_shadow_valid || !s_shadow) {
        ESP_LOGW(TAG, "partial without a shadow; full repaint");
        mono_paint(image, mono_display_mode());
        return;
    }
    if (s_partials_since_full >= MONO_PARTIALS_BEFORE_FULL) {
        ESP_LOGI(TAG, "%d partials since the last full: forcing a full refresh",
                 s_partials_since_full);
        mono_paint(image, PANEL_FULL);
        return;
    }

    int64_t t0 = esp_timer_get_time();
    mono_ensure(PANEL_PARTIAL);

    /* Old plane -> DTM1. */
    gpio_set_level(EPD_PIN_CS, 0);
    send_cmd(DTM1);
#if EPD_MONO_PARTIAL_FALSE_DIFF
    for (int yy = 0; yy < EPD_HEIGHT; yy++) {
        uint8_t row[EPD_WIDTH / 8];
        const uint8_t *src = image + (size_t)yy * sizeof row;
        for (size_t i = 0; i < sizeof row; i++) row[i] = (uint8_t)~src[i];
        send_data(row, sizeof row);
    }
#else
    send_data(s_shadow, EPD_BUF_BYTES);
#endif
    gpio_set_level(EPD_PIN_CS, 1);

    /* New plane -> DTM2. */
    gpio_set_level(EPD_PIN_CS, 0);
    send_cmd(DTM2);
    send_data(image, EPD_BUF_BYTES);
    gpio_set_level(EPD_PIN_CS, 1);

    cmd_data(PTOU, NULL, 0);
    trigger_refresh();                 /* DRF, wait, POF */

    memcpy(s_shadow, image, EPD_BUF_BYTES);
    s_partials_since_full++;
    ESP_LOGI(TAG, "partial (%d,%d %dx%d) #%d in %lld ms (%s LUTs)", x, y, w, h,
             s_partials_since_full,
             (long long)((esp_timer_get_time() - t0) / 1000),
             s_gray_use_otp ? "GEN2" : "legacy");
}

static void mono_display_partial(const uint8_t *image, int x, int y, int w,
                                 int h, bool fast)
{
    /* Full quality on this glass is the flashing full refresh. */
    if (fast) mono_partial(image, x, y, w, h);
    else      mono_paint(image, PANEL_FULL);
}

static void mono_display_partial_mode(const uint8_t *image, int x, int y,
                                      int w, int h, epd_refresh_t mode)
{
    if (mode == EPD_RF_A2 || mode == EPD_RF_DU)
        mono_partial(image, x, y, w, h);
    else
        mono_paint(image, PANEL_FULL);
}

/* mono_partial() repaints the whole frame with no shadow or when its hygiene
 * full is due; only the fast modes ever stay inside the rect. */
static bool mono_partial_rect_safe(epd_refresh_t mode)
{
    return (mode == EPD_RF_A2 || mode == EPD_RF_DU) && s_shadow_valid &&
           s_shadow && s_partials_since_full < MONO_PARTIALS_BEFORE_FULL;
}

#ifdef EPD_SELFTEST
/* Bench exercise for the -partialtest env, run by mono_show_color_bars() after
 * its bars are on the glass (main.c's EPD_SELFTEST path only paints bars):
 * flip one band via a partial, then flip a second band with a FAST full
 * refresh, logging each. What to look for is in the env comment. */
static void mono_partial_selftest(void)
{
    const int BAND_H = EPD_HEIGHT / 8, STRIDE = EPD_WIDTH / 8;
    uint8_t *frame = heap_caps_malloc(EPD_BUF_BYTES, TESSERAE_FB_CAPS);
    if (!frame || !s_shadow_valid) {
        ESP_LOGW(TAG, "SELFTEST partial: no frame buffer / shadow; skipped");
        free(frame);
        return;
    }
    memcpy(frame, s_shadow, EPD_BUF_BYTES);
    vTaskDelay(pdMS_TO_TICKS(1500));

    /* Band 3 (rows 180-239, white after the bars) -> black, via PARTIAL. */
    for (int yy = 3 * BAND_H; yy < 4 * BAND_H; yy++)
        for (int i = 0; i < STRIDE; i++) frame[yy * STRIDE + i] ^= 0xFF;
    ESP_LOGW(TAG, "SELFTEST partial: flipping band 3 (rows %d-%d)",
             3 * BAND_H, 4 * BAND_H - 1);
    int64_t t0 = esp_timer_get_time();
    mono_partial(frame, 0, 3 * BAND_H, EPD_WIDTH, BAND_H);
    ESP_LOGW(TAG, "SELFTEST partial: done in %lld ms; expect NO flash, band 3 "
                  "now black, other bands untouched",
             (long long)((esp_timer_get_time() - t0) / 1000));
    vTaskDelay(pdMS_TO_TICKS(1500));

    /* Band 4 (rows 240-299, black after the bars) -> white, via FAST full. */
    for (int yy = 4 * BAND_H; yy < 5 * BAND_H; yy++)
        for (int i = 0; i < STRIDE; i++) frame[yy * STRIDE + i] ^= 0xFF;
    const int saved = s_refresh_mode;
    mono_spi_set_refresh_mode(MONO_SPI_REFRESH_FAST);
    ESP_LOGW(TAG, "SELFTEST fast: flipping band 4 (rows %d-%d) with a FAST full",
             4 * BAND_H, 5 * BAND_H - 1);
    t0 = esp_timer_get_time();
    mono_display(frame);
    ESP_LOGW(TAG, "SELFTEST fast: done in %lld ms; expect ~1.5 s, no black "
                  "flash, band 4 now white",
             (long long)((esp_timer_get_time() - t0) / 1000));
    mono_spi_set_refresh_mode(saved);
    free(frame);
}
#endif /* EPD_SELFTEST */
#endif /* MONO_1BPP && EPD_MONO_PARTIAL */

static void mono_clear(uint8_t color)
{
#if defined(EPD_BWR)
    uint8_t g     = (uint8_t)(color & 0x3);
    uint8_t p_kw  = ((BWR_KW_MAP  >> g) & 1) ? 0xFF : 0x00;
    uint8_t p_red = ((BWR_RED_MAP >> g) & 1) ? 0xFF : 0x00;
    gpio_set_level(EPD_PIN_CS, 0);
    send_cmd(0x10);
    bwr_send_solid_rows(p_kw, EPD_HEIGHT);
    gpio_set_level(EPD_PIN_CS, 1);
    gpio_set_level(EPD_PIN_CS, 0);
    send_cmd(DTM2);
    bwr_send_solid_rows(p_red, EPD_HEIGHT);
    gpio_set_level(EPD_PIN_CS, 1);
    trigger_refresh();
#elif defined(EPD_GRAY4)
    /* Solid gray level: both planes carry that level's bit pattern. */
    uint8_t g  = (uint8_t)(color & 0x3);
    uint8_t p1 = GRAY_P1_BIT(g) ? 0xFF : 0x00;
    uint8_t p2 = GRAY_P2_BIT(g) ? 0xFF : 0x00;
    gray_frame_setup();
    gpio_set_level(EPD_PIN_CS, 0);
    send_cmd(0x10);
    gray_send_solid_rows(p1, EPD_HEIGHT);
    gpio_set_level(EPD_PIN_CS, 1);
    gpio_set_level(EPD_PIN_CS, 0);
    send_cmd(DTM2);
    gray_send_solid_rows(p2, EPD_HEIGHT);
    gpio_set_level(EPD_PIN_CS, 1);
    trigger_refresh();
#else
    /* color: EPD_COL_WHITE -> all-white (0xFF), else all-black (0x00). */
    uint8_t fill = (color == EPD_COL_WHITE) ? 0xFF : 0x00;
    uint8_t row[EPD_WIDTH / 8];
    memset(row, fill, sizeof row);

    mono_ensure(mono_display_mode());
    gpio_set_level(EPD_PIN_CS, 0);
    send_cmd(DTM2);
    for (int y = 0; y < EPD_HEIGHT; y++) send_data(row, sizeof row);
    gpio_set_level(EPD_PIN_CS, 1);
    trigger_refresh();
    SHADOW_FILL_ROWS(0, EPD_HEIGHT, fill);
    PARTIALS_RESET();
#endif
}

#if defined(EPD_BWR)
/* BWR selftest: 4 horizontal bands, black / white / RED / white, top to
 * bottom. The band order on glass confirms the plane maps empirically (the
 * gray bring-up taught us reference tables can lie about this family). */
static void mono_show_color_bars(void)
{
    const int BAND_H = EPD_HEIGHT / 4;
    static const uint8_t bands[4] = {0x0, 0x1, 0x2, 0x1};   /* blk wht RED wht */

    gpio_set_level(EPD_PIN_CS, 0);
    send_cmd(0x10);
    for (int b = 0; b < 4; b++)
        bwr_send_solid_rows(((BWR_KW_MAP >> bands[b]) & 1) ? 0xFF : 0x00, BAND_H);
    gpio_set_level(EPD_PIN_CS, 1);

    gpio_set_level(EPD_PIN_CS, 0);
    send_cmd(DTM2);
    for (int b = 0; b < 4; b++)
        bwr_send_solid_rows(((BWR_RED_MAP >> bands[b]) & 1) ? 0xFF : 0x00, BAND_H);
    gpio_set_level(EPD_PIN_CS, 1);

    trigger_refresh();
}
#elif defined(EPD_GRAY4)
/* Gray-ramp selftest: 4 horizontal bands, black -> dark gray -> light gray ->
 * white, top to bottom. Even spacing between the two grays is the bench
 * tuning target (LUT variants exist if a batch renders too light/dark). */
static void mono_show_color_bars(void)
{
    const int BAND_H = EPD_HEIGHT / 4;   /* 120 rows/band */

    gray_frame_setup();
    gpio_set_level(EPD_PIN_CS, 0);
    send_cmd(0x10);
    for (int g = 0; g < 4; g++)
        gray_send_solid_rows(GRAY_P1_BIT(g) ? 0xFF : 0x00, BAND_H);
    gpio_set_level(EPD_PIN_CS, 1);

    gpio_set_level(EPD_PIN_CS, 0);
    send_cmd(DTM2);
    for (int g = 0; g < 4; g++)
        gray_send_solid_rows(GRAY_P2_BIT(g) ? 0xFF : 0x00, BAND_H);
    gpio_set_level(EPD_PIN_CS, 1);

    trigger_refresh();
}
#elif DUAL_DEPTH && defined(EPD_SELFTEST)
/* Dual-depth selftest: the 4-gray ramp, black -> dark -> light -> white, top
 * to bottom, through the same path display_gray takes. The mono path is the
 * shipped one; the grey one is what a bench pass on new glass has to judge. */
static void mono_show_color_bars(void)
{
    const int BAND_H = EPD_HEIGHT / 4;

    mono_glass_probe_once();
    hw_reset();
    gray_init_panel();
    gray_frame_setup();
    gpio_set_level(EPD_PIN_CS, 0);
    send_cmd(0x10);
    for (int g = 0; g < 4; g++)
        gray_send_solid_rows(GRAY_P1_BIT(g) ? 0xFF : 0x00, BAND_H);
    gpio_set_level(EPD_PIN_CS, 1);
    gpio_set_level(EPD_PIN_CS, 0);
    send_cmd(DTM2);
    for (int g = 0; g < 4; g++)
        gray_send_solid_rows(GRAY_P2_BIT(g) ? 0xFF : 0x00, BAND_H);
    gpio_set_level(EPD_PIN_CS, 1);
    refresh_power_off(true);
    s_panel_mode      = PANEL_UNINIT;
    s_panel_powered   = false;
    s_last_paint_gray = true;
}
#else
/* Diagnostic: 8 alternating black/white horizontal bands. On a healthy panel
 * this shows crisp stripes; smearing or a blank screen points at the init or
 * the data transport. */
static void mono_show_color_bars(void)
{
    const int BAND_H = EPD_HEIGHT / 8;   /* 60 rows/band */
    uint8_t row[EPD_WIDTH / 8];

    mono_ensure(mono_display_mode());
    gpio_set_level(EPD_PIN_CS, 0);
    send_cmd(DTM2);
    for (int b = 0; b < 8; b++) {
        const uint8_t fill = (b & 1) ? 0x00 : 0xFF;         /* white, black, ... */
        memset(row, fill, sizeof row);
        for (int y = 0; y < BAND_H; y++) send_data(row, sizeof row);
        SHADOW_FILL_ROWS(b * BAND_H, BAND_H, fill);
    }
    SHADOW_MARK_VALID();   /* the eight bands covered every row */
    gpio_set_level(EPD_PIN_CS, 1);
    trigger_refresh();
    PARTIALS_RESET();
#if defined(EPD_SELFTEST) && defined(EPD_MONO_PARTIAL)
    mono_partial_selftest();
#endif
}
#endif /* EPD_GRAY4 */

/* Diagnostic: vertical stripe pattern -- a finer transport check. In 4-gray
 * mode both planes get the pattern (alternating black/white pixels); sending
 * a single plane would pair fresh data with a stale second plane. */
static void mono_show_palette_sweep(void)
{
    uint8_t row[EPD_WIDTH / 8];
    memset(row, 0xAA, sizeof row);       /* alternating pixels */

#ifdef EPD_GRAY4
    gray_frame_setup();
#endif
#if defined(EPD_GRAY4) || defined(EPD_BWR)
    gpio_set_level(EPD_PIN_CS, 0);
    send_cmd(0x10);
    for (int y = 0; y < EPD_HEIGHT; y++) send_data(row, sizeof row);
    gpio_set_level(EPD_PIN_CS, 1);
#else
    mono_ensure(mono_display_mode());
#endif
    gpio_set_level(EPD_PIN_CS, 0);
    send_cmd(DTM2);
    for (int y = 0; y < EPD_HEIGHT; y++) send_data(row, sizeof row);
    gpio_set_level(EPD_PIN_CS, 1);
    trigger_refresh();
#if MONO_1BPP
    SHADOW_FILL_ROWS(0, EPD_HEIGHT, 0xAA);
    PARTIALS_RESET();
#endif
}

static void mono_sleep(void)
{
#if DUAL_DEPTH
    if (s_last_paint_gray) {
        static const uint8_t CDI_FLOAT_G[] = {0xf7};
        cmd_data(CDI, CDI_FLOAT_G, sizeof CDI_FLOAT_G);
    }
#endif
#if defined(EPD_BWR) || defined(EPD_GRAY4)
    /* Float the border before sleeping (GD/GxEPD2 deep-sleep sequence).
     *
     * Without this the border electrode is left sitting at a DC potential for
     * the whole sleep -- minutes to hours -- and that steady bias darkens it.
     * The 4-gray path was missing it because the step arrived with the BWR
     * bring-up and was guarded to that panel alone.
     *
     * This matches the field report exactly, including the detail the earlier
     * border-LUT theory could not explain: a black frame that "is not there for
     * a brief moment" during a refresh. The refresh drives the border along
     * with everything else, briefly relieving it; then power drops, the bias
     * returns, and it darkens again over the sleep. Plain mono is left alone --
     * it is confirmed good on this glass and there is nothing to fix. */
    static const uint8_t CDI_FLOAT[] = {0xf7};
    cmd_data(CDI, CDI_FLOAT, sizeof CDI_FLOAT);
#endif
#if MONO_1BPP
    /* The FAST (legacy) and PARTIAL tables leave CDI at 0x29 / 0xA9, whose
     * VBD field differs from the full path's 0x21. Plain mono is confirmed to
     * sleep cleanly with 0x21 in place, so put that back before DSLP when
     * another mode was the last thing set up. Only runs when a caller used
     * FAST or PARTIAL; the default path's sleep is untouched. */
    if (s_panel_mode == PANEL_FAST || s_panel_mode == PANEL_PARTIAL)
        cmd_data(CDI, CDI_V, sizeof CDI_V);
    s_panel_mode    = PANEL_UNINIT;
    s_panel_powered = false;
#endif
    uint8_t magic = 0xA5;
    cmd_data(DSLP, &magic, 1);            /* deep sleep */
#ifdef EPD_PIN_PWR
    gpio_set_level(EPD_PIN_PWR, 0);       /* EN low: cut panel power */
#endif
}

/* ---------- exported vtable ---------- */

const epd_driver_t mono_spi_driver = {
    .info = {
#if defined(EPD_BWR)
        .name      = "BWR 7.5\" (800x480, 2bpp, red)",
        .bpp       = 2,
        .grayscale = false,    /* black/white/red: a palette, not gray levels */
#elif defined(EPD_GRAY4)
        .name      = "Mono 7.5\" (800x480, 4-gray 2bpp)",
        .bpp       = 2,
        .grayscale = true,     /* 4 true gray levels */
#else
        .name      = "Mono 7.5\" (800x480, 1bpp)",
        .bpp       = 1,
        .grayscale = false,    /* no intermediate level exists at 1bpp */
#endif
        .width     = EPD_WIDTH,
        .height    = EPD_HEIGHT,
        .buf_bytes = EPD_BUF_BYTES,
    },
    .port_init          = mono_port_init,
    .init               = mono_init,
    .clear              = mono_clear,
    .display            = mono_display,
#if DUAL_DEPTH
    .display_gray       = mono_display_gray,
    .gray_stream_buffer_plane2 = true,
    .gray_stream_begin  = mono_gray_stream_begin,
    .gray_stream_row    = mono_gray_stream_row,
    .gray_stream_end    = mono_gray_stream_end,
#endif
    .show_color_bars    = mono_show_color_bars,
    .show_palette_sweep = mono_show_palette_sweep,
    .sleep              = mono_sleep,
    /* Partial refresh is opt-in per build: providing display_partial is what
     * advertises the overlay capability (epd_supports_partial), and shipped
     * E1001 targets must not gain it on an OTA before both glass batches have
     * been seen. See the mono_partial() comment. */
#if MONO_1BPP && defined(EPD_MONO_PARTIAL)
    .display_partial      = mono_display_partial,
    .display_partial_mode = mono_display_partial_mode,
    .partial_rect_safe    = mono_partial_rect_safe,
#endif
};

#endif /* PANEL_DRIVER_MONO_SPI */
