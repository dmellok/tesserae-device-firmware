/*
 * Waveshare 13.3" Spectra E6 (6-color) e-paper driver.
 *
 * Ported from waveshareteam/ESP32-S3-ePaper-13.3E6 (epaper_port.c).
 * The init byte sequence and command set are panel-specific and must
 * stay byte-for-byte exact -- don't "clean them up."
 */
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "esp_err.h"
#include "app_config.h"

/* One-time SPI bus + GPIO setup. Safe to call multiple times. */
esp_err_t epd_port_init(void);

/* Full panel power-up + reset + init sequence. Call after epd_port_init()
 * and before epd_clear()/epd_display(). */
void epd_init(void);

/* Fill the entire panel with a single palette color. */
void epd_clear(uint8_t color);

/* Push a full-frame buffer. `image` must point to EPD_BUF_BYTES bytes
 * (960000) laid out as 1600 rows of 600 packed-nibble bytes -- two
 * pixels per byte, high nibble = even column. The driver routes the
 * first 300 bytes of each row to the left controller (CS_M) and the
 * next 300 to the right (CS_S), so callers just produce a single
 * contiguous buffer. */
void epd_display(const uint8_t *image);

/* Frames that arrive from the server, the relay or the SD caches carry their
 * own length. On an EPD_DUAL_DEPTH board two lengths are valid: EPD_BUF_BYTES
 * (1bpp mono, painted exactly as before) and EPD_GRAY_BUF_BYTES (2bpp, painted
 * through the driver's 4-gray path). Everywhere else only EPD_BUF_BYTES is.
 * epd_display_frame() routes by length; callers validate with
 * epd_frame_bytes_ok() first. */
bool epd_frame_bytes_ok(size_t n);
void epd_display_frame(const uint8_t *image, size_t n);
/* True when this firmware can paint 4-level grey frames as well as mono, so
 * the server may choose either per device (advertised as "gamuts"). */
bool epd_supports_gray(void);

/* Paint the 6 panel colours as horizontal bands, top to bottom in palette
 * order (black, white, yellow, red, blue, green). The user-facing splash
 * -- if every band shows the expected ink, the panel + driver + LUT are
 * all healthy. Note: on a brand-new panel the very first refresh can show
 * ghosting from the shipping state; press RESET to refresh again. */
void epd_show_color_bars(void);

/* Diagnostic: paint all 8 possible nibble values (0x0..0x7) as 8 bands.
 * Useful when colours look wrong -- the output tells you the true
 * nibble->colour LUT of a specific panel batch, which can drift from the
 * vendor reference. Not called in production; wire it in temporarily if
 * epd_show_color_bars renders unexpected colours. */
void epd_show_palette_sweep(void);

/* Send DEEP_SLEEP command and drop the panel power rail. After this,
 * epd_init() must be called again before the next refresh. */
void epd_sleep(void);

/* Partial refresh (overlay feature): repaint only x,y,w,h from a full
 * framebuffer, with a fast low-fidelity waveform (fast=true) or full
 * quality. No-op on drivers without support -- check epd_supports_partial().
 */
#include <stdbool.h>
#include "panel/epd_panel.h"   /* epd_refresh_t */
bool epd_supports_partial(void);
void epd_display_partial(const uint8_t *image, int x, int y, int w, int h,
                         bool fast);

/* As above, with an explicit waveform (epd_refresh_t). Falls back to the
 * fast/quality bool on drivers that offer no choice. Touch v3's feedback path
 * uses EPD_RF_A2, where latency is what the user feels. */
void epd_display_partial_mode(const uint8_t *image, int x, int y, int w, int h,
                              epd_refresh_t mode);

/* True when epd_display_partial_mode(mode) would refresh only the rect right
 * now rather than repaint the whole frame (epd_panel.h partial_rect_safe). */
bool epd_partial_is_rect_safe(epd_refresh_t mode);

/* Row streaming for boards with no RAM for a frame (epd_panel.h stream_*).
 * epd_supports_stream() is a build-time fact of the active driver. */
bool epd_supports_stream(void);
bool epd_stream_begin(void);
bool epd_stream_rows(const uint8_t *rows, int y0, int nrows);
bool epd_stream_rows_side(int side, const uint8_t *rows, int y0, int nrows);
bool epd_stream_end(bool refresh);

/* Streamed 4-level grey for dual-depth boards that cannot hold a 2bpp frame
 * (epd_panel.h gray_stream_*): the first plane goes to the panel as the rows
 * arrive and the caller keeps only the second, EPD_BUF_BYTES long. */
bool epd_supports_gray_stream(void);
bool epd_gray_stream_begin(void);
void epd_gray_stream_row(const uint8_t *row2bpp, uint8_t *plane2_row);
void epd_gray_stream_end(const uint8_t *plane2);

/* Override the 4-gray register-LUT tuning at runtime (EPD_GRAY_TUNER builds).
 * A no-op on panels that do not use register LUTs. Applied at the next
 * epd_init(), since that is when the LUTs and CDI are uploaded. */
void epd_gray_tune(int gain_pct, unsigned cdi_byte0, int border_lut);

/* Override VCOM DC (command 0x82) at runtime; -1 leaves the factory value.
 * For the VCOM sweep build, which exists because a panel that forms the image
 * correctly and then cannot hold it is usually a VCOM mismatch, not a drive
 * problem. */
void epd_gray_set_vcom(int vdcs);
