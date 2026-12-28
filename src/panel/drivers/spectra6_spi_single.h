/*
 * Family B: Spectra-6 SPI, single-controller, 800x480.
 *
 * Concrete driver for the Seeed reTerminal E1002's 6-colour Spectra panel: one
 * chip-select, one contiguous 4bpp framebuffer (no left/right split). Ported
 * from a confirmed-working ESP-IDF Spectra-6 update transport, which is
 * a direct ESP-IDF SPI path confirmed working on real E1002 hardware -- see the
 * .c for byte-level provenance. Register values are panel-specific; do not edit.
 */
#pragma once

#include "panel/epd_panel.h"

extern const epd_driver_t spectra6_spi_single_driver;

/* ---- EXPERIMENTAL: custom waveform tables (boards with EPD_S6_WAVEFORM) ----
 *
 * A custom waveform can permanently damage the panel. Nothing here runs unless
 * a caller asks for it, and s6s_wf_display() refuses any table that fails the
 * on-device gate (s6_lut.h). The command sequence follows "E-paper LUT
 * research" by Jonas Niesner
 * (https://github.com/jonasniesner/epaper-lut-research, docs/format-s6.md and
 * docs/safety.md): volatile registers only, the table select bit in PSR, and
 * a power-off with its data byte after every refresh. No OTP/MTP program or
 * erase command exists anywhere in this driver. */
#ifdef EPD_S6_WAVEFORM
#include "s6_lut.h"

/* Extra bytes read past the 800 so a read path that leads with a dummy byte
 * or two still contains the whole table (s6_lut_locate finds it). */
#define S6S_WF_READ_BYTES (S6_LUT_BYTES + 16)

/* Controller temperature register (TSC, 0x40), raw, as read. Call after
 * epd_init() and BEFORE any table upload. False when the read failed. */
bool s6s_wf_read_temp_raw(uint8_t out[2]);

/* Read the waveform table the controller loaded at reset (the stock set for
 * the temperature it latched) into `raw`, S6S_WF_READ_BYTES long. Call after
 * epd_init(). Returns the offset of a stock-shaped table inside `raw`, or -1
 * when the read came back as anything else. */
int s6s_wf_read_stock(uint8_t *raw);

typedef struct {
    uint8_t pwr[6];     /* PWR (0x01) */
    uint8_t vdcs;       /* VDCS (0x82) */
} s6s_wf_regs_t;

/* The PLL (0x30) value this board's init writes. A custom table runs at it
 * too, so every pulse keeps the length the stock refresh gives it. */
uint8_t s6s_wf_pll(void);

typedef enum {
    S6S_WF_OK = 0,
    S6S_WF_REFUSED,     /* failed the gate; nothing was sent to the panel */
    S6S_WF_IO,          /* an SPI write failed */
    S6S_WF_TIMEOUT,     /* BUSY never released; the panel was reset */
} s6s_wf_result_t;

/* Paint `image` (EPD_BUF_BYTES, the normal frame layout) with `table` in
 * place of the stock waveform. Call after epd_init(); follow with epd_sleep().
 * `gate` carries the envelope (the registers in it are overwritten from
 * `regs`). *gate_out, when given, receives the gate verdict. *busy_ms
 * receives how long the refresh held BUSY. */
s6s_wf_result_t s6s_wf_display(const uint8_t *table, const s6s_wf_regs_t *regs,
                               s6_gate_params_t *gate, const uint8_t *image,
                               s6_gate_t *gate_out, uint32_t *busy_ms);
#endif /* EPD_S6_WAVEFORM */
