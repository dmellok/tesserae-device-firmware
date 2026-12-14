/*
 * Family F: raw parallel e-paper glass, 16-level grayscale (see the header).
 *
 * HOW THE PANEL IS DRIVEN
 *
 * The source (column) driver is a long shift register fed 8 bits at a time on
 * the data bus, one CL pulse per byte. Each pixel is TWO bits, so one byte
 * carries four pixels, MSB pair = leftmost:
 *
 *     0b00  neutral   (drive, but toward nothing -- also the discharge code)
 *     0b01  darken    (push this pixel toward black)
 *     0b10  lighten   (push this pixel toward white)
 *     0b11  skip      (leave the pixel floating)
 *
 * A row is therefore EPD_WIDTH/4 bytes, clocked out by the LCD/i80 peripheral
 * in one DMA burst, then latched into the driver outputs by a pulse on LE.
 * The gate (row) driver is a second shift register with no data bus at all:
 * SPV loads a single token and each CKV rising edge walks it down one row. So
 * a "pass" over the panel is: row_start() to seed the gate driver, then 540 x
 * (write a row, LE, CKV). Every pass drives the whole panel for one waveform
 * step; grey comes from repeating that with different codes.
 *
 * WHERE THE GREYS COME FROM
 *
 * EPD_PAR_GRAY_MATRIX is 16 rows (one per grey level) x N columns (one per
 * pass), each entry the 2-bit code above. Level 0 is eight darkens, level 15
 * eight lightens, and the levels between are the mixtures that land on evenly
 * spaced tones. The matrix assumes the panel STARTS FROM WHITE, which is why
 * every update runs the black/white clear cycle first.
 *
 * Pass count is derived from the matrix size, so retuning a panel's greys is a
 * table edit, not a code change. Two 256-entry lookups (built once at
 * port_init) turn a source byte -- two 4bpp pixels -- straight into its drive
 * codes for a given pass, so the per-row inner loop is table reads and ORs.
 *
 * TIMING
 *
 * At 40 MHz and 8 bits/clock a 240-byte row plus its 16 bytes of line padding
 * is ~6.4 us, so a pass over 540 rows is ~3.5 ms. A full update is 32 clear
 * passes + 8 grey passes ~= 150 ms. That is fast enough that the row loop runs
 * with interrupts on and no yield: FreeRTOS tick preemption inside a pass is
 * survivable here (a row is driven a fraction longer, not wrongly), and the
 * whole update is far shorter than a tick-free critical section should be.
 *
 * CONTROL LINES BEHIND A 74HCT4094 (EPD_PAR_CTRL_HCT4094)
 *
 * The LilyGo T5 4.7" S3 (EPD47 family, PCB "Screen-4.7-S3 V2.x") has no GPIO
 * for LE, SPV, OE or MODE, and no PMIC: those four lines and the three panel
 * supply controls (power disable, -V and +V enables) are the outputs of a
 * 74HCT4094 shift register on three GPIOs (data, clock, strobe). Every change
 * to one of them is an 8-bit push. CKV stays a GPIO and the data bus, CL and
 * STH stay on the i80 peripheral, STH as its D/C line (EPD_PAR_STH_ON_DC).
 * The register push, the power on/off sequence and the frame start/end
 * (cfg_push, power(), row_start() and pass_end() under EPD_PAR_CTRL_HCT4094)
 * closely follow Tactility's driver for this board, push_register(),
 * t5s3_epd_power_on()/t5s3_epd_power_off() and start_frame()/end_frame() in
 * Drivers/lilygo-t5s3-epd-module/source/t5s3_epd.cpp
 * (TactilityProject/Tactility#668, LGPL-3.0-or-later), and LilyGo's own
 * LilyGo-EPD47 (branch esp32s3, src/ed047tc1.c: epd_poweron(),
 * epd_poweroff(), epd_start_frame(), epd_end_frame(); GPL-3.0). Both descend
 * from epdiy (LGPL-3.0-or-later). This file is AGPL-3.0-or-later, which both
 * licences allow it to be combined with.
 */
#include "app_config.h"          /* board.h -> PANEL_DRIVER_* selection */

#if defined(PANEL_DRIVER_PARALLEL_EPD_GRAY)

#include "drivers/parallel_epd_gray.h"

#include <stdlib.h>
#include <string.h>

/* Selftest sheet letters. font8x8_basic.h holds a definition, not a
 * declaration, and splash.c already owns the one copy of the array. */
extern char font8x8_basic[128][8];

#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#ifdef EPD_PAR_POWER_TPS65185
#include "i2c_bus.h"
#include "io_expander.h"
#endif
#if defined(EPD_PAR_CTRL_HCT4094) && defined(EPD_PAR_POWER_TPS65185)
#error "EPD_PAR_CTRL_HCT4094 and EPD_PAR_POWER_TPS65185 are two different boards"
#endif
#ifdef EPD_PAR_CTRL_HCT4094
#include "hal/gpio_ll.h"
#include "soc/gpio_struct.h"
#endif

#ifdef EPD_PWR_M5PM1_PIN
#include "m5pm1.h"
/* Panel rail on an M5PM1 output instead of a GPIO. A failed write degrades to
 * a blank paint plus a log line; it never asserts. */
static void pwr_set(bool on)
{
    if (m5pm1_gpio_output(EPD_PWR_M5PM1_PIN, on) != ESP_OK) {
        ESP_LOGW("epd_par", "panel rail %s failed (PMIC)", on ? "on" : "off");
    }
}
#define PWR_SET(level)  pwr_set(level)
#else
#define PWR_SET(level)  gpio_set_level(EPD_PIN_PWR, (level))
#endif

static const char *TAG = "epd_par";

/* ------------------------------------------------------------------ */
/* Board-supplied knobs, with the defaults the M5 4.7" glass wants.    */
/* ------------------------------------------------------------------ */

#ifndef EPD_PAR_PCLK_HZ
#define EPD_PAR_PCLK_HZ        (40 * 1000 * 1000)
#endif
#ifndef EPD_PAR_BUS_WIDTH
#define EPD_PAR_BUS_WIDTH      8
#endif
/* Extra bytes clocked out after each row. The source driver's shift register
 * is wider than the visible glass; without the trailing clocks the last real
 * pixels never reach their outputs. FastEPD calls this iLinePadding. */
#ifndef EPD_PAR_LINE_PADDING
#define EPD_PAR_LINE_PADDING   16
#endif
/* Settling time after a pass, before the next one seeds the gate driver. */
#ifndef EPD_PAR_PASS_SETTLE_US
#define EPD_PAR_PASS_SETTLE_US 230
#endif

/* Clear-cycle depth. The four-phase black/white/black/white cycle is FastEPD's
 * CLEAR_SLOW, its default for a full update: it costs ~120 ms and is what makes
 * the grey matrix's "starts from white" assumption true. */
#ifndef EPD_PAR_CLEAR_PASSES
#define EPD_PAR_CLEAR_PASSES   8
#endif

/* Partial refresh is opt-in per board (EPD_PAR_PARTIAL). It costs a second
 * full-frame copy in PSRAM and drops the rails after every update (see
 * update_done), so a board that has not had a partial judged on its own glass
 * keeps exactly the full-refresh behaviour it shipped with. */
#ifdef EPD_PAR_PARTIAL
/* Passes of the 1-bit (DU/A2) partial. FastEPD's iPartialPasses default; a
 * panel that leaves greyish blacks after a fast partial wants more. */
#ifndef EPD_PAR_PARTIAL_PASSES
#define EPD_PAR_PARTIAL_PASSES 4
#endif
/* EPD_PAR_PARTIAL_WHOLE_RECT: a grey partial drives every pixel of the whole
 * rect through the clear and the matrix, not only the pixels (and rows) that
 * differ from the glass copy, so the window is one conventional update (what
 * an IT8951 GC16 window does) and the unchanged pixels inside it are driven in
 * company with their neighbours as a full paint would. The rect flashes as a
 * whole; nothing outside it is touched either way. A knob for judging on glass
 * whether the masked form (the default) is what leaves a window partly updated
 * or off its tone (#39): with it, what the rect holds is exactly what the glass
 * shows afterwards, so a window still wrong says the rect's content is. */
#endif

/* 2-bit drive codes, replicated across a byte (4 pixels). */
#define CODE_NEUTRAL  0x00
#define CODE_DARKEN   0x55
#define CODE_LIGHTEN  0xAA

#define ROW_BYTES     (EPD_WIDTH / 4)          /* 4 px per byte */
#define SRC_PITCH     (EPD_WIDTH / 2)          /* 4bpp source, 2 px per byte */
#define TX_BYTES      (ROW_BYTES + EPD_PAR_LINE_PADDING)

static const uint8_t s_matrix[] = EPD_PAR_GRAY_MATRIX;
#define GRAY_PASSES  ((int)(sizeof(s_matrix) / 16))

/* Optional candidate matrix under evaluation. When the board defines it, the
 * selftest paints the two matrices side by side, one per half of the scan
 * axis, so a single flash judges a retune. Normal display keeps using
 * EPD_PAR_GRAY_MATRIX until the candidate is promoted.
 *
 * The candidate may have a different pass count: the sheet runs the longer
 * of the two, and the shorter matrix's missing passes are filled with skip
 * codes, which float those pixels while the other half is still driven. */
#ifdef EPD_PAR_GRAY_MATRIX_B
static const uint8_t s_matrix_b[] = EPD_PAR_GRAY_MATRIX_B;
#define GRAY_PASSES_B  ((int)(sizeof(s_matrix_b) / 16))
#define SHEET_PASSES   (GRAY_PASSES > GRAY_PASSES_B ? GRAY_PASSES \
                                                    : GRAY_PASSES_B)
_Static_assert(sizeof(s_matrix_b) % 16 == 0,
               "candidate grey matrix must be 16 rows x N passes");
#else
#define SHEET_PASSES   GRAY_PASSES
#endif

_Static_assert(EPD_WIDTH % 8 == 0, "parallel EPD needs a width divisible by 8");
_Static_assert(EPD_BUF_BYTES == (size_t)EPD_WIDTH * EPD_HEIGHT / 2,
               "parallel_epd_gray is a 4bpp driver; EPD_BUF_BYTES must be W*H/2");
_Static_assert(sizeof(s_matrix) % 16 == 0,
               "grey matrix must be 16 rows (one per level) x N passes");

/* ------------------------------------------------------------------ */
/* State                                                              */
/* ------------------------------------------------------------------ */

static esp_lcd_i80_bus_handle_t     s_bus;
static esp_lcd_panel_io_handle_t    s_io;
static bool                         s_port_inited;
static bool                         s_powered;

/* Two DMA line buffers, ping-ponged: the CPU builds row n+1 while the
 * peripheral is still shifting row n. Each is padded to TX_BYTES with zeros
 * (neutral), which is what the off-glass tail of the shift register should
 * see. */
static uint8_t *s_line[2];

/* pass-major 256-entry tables: source byte (two 4bpp pixels) -> the pair of
 * 2-bit drive codes for that pass, positioned in the high or low nibble of an
 * output byte. Built once from s_matrix. Sized SHEET_PASSES so the selftest
 * can index past a shorter matrix's own passes (those entries are skip). */
static uint8_t *s_code_hi;   /* SHEET_PASSES * 256 */
static uint8_t *s_code_lo;
#ifdef EPD_PAR_GRAY_MATRIX_B
static uint8_t *s_code_hi_b;
static uint8_t *s_code_lo_b;
#endif

static volatile bool s_dma_done = true;

#ifdef EPD_PAR_PARTIAL
/* What the glass shows, as a 4bpp frame. The panel has no controller and no
 * memory, so a partial can only find the pixels that need driving by diffing
 * the new frame against this. Every full paint and clear refreshes it; the
 * selftest sheets (not a frame) mark it invalid; a reboot or deep sleep loses
 * it, and a partial with no valid copy falls back to a full paint, which
 * rebuilds it. Allocated on the first full paint, in PSRAM: 960000 bytes on
 * the ED133UT2. */
static uint8_t *s_glass;
static bool     s_glass_valid;
#endif

static bool IRAM_ATTR on_tx_done(esp_lcd_panel_io_handle_t io,
                                 esp_lcd_panel_io_event_data_t *ev, void *ctx)
{
    (void)io; (void)ev; (void)ctx;
    s_dma_done = true;
    return false;
}

/* ------------------------------------------------------------------ */
/* Gate-driver (row) control                                          */
/* ------------------------------------------------------------------ */

#ifdef EPD_PAR_CTRL_HCT4094
/* Shadow of the 74HCT4094's outputs. Pushed MSB-first in LilyGo's order, so
 * the first bit shifted in (OE) lands on the last output. */
static struct {
    bool oe, mode, stv, neg, pos, pwr_off, le;
} s_cfg;

static inline void IRAM_ATTR cfg_pin(int pin, bool level)
{
    gpio_ll_set_level(&GPIO, (gpio_num_t)pin, level ? 1 : 0);
}

static inline void IRAM_ATTR cfg_bit(bool bit)
{
    cfg_pin(EPD_PIN_CFG_CLK, 0);
    cfg_pin(EPD_PIN_CFG_DATA, bit);
    cfg_pin(EPD_PIN_CFG_CLK, 1);
}

static void IRAM_ATTR cfg_push(void)
{
    cfg_pin(EPD_PIN_CFG_STR, 0);
    cfg_bit(s_cfg.oe);
    cfg_bit(s_cfg.mode);
    cfg_bit(true);              /* scan direction: always forward */
    cfg_bit(s_cfg.stv);
    cfg_bit(s_cfg.neg);
    cfg_bit(s_cfg.pos);
    cfg_bit(s_cfg.pwr_off);
    cfg_bit(s_cfg.le);
    cfg_pin(EPD_PIN_CFG_STR, 1);
}

#define SPV_SET(level)  do { s_cfg.stv = (level); cfg_push(); } while (0)
#define LE_PULSE()      do { s_cfg.le = true; cfg_push();                  \
                             s_cfg.le = false; cfg_push(); } while (0)

/* One CKV pulse: high for high_us, then low for low_us. */
static void ckv_pulse(uint32_t high_us, uint32_t low_us)
{
    gpio_set_level(EPD_PIN_CKV, 1);
    esp_rom_delay_us(high_us);
    gpio_set_level(EPD_PIN_CKV, 0);
    esp_rom_delay_us(low_us);
}
#else
#define SPV_SET(level)  gpio_set_level(EPD_PIN_SPV, (level))
#define LE_PULSE()      do { gpio_set_level(EPD_PIN_LE, 1);                \
                             gpio_set_level(EPD_PIN_LE, 0); } while (0)
#endif

/* Seed the gate driver so the next latched row is row 0. The pulse widths are
 * FastEPD's PaperS3RowControl verbatim; they are panel timing, not style. The
 * epdiy v7 board (EPD_PAR_ROW_START_V7) takes FastEPD's EPDiyV7RowControl
 * instead: the same shape with 10 us on the last two CKV highs. */
#ifdef EPD_PAR_ROW_START_V7
#define ROW_START_TAIL_US 10
#else
#define ROW_START_TAIL_US 18
#endif
#ifdef EPD_PAR_CTRL_HCT4094
/* The 4094 board's frame start (LilyGo's epd_start_frame, with Tactility's
 * long first pulse): MODE up, SPV dropped and raised again while CKV is high,
 * a few pulses to walk the token past the dummy rows, then OE. Leaves CKV
 * high, as the GPIO version does, for write_row()'s first burst. */
static void row_start(void)
{
    s_cfg.mode = true;
    cfg_push();
    ckv_pulse(1, 1);
    SPV_SET(0);
    gpio_set_level(EPD_PIN_CKV, 1);
    esp_rom_delay_us(10);
    SPV_SET(1);
    esp_rom_delay_us(990);
    gpio_set_level(EPD_PIN_CKV, 0);
    esp_rom_delay_us(100);
    for (int i = 0; i < 4; i++) ckv_pulse(1, 1);
    s_cfg.oe = true;
    cfg_push();
    gpio_set_level(EPD_PIN_CKV, 1);
}
#else
static void row_start(void)
{
    gpio_set_level(EPD_PIN_CKV, 1);
    esp_rom_delay_us(7);
    gpio_set_level(EPD_PIN_SPV, 0);
    esp_rom_delay_us(10);
    gpio_set_level(EPD_PIN_CKV, 0);
    gpio_set_level(EPD_PIN_CKV, 1);
    esp_rom_delay_us(8);
    gpio_set_level(EPD_PIN_SPV, 1);
    esp_rom_delay_us(10);
    gpio_set_level(EPD_PIN_CKV, 0);
    gpio_set_level(EPD_PIN_CKV, 1);
    esp_rom_delay_us(ROW_START_TAIL_US);
    gpio_set_level(EPD_PIN_CKV, 0);
    gpio_set_level(EPD_PIN_CKV, 1);
    esp_rom_delay_us(ROW_START_TAIL_US);
    gpio_set_level(EPD_PIN_CKV, 0);
    gpio_set_level(EPD_PIN_CKV, 1);
}
#endif

/* Latch the row just shifted out (LE) and step the gate driver one row (CKV).
 * CKV goes back high in write_row(), just before the next burst. */
static void row_step(void)
{
    gpio_set_level(EPD_PIN_CKV, 0);
    LE_PULSE();
}

/* Shift one prepared line buffer into the source driver. `step` is false only
 * for the first row of a pass, which row_start() has already positioned.
 *
 * Note the one-row pipeline: LE latches the row shifted out LAST time, and the
 * CKV edge that follows selects it, so a row is driven while the next row's
 * data is on the bus. A pass therefore issues EPD_HEIGHT shifts but only
 * EPD_HEIGHT-1 latches, and the final row's data is never latched. That is
 * FastEPD's sequence as written, and the assumption is that row_start()'s four
 * leading CKV pulses put the loop over dummy lines the glass does not show. It
 * is left exactly as ported rather than "fixed" blind -- but if bring-up finds
 * the BOTTOM ROW stale or garbage while the rest of the frame is clean, this
 * is the paragraph to come back to: one extra row_step() after the loop is the
 * experiment. */
/* Spin until the peripheral is done with the previous line. A row is ~6 us, so
 * this normally returns immediately; the 100 ms cap exists because the
 * alternative on a mis-wired first bring-up is an unbounded spin that the task
 * watchdog turns into a silent reboot loop with nothing on the console. */
static void wait_dma(void)
{
    for (int i = 0; i < 100000 && !s_dma_done; i++) esp_rom_delay_us(1);
    if (!s_dma_done) {
        ESP_LOGE(TAG, "row DMA never completed; abandoning the wait");
        s_dma_done = true;
    }
}

static void write_row(const uint8_t *line, bool step)
{
    wait_dma();
    if (step) row_step();
    gpio_set_level(EPD_PIN_CKV, 1);
    s_dma_done = false;
#ifdef EPD_PAR_STH_ON_DC
    /* Command 0 is the STH-high lead-in before the row (see par_port_init). */
    esp_err_t err = esp_lcd_panel_io_tx_color(s_io, 0, line, TX_BYTES);
#else
    esp_err_t err = esp_lcd_panel_io_tx_color(s_io, -1, line, TX_BYTES);
#endif
    if (err != ESP_OK) {
        s_dma_done = true;
        ESP_LOGE(TAG, "row tx: %s", esp_err_to_name(err));
    }
}

#ifdef EPD_PAR_CTRL_HCT4094
/* How long CKV holds the final row, the one no following burst covers. A row
 * burst at 10 MHz is ~26 us; this matches it. */
#ifndef EPD_PAR_LAST_ROW_US
#define EPD_PAR_LAST_ROW_US 30
#endif
#endif

static void pass_end(void)
{
    wait_dma();
#ifdef EPD_PAR_CTRL_HCT4094
    /* Latch and drive the last row too (both reference drivers do; the GPIO
     * path leaves it, see the note above write_row), then LilyGo/Tactility's
     * frame end: SPV down, a few pulses, MODE and OE down. */
    row_step();
    gpio_set_level(EPD_PIN_CKV, 1);
    esp_rom_delay_us(EPD_PAR_LAST_ROW_US);
    gpio_set_level(EPD_PIN_CKV, 0);
    SPV_SET(0);
    for (int i = 0; i < 5; i++) ckv_pulse(1, 1);
    s_cfg.mode = false;
    cfg_push();
    gpio_set_level(EPD_PIN_CKV, 1);
    esp_rom_delay_us(10);
    gpio_set_level(EPD_PIN_CKV, 0);
    s_cfg.oe = false;
    cfg_push();
    for (int i = 0; i < 3; i++) ckv_pulse(1, 1);
#endif
    esp_rom_delay_us(EPD_PAR_PASS_SETTLE_US);
}

/* ------------------------------------------------------------------ */
/* Power                                                              */
/* ------------------------------------------------------------------ */

#ifdef EPD_PAR_POWER_TPS65185
/* Boards whose panel rails come from a TPS65185 PMIC, with its enables behind a
 * PCA9535 I/O expander (the epdiy v7). Ported from FastEPD's EPDiyV7IOInit /
 * EPDiyV7EinkPower. Expander pins 8..15 are its second port: */
#define PCA_ADDR        0x20
#define TPS_ADDR        0x68
#define PCA_OE          (1u << 0)   /* pin 8  */
#define PCA_GMOD        (1u << 1)   /* pin 9  */
#define PCA_PWRUP       (1u << 3)   /* pin 11 */
#define PCA_VCOM_CTRL   (1u << 4)   /* pin 12 */
#define PCA_WAKEUP      (1u << 5)   /* pin 13 */
#define PCA_PWRGOOD     (1u << 6)   /* pin 14, input */
#define TPS_REG_ENABLE  0x01
#define TPS_REG_VCOM1   0x03        /* VCOM1 (low 8 bits), VCOM2 follows */
#define TPS_REG_PG      0x0F
#ifndef EPD_PAR_I2C_HZ
#define EPD_PAR_I2C_HZ  400000
#endif

static io_exp_t s_pca;
static i2c_master_dev_handle_t s_tps;
static uint8_t s_pca_out1;          /* shadow of the expander's port-1 outputs */

static bool i2c_wr(i2c_master_dev_handle_t d, const uint8_t *b, size_t n)
{
    return d && i2c_master_transmit(d, b, n, 50) == ESP_OK;
}

static bool i2c_rd(i2c_master_dev_handle_t d, uint8_t reg, uint8_t *v)
{
    return d && i2c_master_transmit_receive(d, &reg, 1, v, 1, 50) == ESP_OK;
}

static bool pca_set(uint8_t bits, bool on)
{
    s_pca_out1 = on ? (uint8_t)(s_pca_out1 | bits) : (uint8_t)(s_pca_out1 & ~bits);
    return io_exp_write(&s_pca, IO_EXP_REG_OUT1, s_pca_out1);
}

/* Attach the expander and the PMIC, outputs low (PMIC asleep) before the pins
 * become outputs, so nothing is enabled by the expander's power-on default. */
static esp_err_t tps_io_init(void)
{
    i2c_master_bus_handle_t bus;
    esp_err_t err = i2c_bus_get(EPD_PAR_I2C_PORT, EPD_PAR_I2C_SDA, EPD_PAR_I2C_SCL, &bus);
    if (err != ESP_OK) return err;
    if ((err = io_exp_open(&s_pca, EPD_PAR_I2C_PORT, EPD_PAR_I2C_SDA, EPD_PAR_I2C_SCL,
                           PCA_ADDR, EPD_PAR_I2C_HZ)) != ESP_OK) return err;
    i2c_device_config_t dc = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = TPS_ADDR,
        .scl_speed_hz = EPD_PAR_I2C_HZ,
    };
    if ((err = i2c_master_bus_add_device(bus, &dc, &s_tps)) != ESP_OK) return err;
    s_pca_out1 = 0;
    /* cfg 0xC0: 8..13 out, 14..15 in */
    if (!io_exp_write(&s_pca, IO_EXP_REG_OUT1, 0x00) || !io_exp_write(&s_pca, IO_EXP_REG_CFG1, 0xC0)) {
        ESP_LOGE(TAG, "PCA9535 at 0x%02x did not answer", PCA_ADDR);
        return ESP_ERR_NOT_FOUND;
    }
    return ESP_OK;
}

static void power(bool on)
{
    if (on == s_powered) return;
    if (on) {
        gpio_set_level(EPD_PIN_SPV, 1);
        pca_set(PCA_OE, true);
        pca_set(PCA_GMOD, true);
        pca_set(PCA_WAKEUP, true);
        pca_set(PCA_PWRUP, true);
        pca_set(PCA_VCOM_CTRL, true);
        vTaskDelay(pdMS_TO_TICKS(3));
        uint8_t in = 0;
        int waited = 0;
        while (!(io_exp_read(&s_pca, IO_EXP_REG_IN1, &in) && (in & PCA_PWRGOOD)) && waited < 500) {
            vTaskDelay(pdMS_TO_TICKS(1));
            waited++;
        }
        if (!(in & PCA_PWRGOOD)) ESP_LOGE(TAG, "TPS65185 PWRGOOD never rose");

        const uint8_t en[2] = { TPS_REG_ENABLE, 0x3F };   /* all rails on */
        const int vcom = EPD_VCOM_MV / 10;                  /* 10 mV steps */
        const uint8_t vc[3] = { TPS_REG_VCOM1, (uint8_t)vcom, (uint8_t)(vcom >> 8) };
        if (!i2c_wr(s_tps, en, sizeof en) || !i2c_wr(s_tps, vc, sizeof vc))
            ESP_LOGE(TAG, "TPS65185 at 0x%02x did not answer", TPS_ADDR);

        uint8_t pg = 0;
        for (waited = 0; waited < 400 && (pg & 0xFA) != 0xFA; waited++) {
            i2c_rd(s_tps, TPS_REG_PG, &pg);
            vTaskDelay(pdMS_TO_TICKS(1));
        }
        if ((pg & 0xFA) != 0xFA) ESP_LOGE(TAG, "TPS65185 rails not good (PG 0x%02x)", pg);
    } else {
        pca_set(PCA_PWRUP, false);
        pca_set(PCA_VCOM_CTRL, false);
        pca_set(PCA_OE, false);
        pca_set(PCA_GMOD, false);
        gpio_set_level(EPD_PIN_SPV, 0);
        vTaskDelay(pdMS_TO_TICKS(1));
        pca_set(PCA_WAKEUP, false);        /* starts the PMIC's power-down sequence */
    }
    s_powered = on;
}
#elif defined(EPD_PAR_CTRL_HCT4094)
/* Panel supplies on the 4094: LilyGo's epd_poweron / epd_poweroff. */
static void power(bool on)
{
    if (on == s_powered) return;
    if (on) {
        s_cfg.pwr_off = false;
        cfg_push();
        esp_rom_delay_us(100);
        s_cfg.neg = true;                    /* -V first */
        cfg_push();
        esp_rom_delay_us(500);
        s_cfg.pos = true;
        cfg_push();
        esp_rom_delay_us(100);
        SPV_SET(1);
    } else {
        s_cfg.pos = false;                   /* +V first on the way down */
        cfg_push();
        esp_rom_delay_us(10);
        s_cfg.neg = false;
        cfg_push();
        esp_rom_delay_us(100);
        s_cfg.stv = false;
        s_cfg.oe = false;
        s_cfg.mode = false;
        s_cfg.pwr_off = true;
        cfg_push();
    }
    s_powered = on;
}
#else
static void power(bool on)
{
    if (on == s_powered) return;
    if (on) {
        PWR_SET(1);                          /* panel rail (GPIO or PMIC) */
#ifdef EPD_PWR_M5PM1_PIN
        /* An I2C write returns before the rail is up; M5's own bring-up waits
         * 10 ms here before touching the boost. */
        vTaskDelay(pdMS_TO_TICKS(10));
#else
        esp_rom_delay_us(100);
#endif
        gpio_set_level(EPD_PIN_BST_EN, 1);   /* +/-15 V boost */
        esp_rom_delay_us(100);
        gpio_set_level(EPD_PIN_SPV, 1);
    } else {
        gpio_set_level(EPD_PIN_BST_EN, 0);
        vTaskDelay(pdMS_TO_TICKS(1));        /* let the boost bleed down */
        PWR_SET(0);
        esp_rom_delay_us(100);
        gpio_set_level(EPD_PIN_SPV, 0);
    }
    s_powered = on;
}
#endif /* EPD_PAR_POWER_TPS65185 / EPD_PAR_CTRL_HCT4094 */

/* ------------------------------------------------------------------ */
/* Passes                                                             */
/* ------------------------------------------------------------------ */

/* `npasses` is the matrix's own pass count; passes beyond it (up to
 * SHEET_PASSES) are filled with skip codes so the sheet can drive the other
 * half's longer waveform without disturbing this half's finished pixels. */
static void build_code_tables(const uint8_t *matrix, int npasses,
                              uint8_t *hi, uint8_t *lo)
{
    for (int pass = 0; pass < SHEET_PASSES; pass++) {
        for (int i = 0; i < 256; i++) {
            uint8_t left = 0x3, right = 0x3;   /* skip: leave floating */
            if (pass < npasses) {
                left  = matrix[(i >> 4) * npasses + pass];
                right = matrix[(i & 0x0F) * npasses + pass];
            }
            uint8_t pair  = (uint8_t)((left << 2) | right);
            lo[pass * 256 + i] = pair;
            hi[pass * 256 + i] = (uint8_t)(pair << 4);
        }
    }
}

/* `count` passes of one uniform drive code over the whole panel. Both the
 * black/white clear cycle and the final discharge are this. */
static void uniform_passes(uint8_t code, int count)
{
    memset(s_line[0], code, ROW_BYTES);
    for (int k = 0; k < count; k++) {
        row_start();
        for (int y = 0; y < EPD_HEIGHT; y++) write_row(s_line[0], y != 0);
        pass_end();
    }
}

/* The clear cycle the grey matrix is calibrated against: black, white, black,
 * white, then one neutral pass to leave the drivers discharged. */
static void clear_cycle(void)
{
    uniform_passes(CODE_DARKEN,  EPD_PAR_CLEAR_PASSES);
    uniform_passes(CODE_LIGHTEN, EPD_PAR_CLEAR_PASSES);
    uniform_passes(CODE_DARKEN,  EPD_PAR_CLEAR_PASSES);
    uniform_passes(CODE_LIGHTEN, EPD_PAR_CLEAR_PASSES);
    uniform_passes(CODE_NEUTRAL, 1);
}

/* The grey waveform: GRAY_PASSES passes over the 4bpp frame. Each source byte
 * holds two pixels and each output byte four, so eight source bytes make four
 * output bytes -- unrolled by four to keep the pointer arithmetic honest. */
static inline void translate_row(uint8_t *d, const uint8_t *s,
                                 const uint8_t *hi, const uint8_t *lo)
{
    for (int n = 0; n < ROW_BYTES; n += 4) {
        d[n + 0] = (uint8_t)(hi[s[0]] | lo[s[1]]);
        d[n + 1] = (uint8_t)(hi[s[2]] | lo[s[3]]);
        d[n + 2] = (uint8_t)(hi[s[4]] | lo[s[5]]);
        d[n + 3] = (uint8_t)(hi[s[6]] | lo[s[7]]);
        s += 8;
    }
}

static void gray_passes(const uint8_t *fb)
{
    for (int pass = 0; pass < GRAY_PASSES; pass++) {
        const uint8_t *hi = s_code_hi + pass * 256;
        const uint8_t *lo = s_code_lo + pass * 256;
        row_start();
        int slot = 0;
        for (int y = 0; y < EPD_HEIGHT; y++) {
            translate_row(s_line[slot], fb + (size_t)y * SRC_PITCH, hi, lo);
            write_row(s_line[slot], y != 0);
            slot ^= 1;
        }
        pass_end();
    }
}

/* As gray_passes(), but every pixel in a row shares one grey level, so the
 * output row is a single repeated byte. Used by the diagnostics, which would
 * otherwise need a whole 259200-byte scratch frame to say "16 bands". */
static void gray_passes_bands(const uint8_t *level_per_row)
{
    for (int pass = 0; pass < GRAY_PASSES; pass++) {
        const uint8_t *hi = s_code_hi + pass * 256;
        const uint8_t *lo = s_code_lo + pass * 256;
        row_start();
        int slot = 0;
        for (int y = 0; y < EPD_HEIGHT; y++) {
            uint8_t g = (uint8_t)(level_per_row[y] & 0x0F);
            uint8_t src = (uint8_t)((g << 4) | g);
            memset(s_line[slot], (uint8_t)(hi[src] | lo[src]), ROW_BYTES);
            write_row(s_line[slot], y != 0);
            slot ^= 1;
        }
        pass_end();
    }
}

#ifdef EPD_PAR_PARTIAL
/* ------------------------------------------------------------------ */
/* Partial passes: the full-panel scan with everything but a mask      */
/* neutral                                                            */
/* ------------------------------------------------------------------ */

/* The gate driver has no row addressing, only a token walked down one row per
 * CKV, so a partial still scans every row of every pass, exactly as a full
 * update does (FastEPD's partials do the same). What makes it partial is the
 * data: rows outside the changed band carry the all-neutral line, and inside
 * the band every pixel that is not changing is masked to neutral too. Neutral
 * (00) rather than skip (11) because it is what FastEPD sends for unchanged
 * pixels and what every full pass already sends to the off-glass tail.
 *
 * The band is described in output bytes (4 px each): rows y0..y1-1, bytes
 * b0..b1-1, and `rows` holds (y1-y0) x pitch bytes, one per output byte from
 * b0. For a grey partial those bytes are a per-pixel mask (11 = this pixel
 * changes); for a 1-bit partial they are the finished drive codes. */
typedef struct {
    int y0, y1;            /* changed rows, [y0, y1) */
    int b0, b1;            /* changed output bytes, [b0, b1) */
    int pitch;             /* bytes per row of `rows` */
    const uint8_t *rows;
} par_band_t;

/* `count` passes of one drive code, ANDed with the band's bytes, so with a
 * mask band this is the clear cycle confined to the changing pixels, and with
 * code 0xFF and a drive-code band it is the 1-bit partial itself. */
static void band_uniform_passes(const par_band_t *b, uint8_t code, int count)
{
    for (int k = 0; k < count; k++) {
        row_start();
        int slot = 0;
        for (int y = 0; y < EPD_HEIGHT; y++) {
            uint8_t *d = s_line[slot];
            memset(d, CODE_NEUTRAL, ROW_BYTES);
            if (y >= b->y0 && y < b->y1) {
                const uint8_t *m = b->rows + (size_t)(y - b->y0) * b->pitch;
                for (int n = b->b0; n < b->b1; n++)
                    d[n] = (uint8_t)(m[n - b->b0] & code);
            }
            write_row(d, y != 0);
            slot ^= 1;
        }
        pass_end();
    }
}

/* The grey matrix over the band, masked per pixel. The AND is applied to the
 * line just built (FastEPD's 4bpp rect path masks a different buffer from the
 * one it sends, so its rows go out unmasked or mismasked; not copied). Only
 * the band's bytes are translated, which is less CPU per row than a full pass,
 * so the row timing the matrix was tuned at is still set by the DMA. */
static void band_gray_passes(const par_band_t *b, const uint8_t *fb)
{
    for (int pass = 0; pass < GRAY_PASSES; pass++) {
        const uint8_t *hi = s_code_hi + pass * 256;
        const uint8_t *lo = s_code_lo + pass * 256;
        row_start();
        int slot = 0;
        for (int y = 0; y < EPD_HEIGHT; y++) {
            uint8_t *d = s_line[slot];
            memset(d, CODE_NEUTRAL, ROW_BYTES);
            if (y >= b->y0 && y < b->y1) {
                const uint8_t *m = b->rows + (size_t)(y - b->y0) * b->pitch;
                const uint8_t *s = fb + (size_t)y * SRC_PITCH + (size_t)b->b0 * 2;
                for (int n = b->b0; n < b->b1; n++, s += 2)
                    d[n] = (uint8_t)((hi[s[0]] | lo[s[1]]) & m[n - b->b0]);
            }
            write_row(d, y != 0);
            slot ^= 1;
        }
        pass_end();
    }
}
#endif /* EPD_PAR_PARTIAL */

/* ------------------------------------------------------------------ */
/* Selftest sheet: scrambled, lettered ramp bars                       */
/* ------------------------------------------------------------------ */

/* 16 vertical bars, one per grey level, in bit-reversed level order so no two
 * numerically adjacent levels sit next to each other on the glass. Letters
 * A..P (screen position order) sit under each bar on a white strip, so a
 * human can report the ramp as a letter ordering, darkest to lightest. That
 * ordinal report is immune to the photo lighting gradients that bias
 * luminance measurement, and the scramble turns any residual gradient into
 * noise rather than bias. Top half of the sheet is the shipped matrix,
 * bottom half the candidate (when the board defines one). */
#define SHEET_BARS     16
#define SHEET_BAR_W    (EPD_WIDTH / SHEET_BARS)
#define SHEET_STRIP_H  44
#define SHEET_DIV_H    4
#define SHEET_GLYPH_S  4                        /* font8x8 scale: 32 px glyphs */
#define SHEET_GUTTER_W 6                        /* white margin, ordered sheet */
#define SHEET_DWELL_MS 45000                    /* measurement-sheet hold */

static const uint8_t k_sheet_perm[SHEET_BARS] =
    { 0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15 };

static const uint8_t k_sheet_level_order[SHEET_BARS] =
    { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 };

/* Set one 4bpp pixel in a source row (high nibble = left pixel of the pair). */
static void sheet_px(uint8_t *row, int x, uint8_t g)
{
    uint8_t *b = &row[x >> 1];
    if (x & 1) *b = (uint8_t)((*b & 0xF0) | g);
    else       *b = (uint8_t)((*b & 0x0F) | (uint8_t)(g << 4));
}

/* One frame of the sheet. bars_src is the (single) source row every bar row
 * shares; strip_src is SHEET_STRIP_H rows of letter strip, reused for both
 * strips; black_src is the divider row. */
static void gray_passes_sheet(const uint8_t *bars_src, const uint8_t *strip_src,
                              const uint8_t *black_src)
{
    const int ts0 = (EPD_HEIGHT - 2 * SHEET_STRIP_H - SHEET_DIV_H) / 2;
    const int ts1 = ts0 + SHEET_STRIP_H;        /* top strip end / divider   */
    const int dv1 = ts1 + SHEET_DIV_H;          /* divider end / bottom bars */
    const int bs0 = EPD_HEIGHT - SHEET_STRIP_H; /* bottom strip start        */

    for (int pass = 0; pass < SHEET_PASSES; pass++) {
        const uint8_t *hi_a = s_code_hi + pass * 256;
        const uint8_t *lo_a = s_code_lo + pass * 256;
        const uint8_t *hi_b = hi_a, *lo_b = lo_a;
#ifdef EPD_PAR_GRAY_MATRIX_B
        if (s_code_hi_b) {
            hi_b = s_code_hi_b + pass * 256;
            lo_b = s_code_lo_b + pass * 256;
        }
#endif
        row_start();
        int slot = 0;
        for (int y = 0; y < EPD_HEIGHT; y++) {
            const uint8_t *src;
            if      (y < ts0) src = bars_src;
            else if (y < ts1) src = strip_src + (size_t)(y - ts0) * SRC_PITCH;
            else if (y < dv1) src = black_src;
            else if (y < bs0) src = bars_src;
            else              src = strip_src + (size_t)(y - bs0) * SRC_PITCH;
            translate_row(s_line[slot], src,
                          y < dv1 ? hi_a : hi_b, y < dv1 ? lo_a : lo_b);
            write_row(s_line[slot], y != 0);
            slot ^= 1;
        }
        pass_end();
    }
}

/* ------------------------------------------------------------------ */
/* Driver entry points                                                */
/* ------------------------------------------------------------------ */

static esp_err_t par_port_init(void)
{
    if (s_port_inited) return ESP_OK;

    /* Everything except the data bus, CL and SPH -- those belong to the LCD
     * peripheral from esp_lcd_new_panel_io_i80() on. */
    const gpio_config_t io = {
        .pin_bit_mask =
#if defined(EPD_PAR_CTRL_HCT4094)
                        (1ULL << EPD_PIN_CFG_DATA) | (1ULL << EPD_PIN_CFG_CLK) |
                        (1ULL << EPD_PIN_CFG_STR) | (1ULL << EPD_PIN_CKV),
#else
#ifndef EPD_PAR_POWER_TPS65185
#ifdef EPD_PWR_M5PM1_PIN
                        (1ULL << EPD_PIN_BST_EN) |
#else
                        (1ULL << EPD_PIN_PWR) | (1ULL << EPD_PIN_BST_EN) |
#endif
#endif
                        (1ULL << EPD_PIN_SPV) | (1ULL << EPD_PIN_CKV) |
                        (1ULL << EPD_PIN_LE),
#endif
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&io));
#ifdef EPD_PAR_POWER_TPS65185
    esp_err_t perr = tps_io_init();
    if (perr != ESP_OK) {
        ESP_LOGE(TAG, "panel power I/O: %s", esp_err_to_name(perr));
        return perr;
    }
#elif defined(EPD_PAR_CTRL_HCT4094)
    /* Supplies off, everything low except SPV (LilyGo's idle state). */
    s_cfg.oe = s_cfg.mode = s_cfg.neg = s_cfg.pos = s_cfg.le = false;
    s_cfg.stv = true;
    s_cfg.pwr_off = true;
    cfg_push();
#else
    PWR_SET(0);
    gpio_set_level(EPD_PIN_BST_EN, 0);
#endif
#ifndef EPD_PAR_CTRL_HCT4094
    gpio_set_level(EPD_PIN_SPV, 0);
    gpio_set_level(EPD_PIN_LE, 0);
#endif
    gpio_set_level(EPD_PIN_CKV, 0);
    s_powered = false;

    s_line[0] = heap_caps_aligned_alloc(64, TX_BYTES, MALLOC_CAP_DMA);
    s_line[1] = heap_caps_aligned_alloc(64, TX_BYTES, MALLOC_CAP_DMA);
    s_code_hi = malloc((size_t)SHEET_PASSES * 256);
    s_code_lo = malloc((size_t)SHEET_PASSES * 256);
    if (!s_line[0] || !s_line[1] || !s_code_hi || !s_code_lo) {
        ESP_LOGE(TAG, "OOM (line buffers / code tables)");
        free(s_line[0]); free(s_line[1]); free(s_code_hi); free(s_code_lo);
        s_line[0] = s_line[1] = s_code_hi = s_code_lo = NULL;
        return ESP_ERR_NO_MEM;
    }
    memset(s_line[0], 0, TX_BYTES);
    memset(s_line[1], 0, TX_BYTES);

    /* source byte i = pixels (i >> 4, i & 0xF), left pixel first. In an output
     * byte the MSB pair is the leftmost pixel, so the left source pixel's code
     * sits two bits above the right one. */
    build_code_tables(s_matrix, GRAY_PASSES, s_code_hi, s_code_lo);
#ifdef EPD_PAR_GRAY_MATRIX_B
    s_code_hi_b = malloc((size_t)SHEET_PASSES * 256);
    s_code_lo_b = malloc((size_t)SHEET_PASSES * 256);
    if (!s_code_hi_b || !s_code_lo_b) {
        ESP_LOGE(TAG, "OOM (candidate-matrix code tables)");
        free(s_code_hi_b); free(s_code_lo_b);
        s_code_hi_b = s_code_lo_b = NULL;   /* selftest falls back to A only */
    } else {
        build_code_tables(s_matrix_b, GRAY_PASSES_B, s_code_hi_b, s_code_lo_b);
    }
#endif

    /* The i80 driver insists on a D/C pin it will never need here, so the
     * board donates an unused GPIO to absorb it (FastEPD does the same). */
    const esp_lcd_i80_bus_config_t bus_cfg = {
#ifdef EPD_PAR_STH_ON_DC
        .dc_gpio_num = EPD_PIN_SPH,
#else
        .dc_gpio_num = EPD_PIN_DC_DUMMY,
#endif
        .wr_gpio_num = EPD_PIN_CL,
        .clk_src = LCD_CLK_SRC_PLL160M,
        .data_gpio_nums = EPD_PAR_DATA_PINS,
        .bus_width = EPD_PAR_BUS_WIDTH,
        .max_transfer_bytes = TX_BYTES,
        .dma_burst_size = 32,
    };
    ESP_ERROR_CHECK(esp_lcd_new_i80_bus(&bus_cfg, &s_bus));

#ifdef EPD_PAR_STH_ON_DC
    /* STH on the D/C line, as LilyGo and Tactility drive this board: low when
     * idle, high through the command phase, low again for the row. The phase
     * is two bus cycles, not ten: lcd_cmd_bits = 10 on an 8-bit bus rounds up
     * to two bytes, so the "command" (0, see write_row) goes out as two
     * clocks of CL with STH high. */
    const esp_lcd_panel_io_i80_config_t io_cfg = {
        .cs_gpio_num = -1,
        .pclk_hz = EPD_PAR_PCLK_HZ,
        .trans_queue_depth = 4,
        .on_color_trans_done = on_tx_done,
        .lcd_cmd_bits = 10,
        .lcd_param_bits = 0,
        .dc_levels = { .dc_idle_level = 0, .dc_cmd_level = 1,
                       .dc_dummy_level = 0, .dc_data_level = 0 },
    };
#else
    const esp_lcd_panel_io_i80_config_t io_cfg = {
        .cs_gpio_num = EPD_PIN_SPH,      /* SPH is the row's start/enable */
        .pclk_hz = EPD_PAR_PCLK_HZ,
        .trans_queue_depth = 4,
        .on_color_trans_done = on_tx_done,
        .lcd_cmd_bits = 0,
        .lcd_param_bits = 0,
        .dc_levels = { .dc_idle_level = 0, .dc_cmd_level = 0,
                       .dc_dummy_level = 0, .dc_data_level = 1 },
    };
#endif
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_i80(s_bus, &io_cfg, &s_io));

    s_dma_done = true;
    s_port_inited = true;
    ESP_LOGI(TAG, "%dx%d 4bpp, %d grey passes, %d MHz bus",
             EPD_WIDTH, EPD_HEIGHT, GRAY_PASSES, EPD_PAR_PCLK_HZ / 1000000);
    return ESP_OK;
}

/* No init sequence to send -- there is no controller to send one to. Raising
 * the rails IS the init; sleep() drops them again. */
static void par_init(void)
{
    power(true);
}

/* End of an update. On a partial-capable board the rails come down here rather
 * than waiting for sleep(): the overlay path follows a partial, and its own
 * full-quality repaints, with nothing that calls sleep(), and an always-on
 * panel ticking a clock would otherwise hold the TPS65185's +/-15 V and VCOM
 * on the glass between ticks. Without EPD_PAR_PARTIAL every caller of a full
 * paint calls sleep() straight after, so nothing changes there. */
static void update_done(void)
{
#ifdef EPD_PAR_PARTIAL
    power(false);
#endif
}

#ifdef EPD_PAR_PARTIAL
/* The glass copy, allocated on first use. NULL (out of PSRAM) only costs the
 * partials: every one then falls back to a full paint. */
static uint8_t *glass_buf(void)
{
    if (!s_glass) {
        s_glass = heap_caps_malloc(EPD_BUF_BYTES, MALLOC_CAP_SPIRAM);
        if (!s_glass) ESP_LOGW(TAG, "no PSRAM for the glass copy; partials "
                                    "will repaint the whole panel");
    }
    return s_glass;
}
#endif

static void par_display(const uint8_t *image)
{
    power(true);
    clear_cycle();
    gray_passes(image);
    uniform_passes(CODE_NEUTRAL, 1);   /* leave the drivers discharged */
#ifdef EPD_PAR_PARTIAL
    uint8_t *g = glass_buf();
    if (g) memcpy(g, image, EPD_BUF_BYTES);
    s_glass_valid = g != NULL;
#endif
    update_done();
    ESP_LOGI(TAG, "refresh done");
}

/* Fill the panel with one grey level. Runs the same clear + matrix path as a
 * frame so the level lands where the ramp says it should, rather than being
 * "however white the clear left it". */
static void par_clear(uint8_t color)
{
    uint8_t g = (uint8_t)(color & 0x0F);
    uint8_t rows[EPD_HEIGHT];
    memset(rows, g, sizeof rows);

    power(true);
    clear_cycle();
    gray_passes_bands(rows);
    uniform_passes(CODE_NEUTRAL, 1);
#ifdef EPD_PAR_PARTIAL
    uint8_t *gl = glass_buf();
    if (gl) memset(gl, (g << 4) | g, EPD_BUF_BYTES);
    s_glass_valid = gl != NULL;
#endif
    update_done();
    ESP_LOGI(TAG, "clear to level %u done", g);
}

#ifdef EPD_PAR_PARTIAL
/* ------------------------------------------------------------------ */
/* Partial refresh                                                    */
/* ------------------------------------------------------------------ */

/* 2-bit mask for each pixel of an output byte whose two source bytes differ
 * from the glass's, MSB pair = leftmost pixel as on the bus. */
static inline uint8_t diff_mask(const uint8_t *s, const uint8_t *g)
{
    uint8_t m = 0;
    if ((s[0] ^ g[0]) & 0xF0) m |= 0xC0;
    if ((s[0] ^ g[0]) & 0x0F) m |= 0x30;
    if ((s[1] ^ g[1]) & 0xF0) m |= 0x0C;
    if ((s[1] ^ g[1]) & 0x0F) m |= 0x03;
    return m;
}

/* 1-bit target of a pixel for DU/A2: black below the middle of the ramp,
 * white from it up. */
static inline uint8_t bw_level(uint8_t level) { return level < 8 ? 0x0 : 0xF; }

/* Darken/lighten codes for the four pixels of an output byte under a 1-bit
 * partial, and the glass's new levels for them. A pixel already at its 1-bit
 * target is left neutral: driving a black pixel darker every tick only builds
 * up charge on it. */
static inline uint8_t bw_codes(const uint8_t *s, uint8_t *g)
{
    uint8_t codes = 0;
    for (int p = 0; p < 4; p++) {
        int byte = p >> 1, shift = (p & 1) ? 0 : 4;
        uint8_t want = bw_level((uint8_t)((s[byte] >> shift) & 0x0F));
        uint8_t have = (uint8_t)((g[byte] >> shift) & 0x0F);
        if (want == have) continue;
        codes |= (uint8_t)((want ? 0x2 : 0x1) << (6 - 2 * p));
        g[byte] = (uint8_t)((g[byte] & ~(0x0F << shift)) | (want << shift));
    }
    return codes;
}

/* Repaint the rect x,y,w,h of `image` without touching the rest of the panel.
 *
 * Grey (GC16/GRAY): every changing pixel gets the full update to itself: the
 * four-phase clear, so it starts from white as the matrix assumes, then the
 * matrix, so it lands on the same tone a full paint would give it. The rest of
 * the panel, unchanged pixels inside the rect included, sees neutral
 * throughout and does not flash. It costs as many passes as a full update (the
 * scan cannot skip rows), so it buys no time, only a still panel around the
 * change.
 *
 * Fast (DU/A2): 1-bit, EPD_PAR_PARTIAL_PASSES of darken or lighten on the
 * changing pixels only, no clear. Greys collapse to black or white, and the
 * glass copy records what was actually drawn, so the next grey partial or
 * full paint corrects them.
 *
 * Two speed-ups are worth trying on glass, and only there, since both change
 * what the matrix was tuned against: a two-phase (black, white) clear for the
 * grey partial, as FastEPD's CLEAR_FAST does; and latching the neutral rows
 * outside the band without a new DMA burst for each, which would shorten every
 * pass by the time those rows take to shift. */
static void par_partial(const uint8_t *image, int x, int y, int w, int h,
                        epd_refresh_t mode)
{
    if (!s_glass_valid || !s_glass) {
        ESP_LOGI(TAG, "partial with no copy of the glass: full refresh");
        par_display(image);
        return;
    }
    /* Clip, then widen x to whole output bytes (4 px). */
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > EPD_WIDTH)  w = EPD_WIDTH - x;
    if (y + h > EPD_HEIGHT) h = EPD_HEIGHT - y;
    if (w <= 0 || h <= 0) return;
    const int b0 = x / 4, b1 = (x + w + 3) / 4;
    const int pitch = b1 - b0;
    const bool fast = mode == EPD_RF_A2 || mode == EPD_RF_DU;

    int64_t t0 = esp_timer_get_time();
    uint8_t *rows = heap_caps_malloc((size_t)pitch * h, MALLOC_CAP_SPIRAM);
    if (!rows) {
        ESP_LOGW(TAG, "no PSRAM for a %dx%d partial: full refresh", w, h);
        par_display(image);
        return;
    }

    /* Diff against the glass and shrink the band to the rows that change.
     * Columns are left at the rect's width: trimming them saves nothing,
     * since a pass costs the same whatever the row holds. For a 1-bit
     * partial the glass copy takes its new levels here, as the codes are
     * built. */
    int cy0 = h, cy1 = -1;
    for (int r = 0; r < h; r++) {
        const size_t off = (size_t)(y + r) * SRC_PITCH + (size_t)b0 * 2;
        const uint8_t *s = image + off;
        uint8_t *g = s_glass + off;
        uint8_t *m = rows + (size_t)r * pitch;
        uint8_t any = 0;
        for (int n = 0; n < pitch; n++, s += 2, g += 2) {
            m[n] = fast ? bw_codes(s, g) : diff_mask(s, g);
            any |= m[n];
        }
        if (any) {
            if (r < cy0) cy0 = r;
            cy1 = r;
        }
    }
    if (cy1 < 0) {
        free(rows);
        ESP_LOGI(TAG, "partial %d,%d %dx%d: nothing changed", x, y, w, h);
        return;
    }
#ifdef EPD_PAR_PARTIAL_WHOLE_RECT
    /* Every row and every pixel of the rect is driven, whatever the diff
     * found, so the mask is all ones over the whole rect: the diff above
     * only decides whether there is anything to do at all. A 1-bit partial
     * keeps its codes, which already say what each pixel needs. */
    if (!fast) { cy0 = 0; cy1 = h - 1; memset(rows, 0xFF, (size_t)pitch * h); }
#endif

    const par_band_t band = {
        .y0 = y + cy0, .y1 = y + cy1 + 1,
        .b0 = b0, .b1 = b1, .pitch = pitch,
        .rows = rows + (size_t)cy0 * pitch,
    };
    power(true);
    if (fast) {
        band_uniform_passes(&band, 0xFF, EPD_PAR_PARTIAL_PASSES);
    } else {
        band_uniform_passes(&band, CODE_DARKEN,  EPD_PAR_CLEAR_PASSES);
        band_uniform_passes(&band, CODE_LIGHTEN, EPD_PAR_CLEAR_PASSES);
        band_uniform_passes(&band, CODE_DARKEN,  EPD_PAR_CLEAR_PASSES);
        band_uniform_passes(&band, CODE_LIGHTEN, EPD_PAR_CLEAR_PASSES);
        band_uniform_passes(&band, CODE_NEUTRAL, 1);
        band_gray_passes(&band, image);
        /* The changed pixels now show the image; the unchanged ones already
         * did, so the whole rect's rows can be copied across. */
        for (int r = cy0; r <= cy1; r++) {
            const size_t off = (size_t)(y + r) * SRC_PITCH + (size_t)b0 * 2;
            memcpy(s_glass + off, image + off, (size_t)pitch * 2);
        }
    }
    uniform_passes(CODE_NEUTRAL, 1);   /* leave the drivers discharged */
    update_done();
    free(rows);
    ESP_LOGI(TAG, "%s partial %d,%d %dx%d (changed rows %d..%d%s) in %lld ms",
             fast ? "1-bit" : "grey", x, y, w, h, band.y0, band.y1 - 1,
#ifdef EPD_PAR_PARTIAL_WHOLE_RECT
             fast ? "" : ", whole rect driven",
#else
             "",
#endif
             (esp_timer_get_time() - t0) / 1000);
}

static void par_display_partial(const uint8_t *image, int x, int y, int w,
                                int h, bool fast)
{
    par_partial(image, x, y, w, h, fast ? EPD_RF_DU : EPD_RF_GC16);
}

/* Rect-only whenever the glass copy is valid, in every mode: the grey partial
 * is as rect-bound as the fast one. Without it the partial repaints the whole
 * panel from `image`, which a scratch buffer must not be (#43). */
static bool par_partial_rect_safe(epd_refresh_t mode)
{
    (void)mode;
    return s_glass_valid && s_glass;
}
#endif /* EPD_PAR_PARTIAL */

/* Build one sheet's shared bar row and letter strip. order[] is the grey
 * level painted at each of the 16 bar positions, letters[] the glyph printed
 * beneath each. With gutters, a white margin flanks every bar so each tone is
 * judged against white instead of against its neighbour. */
static void sheet_build(uint8_t *bars_src, uint8_t *strip,
                        const uint8_t *order, const char *letters,
                        bool gutters)
{
    for (int x = 0; x < EPD_WIDTH; x++) {
        int in = x % SHEET_BAR_W;
        bool gap = gutters && (in < SHEET_GUTTER_W ||
                               in >= SHEET_BAR_W - SHEET_GUTTER_W);
        sheet_px(bars_src, x, gap ? EPD_COL_WHITE : order[x / SHEET_BAR_W]);
    }
    memset(strip, 0xFF, (size_t)SHEET_STRIP_H * SRC_PITCH);  /* white strip */

    const int gx0 = (SHEET_BAR_W - 8 * SHEET_GLYPH_S) / 2;
    const int gy0 = (SHEET_STRIP_H - 8 * SHEET_GLYPH_S) / 2;
    for (int pos = 0; pos < SHEET_BARS; pos++) {
        const char *g = font8x8_basic[(unsigned char)letters[pos]];
        for (int row = 0; row < 8; row++)       /* LSB = leftmost */
            for (int col = 0; col < 8; col++) {
                if (!((g[row] >> col) & 1)) continue;
                for (int dy = 0; dy < SHEET_GLYPH_S; dy++) {
                    uint8_t *r = strip +
                        (size_t)(gy0 + row * SHEET_GLYPH_S + dy) * SRC_PITCH;
                    for (int dx = 0; dx < SHEET_GLYPH_S; dx++)
                        sheet_px(r, pos * SHEET_BAR_W + gx0 +
                                    col * SHEET_GLYPH_S + dx, 0);
                }
            }
    }
}

static void sheet_paint(const uint8_t *bars_src, const uint8_t *strip,
                        const uint8_t *black_src)
{
    power(true);
    clear_cycle();
    gray_passes_sheet(bars_src, strip, black_src);
    uniform_passes(CODE_NEUTRAL, 1);
}

/* Diagnostic, two frames. First the scrambled, lettered ramp sheet (see
 * gray_passes_sheet): if the matrix is tuned for this glass, sorting the
 * bars darkest to lightest reads out the letter sequence logged below, and
 * any deviation names the exact levels to retune, with no photometry
 * involved. Then, after a dwell, the same bars in level order with white
 * gutters, which is the "does it look finished" view (#21): a monotone
 * ramp is easy to see there but useless for measurement, which is why it
 * comes second and the scramble exists at all. Each ordered bar keeps the
 * letter naming its level on the scrambled sheet, so "bar J" is level 9 on
 * both, and the ordered strip therefore spells the ideal answer. */
static void par_show_color_bars(void)
{
    uint8_t bars_src[SRC_PITCH];
    uint8_t black_src[SRC_PITCH];
    uint8_t *strip = malloc((size_t)SHEET_STRIP_H * SRC_PITCH);

#ifdef EPD_PAR_PARTIAL
    s_glass_valid = false;   /* a sheet is not a frame the copy could hold */
#endif
    if (!strip) {                       /* fall back to the plain ramp */
        uint8_t rows[EPD_HEIGHT];
        const int band = EPD_HEIGHT / 16;
        for (int y = 0; y < EPD_HEIGHT; y++) {
            int g = y / band;
            rows[y] = (uint8_t)(g > 15 ? 15 : g);
        }
        power(true);
        clear_cycle();
        gray_passes_bands(rows);
        uniform_passes(CODE_NEUTRAL, 1);
        ESP_LOGI(TAG, "grey ramp done (no RAM for the lettered sheet)");
        return;
    }

    memset(black_src, 0x00, sizeof black_src);          /* level 0 divider */

    sheet_build(bars_src, strip, k_sheet_perm, "ABCDEFGHIJKLMNOP", false);
    sheet_paint(bars_src, strip, black_src);
    ESP_LOGI(TAG, "scrambled sheet up: bars A..P left to right = levels "
                  "0,8,4,12,2,10,6,14,1,9,5,13,3,11,7,15");
    ESP_LOGI(TAG, "a perfect ramp sorts darkest->lightest as "
                  "A I E M C K G O B J F N D L H P"
#ifdef EPD_PAR_GRAY_MATRIX_B
                  " (top half = shipped matrix, bottom half = candidate)"
#endif
                  );
    ESP_LOGI(TAG, "ordered sheet follows in %d s", SHEET_DWELL_MS / 1000);

    power(false);                       /* rails down across the dwell */
    vTaskDelay(pdMS_TO_TICKS(SHEET_DWELL_MS));

    sheet_build(bars_src, strip, k_sheet_level_order, "AIEMCKGOBJFNDLHP",
                true);
    sheet_paint(bars_src, strip, black_src);
    free(strip);

    ESP_LOGI(TAG, "ordered sheet done: levels 0..15 left to right, white "
                  "gutters; a tuned ramp darkens strictly right to left");
}

static void par_show_palette_sweep(void) { par_show_color_bars(); }

static void par_sleep(void)
{
    power(false);
}

/* ---------- exported vtable ---------- */

const epd_driver_t parallel_epd_gray_driver = {
    .info = {
        .name      = EPD_PAR_PANEL_NAME,
        .width     = EPD_WIDTH,
        .height    = EPD_HEIGHT,
        .bpp       = 4,
        .buf_bytes = EPD_BUF_BYTES,
        .grayscale = true,     /* 16 true grey levels: duotone is renderable */
    },
    .port_init          = par_port_init,
    .init               = par_init,
    .clear              = par_clear,
    .display            = par_display,
    .show_color_bars    = par_show_color_bars,
    .show_palette_sweep = par_show_palette_sweep,
    .sleep              = par_sleep,
    /* Partial refresh only where the board opts in (EPD_PAR_PARTIAL): it
     * needs the glass copy in PSRAM, and how a masked pass looks on a given
     * glass cannot be judged from a photo of a static frame. Elsewhere these
     * stay NULL, so overlay and touch v3 stay unadvertised rather than
     * half-working. */
#ifdef EPD_PAR_PARTIAL
    .display_partial      = par_display_partial,
    .display_partial_mode = par_partial,
    .partial_rect_safe    = par_partial_rect_safe,
#endif
};

#endif /* PANEL_DRIVER_PARALLEL_EPD_GRAY */
