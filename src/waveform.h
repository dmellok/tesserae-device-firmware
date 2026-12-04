/*
 * waveform.h: pure logic for the experimental custom-waveform refresh.
 *
 * EXPERIMENTAL, off unless an operator opts a device in on the server. A
 * custom waveform can permanently damage an e-paper panel.
 *
 * The server stays the decision maker for WHAT to paint: next to a frame it
 * may offer a waveform table built from this panel's own stock set, and, for
 * a partial update, a second frame in which unchanged pixels carry the hold
 * code. This file decides whether the device may USE an offer, and it errs
 * towards the stock waveform every time something is not exactly as the
 * offer assumes. The table itself still has to pass the gate in s6_lut.h
 * before the driver will send it.
 *
 * The rules (set match, refresh budget, state lost means stock) follow
 * "E-paper LUT research" by Jonas Niesner
 * (https://github.com/jonasniesner/epaper-lut-research, docs/partial-modes.md
 * "State the sender must hold" and "Update budget").
 *
 * PURE (cJSON + libc only) and host-tested by test/test_waveform.c.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define WF_SCHEMA        1
#define WF_DIGEST_HEX    16
#define WF_URL_CAP       200
#define WF_ETAG_CAP      80
/* Custom refreshes between two stock ones, whatever the server asks for. */
#define WF_BUDGET_CAP    10
/* Controller temperature window, in half degrees C. Outside it nothing has
 * been tested, so the stock waveform runs. */
#define WF_TEMP_MIN_X2   (20 * 2)
#define WF_TEMP_MAX_X2   (30 * 2)

typedef enum {
    WF_MODE_NONE = 0,
    WF_MODE_FAST_FULL,    /* the normal frame, a shorter table */
    WF_MODE_PARTIAL,      /* a frame with hold codes over a known image */
} wf_mode_t;

/* One offer, from the "waveform" object of a /frame response. */
typedef struct {
    wf_mode_t mode;
    char    table[WF_DIGEST_HEX + 1];      /* digest of the 800 table bytes */
    char    base_set[WF_DIGEST_HEX + 1];   /* stock set the table was built from */
    char    table_url[WF_URL_CAP];
    uint8_t pwr[6];
    uint8_t vdcs;
    int     budget;
    /* partial only */
    char    frame_url[WF_URL_CAP];         /* the hold-coded frame */
    char    over[WF_ETAG_CAP];             /* frame that must be on the glass */
} wf_offer_t;

/* Parse the JSON text of a "waveform" object. Strict: an unknown schema or
 * mode, a malformed digest, PWR that is not six bytes, a budget below 1, or a
 * partial without its frame and base image all return false and zero *out.
 * No offer is always safe: the device paints with the stock waveform. */
bool wf_offer_parse(const char *json, size_t len, wf_offer_t *out);

/* What the device knows about itself right now. */
typedef struct {
    bool have_set;                         /* stock set read back this wake */
    char set[WF_DIGEST_HEX + 1];           /* its digest */
    bool have_temp;
    int  temp_x2;                          /* controller temperature, half deg C */
    int  count;                            /* custom refreshes since a stock one */
    bool dirty;                            /* a custom refresh did not finish */
    char glass[WF_ETAG_CAP];               /* frame on the glass, "" = unknown */
} wf_state_t;

typedef enum {
    WF_USE = 0,              /* paint with the offered table */
    WF_STOCK_NO_OFFER,
    WF_STOCK_NO_SET,         /* the read-back failed */
    WF_STOCK_SET_MISMATCH,   /* table built for another temperature band */
    WF_STOCK_TEMPERATURE,    /* unknown, or outside the tested window */
    WF_STOCK_BUDGET,         /* time for a stock refresh */
    WF_STOCK_DIRTY,          /* the last custom refresh did not finish */
    WF_STOCK_GLASS,          /* partial: the glass is not the image it edits */
} wf_decision_t;

wf_decision_t wf_decide(const wf_offer_t *offer, const wf_state_t *st);
const char *wf_decision_name(wf_decision_t d);

/* Controller temperature register (two raw bytes) to half degrees C: the
 * first byte is whole degrees, signed; bit 7 of the second is the half. */
int wf_temp_x2(const uint8_t raw[2]);
