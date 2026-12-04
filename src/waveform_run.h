/*
 * waveform_run.h: device-side orchestration of the experimental custom
 * waveform refresh (pure logic in waveform.h, table gate in s6_lut.h, panel
 * sequence in panel/drivers/spectra6_spi_single.h).
 *
 * EXPERIMENTAL. A custom waveform can permanently damage an e-paper panel.
 * Nothing here acts unless the server has the device opted in: without an
 * offer on /frame or "enabled" on /status, every call below is a no-op and
 * the panel is painted exactly as before.
 *
 * Compiled to no-op stubs on boards without EPD_S6_WAVEFORM.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "app_config.h"

#ifdef EPD_S6_WAVEFORM

struct cJSON;

/* /frame answered 200. `offer_json` is the raw "waveform" object ("" when
 * absent). Radio is up: if the offer looks usable the table (and a partial's
 * hold-coded frame) are fetched now, because the radio is down by paint time. */
void waveform_run_frame_meta(const char *offer_json, const char *server_url);

/* /status answered. enabled: the operator has this device opted in.
 * want_set: digest of a stock set the server does not hold yet ("" = none);
 * if it is the one this device last read, it is uploaded now. */
void waveform_run_status(bool enabled, const char *want_set);

/* Paint site, after epd_init(). Returns true when `frame` (or the offer's
 * hold-coded version of it) was painted with the offered table. On false the
 * caller paints `frame` with the stock waveform; the panel is initialised and
 * ready for that whatever went wrong here. */
bool waveform_run_paint(const uint8_t *frame, size_t len);

/* The frame with ETag `etag` is now on the glass (custom or stock). */
void waveform_run_painted(const char *etag);

/* Any stock paint (epd_driver.c calls this): the budget starts again and the
 * glass no longer shows a frame a partial could build on. */
void waveform_run_stock_painted(void);

/* Heartbeat body: the capability and this device's state. */
void waveform_run_add_status(struct cJSON *o);

#else

static inline void waveform_run_frame_meta(const char *j, const char *s) { (void)j; (void)s; }
static inline void waveform_run_status(bool e, const char *w) { (void)e; (void)w; }
static inline bool waveform_run_paint(const uint8_t *f, size_t n) { (void)f; (void)n; return false; }
static inline void waveform_run_painted(const char *e) { (void)e; }
static inline void waveform_run_stock_painted(void) {}

#endif
