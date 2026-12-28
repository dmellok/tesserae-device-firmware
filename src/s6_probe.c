/*
 * s6_probe.c: bench probe for the experimental Spectra 6 waveform path.
 *
 * EXPERIMENTAL, USE AT YOUR OWN RISK. A custom waveform can permanently
 * damage an e-paper panel and voids its warranty.
 *
 * Two builds:
 *   -DEPD_S6_LUT_PROBE              read only. Reads the controller's
 *       temperature register and the waveform table it loaded at reset, and
 *       prints what it found. Nothing is uploaded, nothing is painted.
 *   + -DEPD_S6_LUT_PROBE_PAINT      after a good read, also paints, ONE stage
 *       per boot (press RESET for the next; the stage is kept in NVS):
 *         0. stock colour bars, the baseline;
 *         1. stock waveform, left half sent as pixel code 4 (does the stock
 *            table hold a code it has no waveform for?);
 *         2. colour bars through a byte-true copy of the stock table in custom
 *            mode (must look and time like a stock refresh: the acceptance
 *            test for the upload path);
 *         3. bars with the blue slot emptied, over a white panel (the blue
 *            band must stay white: proof the register table, not the OTP one,
 *            drove the refresh);
 *       then stock bars again. Two custom refreshes in total, both built from
 *       this panel's own table and both through the on-device gate.
 *
 * The method is from "E-paper LUT research" by Jonas Niesner
 * (https://github.com/jonasniesner/epaper-lut-research, docs/reproduce.md A).
 *
 * The hex dump is your panel's stock waveform. Keep it local: do not post it
 * in an issue or publish it.
 */
#include "app_config.h"

#if defined(EPD_S6_LUT_PROBE) && defined(EPD_S6_WAVEFORM)

#include "s6_probe.h"

#include <stdio.h>
#include <string.h>

#include "nvs.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "epd_driver.h"
#include "panel/drivers/spectra6_spi_single.h"
#include "s6_lut.h"

static const char *TAG = "s6_probe";

static void halt(const char *why)
{
    ESP_LOGW(TAG, "%s. Halting; press RESET to repeat.", why);
    while (1) vTaskDelay(pdMS_TO_TICKS(1000));
}

static void dump_hex(const uint8_t *b, size_t n)
{
    char line[3 * 32 + 1];
    for (size_t off = 0; off < n; off += 32) {
        size_t take = (n - off) > 32 ? 32 : (n - off);
        for (size_t i = 0; i < take; i++) snprintf(line + 3 * i, 4, "%02x ", b[off + i]);
        ESP_LOGW(TAG, "%04u: %s", (unsigned)off, line);
    }
}

#ifdef EPD_S6_LUT_PROBE_PAINT
static const uint8_t BAR_PALETTE[] = {
    EPD_COL_BLACK, EPD_COL_WHITE, EPD_COL_YELLOW,
    EPD_COL_RED,   EPD_COL_BLUE,  EPD_COL_GREEN,
};
#define BANDS ((int)sizeof BAR_PALETTE)

/* Six horizontal bands, the palette rotated by `shift` so a second paint
 * changes every band. hold_left: the left half of every row carries pixel
 * code 4 instead, a code this panel's stock table has no waveform for. */
static void fill_bars(uint8_t *fb, int shift, bool hold_left)
{
    const size_t stride = EPD_WIDTH / 2;
    for (int y = 0; y < EPD_HEIGHT; y++) {
        int b = y / (EPD_HEIGHT / BANDS);
        if (b >= BANDS) b = BANDS - 1;
        const uint8_t c = BAR_PALETTE[(b + shift) % BANDS];
        uint8_t *row = fb + (size_t)y * stride;
        memset(row, (c << 4) | c, stride);
        if (hold_left) memset(row, 0x44, stride / 2);
    }
}

/* The probe runs ONE stage per boot and remembers which in NVS, so the
 * result of each stage stays on the glass until the board is reset. */
static int stage_load(void)
{
    nvs_handle_t h;
    int32_t v = 0;
    if (nvs_open("s6probe", NVS_READONLY, &h) == ESP_OK) {
        nvs_get_i32(h, "stage", &v);
        nvs_close(h);
    }
    return (int)v;
}

static void stage_store(int v)
{
    nvs_handle_t h;
    if (nvs_open("s6probe", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_i32(h, "stage", v);
    nvs_commit(h);
    nvs_close(h);
}

static void stage_done(int next, const char *what)
{
    stage_store(next);
    ESP_LOGW(TAG, "STAGE DONE: %s", what);
    halt("press RESET for the next stage");
}

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }

static void stock_paint(const uint8_t *fb, const char *label)
{
    const int64_t t0 = now_ms();
    epd_init();
    epd_display(fb);
    epd_sleep();
    ESP_LOGW(TAG, "%s: stock paint took %lld ms (init + data + refresh)", label,
             (long long)(now_ms() - t0));
}
#endif

#ifdef EPD_S6_LUT_PROBE_COUNTER
/* ---- counter demo: sub-second two-state updates ----
 *
 * The "home / mark" pair from "E-paper LUT research" by Jonas Niesner
 * (docs/partial-modes.md): HOME = K, a short rest, S (lands pale yellow);
 * MARK = S then K (lands dark navy). Strong rails only, each track balanced,
 * no LUTC, so VCOM stays still and code 4 (an empty slot) holds. A pixel is
 * driven only on the update where it changes state. The table is built here
 * from those few numbers; the frame counts are his 16/6/16 and 10/10 scaled
 * by 23.46 / 20.18 because this board runs a faster frame clock than the
 * panel he tuned them on, which keeps each pulse the same length in time.
 *
 * Lean cycle, as the research recommends for partials: the controller is
 * initialised once and not reset between updates; every update still ends
 * with a power-off. The run is bounded and ends on a stock refresh. */
#define COUNTER_LAST   30
#define GLYPH_SCALE    24
#define GLYPH_W        (5 * GLYPH_SCALE)
#define GLYPH_H        (7 * GLYPH_SCALE)
#define GLYPH_GAP      GLYPH_SCALE
#define STATE_STRIDE   (EPD_WIDTH / 8)
#define STATE_BYTES    ((size_t)STATE_STRIDE * EPD_HEIGHT)

/* 5x7 digits, one byte per row, bit 4 = leftmost column. */
static const uint8_t DIGIT_5X7[10][7] = {
    {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}, {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E},
    {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}, {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E},
    {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}, {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E},
    {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}, {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08},
    {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}, {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C},
};

/* Draw `value` as four digits into a 1-bit state map (1 = mark). */
static void counter_draw(uint8_t *state, int value)
{
    memset(state, 0, STATE_BYTES);
    const int total_w = 4 * GLYPH_W + 3 * GLYPH_GAP;
    const int x0 = (EPD_WIDTH - total_w) / 2, y0 = (EPD_HEIGHT - GLYPH_H) / 2;
    int div = 1000;
    for (int d = 0; d < 4; d++, div /= 10) {
        const uint8_t *g = DIGIT_5X7[(value / div) % 10];
        const int gx = x0 + d * (GLYPH_W + GLYPH_GAP);
        for (int y = 0; y < GLYPH_H; y++) {
            const uint8_t bits = g[y / GLYPH_SCALE];
            for (int x = 0; x < GLYPH_W; x++) {
                if (!(bits & (0x10 >> (x / GLYPH_SCALE)))) continue;
                const int px = gx + x, py = y0 + y;
                state[(size_t)py * STATE_STRIDE + px / 8] |= (uint8_t)(0x80 >> (px % 8));
            }
        }
    }
}

/* Frame for one update: code 4 (hold) everywhere, except pixels whose state
 * changed, which get MARK (5) or HOME (1). Returns how many changed. */
static uint32_t counter_frame(uint8_t *fb, const uint8_t *was, const uint8_t *now)
{
    uint32_t changed = 0;
    memset(fb, 0x44, EPD_BUF_BYTES);
    for (int y = 0; y < EPD_HEIGHT; y++) {
        for (int xb = 0; xb < STATE_STRIDE; xb++) {
            const size_t i = (size_t)y * STATE_STRIDE + xb;
            const uint8_t diff = was[i] ^ now[i];
            if (!diff) continue;
            for (int bit = 0; bit < 8; bit++) {
                if (!(diff & (0x80 >> bit))) continue;
                const int px = xb * 8 + bit;
                const uint8_t code = (now[i] & (0x80 >> bit)) ? 5 : 1;
                uint8_t *b = fb + (size_t)y * (EPD_WIDTH / 2) + px / 2;
                *b = (px & 1) ? (uint8_t)((*b & 0xF0) | code) : (uint8_t)((*b & 0x0F) | (code << 4));
                changed++;
            }
        }
    }
    return changed;
}

static void counter_demo(const uint8_t *stock, const s6s_wf_regs_t *regs, s6_gate_params_t *gate)
{
    static uint8_t table[S6_LUT_BYTES];
    s6_lut_blank(table, stock);                     /* header bytes only */
    s6_lut_put_row(table, 1 + 1, 0, S6_LV_K, 19);   /* HOME, also the border */
    s6_lut_put_row(table, 1 + 1, 1, S6_LV_0, 7);
    s6_lut_put_row(table, 1 + 1, 2, S6_LV_S, 19);
    s6_lut_put_row(table, 1 + 5, 0, S6_LV_S, 12);   /* MARK */
    s6_lut_put_row(table, 1 + 5, 1, S6_LV_K, 12);

    uint8_t *fb  = heap_caps_malloc(EPD_BUF_BYTES, TESSERAE_FB_CAPS);
    uint8_t *was = heap_caps_calloc(1, STATE_BYTES, TESSERAE_FB_CAPS);
    uint8_t *now = heap_caps_calloc(1, STATE_BYTES, TESSERAE_FB_CAPS);
    if (!fb || !was || !now) halt("no memory for the counter demo");

    /* Known start: a stock refresh to white. */
    epd_init();
    epd_clear(EPD_COL_WHITE);
    epd_sleep();
    ESP_LOGW(TAG, "counter: stock clear done; switching to the two-state table (%u frames)",
             (unsigned)s6_lut_refresh_frames(table));

    /* One init for the whole run (lean cycle). First update: every pixel HOME. */
    epd_init();
    uint32_t busy_ms = 0;
    s6_gate_t g = S6_GATE_OK;
    memset(fb, 0x11, EPD_BUF_BYTES);
    s6s_wf_result_t r = s6s_wf_display(table, regs, gate, fb, &g, &busy_ms);
    ESP_LOGW(TAG, "counter: all HOME: result %d, gate %s, BUSY %u ms", (int)r, s6_gate_name(g),
             (unsigned)busy_ms);

    for (int n = 0; r == S6S_WF_OK && n <= COUNTER_LAST; n++) {
        counter_draw(now, n);
        const uint32_t changed = counter_frame(fb, was, now);
        const int64_t t0 = now_ms();
        r = s6s_wf_display(table, regs, gate, fb, &g, &busy_ms);
        ESP_LOGW(TAG, "counter %04d: result %d, %u px changed, BUSY %u ms, update %lld ms",
                 n, (int)r, (unsigned)changed, (unsigned)busy_ms, (long long)(now_ms() - t0));
        memcpy(was, now, STATE_BYTES);
        vTaskDelay(pdMS_TO_TICKS(700));
    }
    epd_sleep();
    ESP_LOGW(TAG, "COUNTER DONE (result %d). Holding the last count for 30 s, then a stock "
                  "refresh.", (int)r);
    vTaskDelay(pdMS_TO_TICKS(30000));

    fill_bars(fb, 0, false);
    stock_paint(fb, "final stock bars");
    halt("counter demo done; the panel is on a stock refresh");
}
#endif /* EPD_S6_LUT_PROBE_COUNTER */

void s6_probe_run(void)
{
    ESP_LOGW(TAG, "EXPERIMENTAL waveform probe. Custom waveforms can permanently "
                  "damage the panel; use at your own risk.");
    ESP_ERROR_CHECK(epd_port_init());
    epd_init();

    uint8_t temp[2] = {0};
    const bool temp_ok = s6s_wf_read_temp_raw(temp);
    ESP_LOGW(TAG, "temperature register (0x40): %s raw %02x %02x",
             temp_ok ? "read" : "READ FAILED", temp[0], temp[1]);

    static uint8_t raw[S6S_WF_READ_BYTES];
    const int off = s6s_wf_read_stock(raw);
    ESP_LOGW(TAG, "register 0xA1, %u bytes (KEEP LOCAL: this is the panel's stock waveform):",
             (unsigned)sizeof raw);
    dump_hex(raw, sizeof raw);
    epd_sleep();

    if (off < 0) {
        ESP_LOGE(TAG, "no stock-shaped table in the read. All ff or all 00 means the data "
                      "line never turned around; anything else means this controller "
                      "answers 0xA1 differently. Send the first lines of the dump "
                      "(not the whole table) with the report.");
        halt("read-back failed");
    }

    const uint8_t *stock = raw + off;
    uint8_t rails[4];
    uint32_t frames[S6_LUT_BLOCKS];
    s6_lut_header_rails(stock, rails);
    s6_lut_block_frames(stock, frames);
    ESP_LOGW(TAG, "stock table found at offset %d", off);
    ESP_LOGW(TAG, "header %02x %02x %02x %02x %02x %02x %02x %02x",
             stock[0], stock[1], stock[2], stock[3], stock[4], stock[5], stock[6], stock[7]);
    ESP_LOGW(TAG, "weak rails %02x %02x %02x %02x, VCOM code %02x, rate byte %u",
             rails[0], rails[1], rails[2], rails[3],
             s6_lut_header_vcom(stock), s6_lut_header_rate(stock));
    ESP_LOGW(TAG, "frames per block: %u; spare slots 4 and 7: %u and %u",
             (unsigned)frames[0], (unsigned)frames[1 + 4], (unsigned)frames[1 + 7]);

    /* The replica: this table, written with the registers its own header
     * names, inside an envelope that is exactly those values. */
    s6s_wf_regs_t regs = {
        .pwr = {0x3f, 0x00, rails[0], rails[1], rails[2], rails[3]},
        .vdcs = s6_lut_header_vcom(stock),
    };
    s6_gate_params_t gate = {
        .pwr_prefix = {0x3f, 0x00},
        .vdcs_min = regs.vdcs, .vdcs_max = regs.vdcs,
        .cdi = 0x3f,
        .max_frames = 2500,
        .own_stock = stock,
    };
    memcpy(gate.pwr, regs.pwr, sizeof gate.pwr);
    memcpy(gate.rail_min, rails, 4);
    memcpy(gate.rail_max, rails, 4);
    gate.vdcs = regs.vdcs;
    s6_gate_report_t rep;
    const s6_gate_t verdict = s6_lut_gate(stock, &gate, &rep);
    ESP_LOGW(TAG, "gate on the stock table: %s", s6_gate_name(verdict));
    ESP_LOGW(TAG, "charge per slot, 1/1000 S-frame: %d %d %d %d %d %d %d %d",
             (int)rep.q_milli[0], (int)rep.q_milli[1], (int)rep.q_milli[2], (int)rep.q_milli[3],
             (int)rep.q_milli[4], (int)rep.q_milli[5], (int)rep.q_milli[6], (int)rep.q_milli[7]);
    ESP_LOGW(TAG, "replica registers: PWR %02x %02x %02x %02x %02x %02x, VDCS %02x, PLL %02x (board init)",
             regs.pwr[0], regs.pwr[1], regs.pwr[2], regs.pwr[3], regs.pwr[4], regs.pwr[5],
             regs.vdcs, s6s_wf_pll());

#ifndef EPD_S6_LUT_PROBE_PAINT
    halt("read-only probe done; nothing was uploaded or painted");
#else
    if (verdict != S6_GATE_OK) halt("the stock table did not pass the gate; not painting");
#ifdef EPD_S6_LUT_PROBE_COUNTER
    counter_demo(stock, &regs, &gate);   /* never returns */
#endif

    uint8_t *fb = heap_caps_malloc(EPD_BUF_BYTES, TESSERAE_FB_CAPS);
    if (!fb) halt("no memory for a frame");

    const int stage = stage_load();
    ESP_LOGW(TAG, "paint probe stage %d of 0..4", stage);
    uint32_t busy_ms = 0;
    s6_gate_t g = S6_GATE_OK;
    s6s_wf_result_t r;
    int64_t t0;

    switch (stage) {
    default:
    case 0:
        fill_bars(fb, 0, false);
        stock_paint(fb, "baseline bars");
#ifdef EPD_S6_LUT_PROBE_EXPERIMENT
        stage_done(5, "baseline: six bands, top to bottom black white yellow red blue green");
#else
        stage_done(1, "baseline: six bands, top to bottom black white yellow red blue green");
#endif
        break;

    case 1:   /* Hold codes, stock waveform only: nothing custom is uploaded. */
        fill_bars(fb, 3, true);
        stock_paint(fb, "hold test");
        stage_done(2, "HOLD TEST (stock waveform). Right half: bands now red blue green "
                      "black white yellow. Left half was sent as code 4: if it still shows "
                      "the baseline bands, code 4 holds");
        break;

    case 2:   /* Replica: the panel's own table through the custom path. */
        fill_bars(fb, 0, false);
        stock_paint(fb, "baseline bars");
        fill_bars(fb, 3, false);
        t0 = now_ms();
        epd_init();
        r = s6s_wf_display(stock, &regs, &gate, fb, &g, &busy_ms);
        epd_sleep();
        ESP_LOGW(TAG, "replica: result %d, gate %s, BUSY %u ms, whole paint %lld ms",
                 (int)r, s6_gate_name(g), (unsigned)busy_ms, (long long)(now_ms() - t0));
        if (r != S6S_WF_OK) {
            fill_bars(fb, 0, false);
            stock_paint(fb, "recovery");
            stage_store(0);
            halt("the replica did not complete; repainted with the stock waveform");
        }
        stage_done(3, "REPLICA (custom mode). Whole panel: bands red blue green black white "
                      "yellow, and they should look like a normal refresh");
        break;

    case 3: { /* The same table with the blue slot emptied, over a white panel. */
        epd_init();
        epd_clear(EPD_COL_WHITE);
        epd_sleep();
        static uint8_t noblue[S6_LUT_BYTES];
        memcpy(noblue, stock, S6_LUT_BYTES);
        s6_lut_blank_slot(noblue, EPD_COL_BLUE);
        fill_bars(fb, 0, false);
        t0 = now_ms();
        epd_init();
        r = s6s_wf_display(noblue, &regs, &gate, fb, &g, &busy_ms);
        epd_sleep();
        ESP_LOGW(TAG, "blue slot emptied: result %d, gate %s, BUSY %u ms, whole paint %lld ms",
                 (int)r, s6_gate_name(g), (unsigned)busy_ms, (long long)(now_ms() - t0));
        stage_done(4, "BLUE SLOT EMPTIED (custom mode), over white. Bands black white yellow "
                      "red [blue] green: the blue band should have stayed white. If it is "
                      "blue, the controller ignored the register table");
        break;
    }

    case 5: { /* EXPERIMENT, a table that is NOT a copy of stock: the stock
               * table with row 1 removed from every block. On the E1002 that
               * row is the one phase where the LUTC swings VCOM (330 of 1400
               * frames, charge-neutral in every slot). Without it the refresh
               * is shorter and, if the swing is what disturbed held pixels,
               * the empty slot 4 becomes a real hold. Left half is sent as
               * code 4, right half as new colours, so one refresh answers
               * both questions. */
        static uint8_t trimmed[S6_LUT_BYTES];
        memcpy(trimmed, stock, S6_LUT_BYTES);
        s6_lut_drop_row(trimmed, 1);
        fill_bars(fb, 3, true);
        t0 = now_ms();
        epd_init();
        r = s6s_wf_display(trimmed, &regs, &gate, fb, &g, &busy_ms);
        epd_sleep();
        ESP_LOGW(TAG, "no-VCOM-swing table: result %d, gate %s, %u frames, BUSY %u ms, "
                      "whole paint %lld ms", (int)r, s6_gate_name(g),
                 (unsigned)s6_lut_refresh_frames(trimmed), (unsigned)busy_ms,
                 (long long)(now_ms() - t0));
        stage_done(4, "EXPERIMENT (custom table, VCOM-swing row removed). Right half: "
                      "bands red blue green black white yellow. Left half was sent as "
                      "code 4 and should still show the baseline bands");
        break;
    }

    case 4:
        fill_bars(fb, 0, false);
        stock_paint(fb, "final stock bars");
        stage_done(0, "final: the panel is back on a stock refresh");
        break;
    }
#endif
}

#endif /* EPD_S6_LUT_PROBE && EPD_S6_WAVEFORM */
