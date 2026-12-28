/*
 * s6_lut.h: decode and safety-check a Spectra 6 register waveform table.
 *
 * EXPERIMENTAL. A custom waveform can permanently damage an e-paper panel.
 * Nothing in this file touches hardware: it is the gate every table has to
 * pass ON THE DEVICE before the driver may upload it, so that a server bug or
 * a corrupt download cannot put an unbalanced waveform on the glass.
 *
 * The table format (800 bytes written to register 0x20) and the charge model
 * are from "E-paper LUT research" by Jonas Niesner
 * (https://github.com/jonasniesner/epaper-lut-research), whose tools are MIT
 * licensed; this is a C port of the decode in tools/epdlut/s6.py and of the
 * gate in tools/epdlut/charge.py and lint.py. That work builds in places on
 * findings by Nic Limper (https://github.com/nlimper). The format was worked
 * out on one 7.3in and one 7.09in panel; treat every number as provisional.
 *
 * PURE (libc only) and host-tested by test/test_s6_lut.c.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define S6_LUT_BYTES   800
#define S6_LUT_SLOTS   8
#define S6_LUT_BLOCKS  9      /* index 0 = LUTC, 1 + k = slot k */

/* Decode one timing / repeat byte (active low, scrambled bit order). skip5 is
 * for the third time byte of each group, where bit 5 is a level bit. */
uint8_t s6_lut_val(uint8_t x, bool skip5);

/* Frames per block: out[0] = LUTC, out[1 + k] = slot k. The refresh lasts as
 * long as the longest block, used or not. */
void s6_lut_block_frames(const uint8_t *table, uint32_t out[S6_LUT_BLOCKS]);
uint32_t s6_lut_refresh_frames(const uint8_t *table);

/* True when `table` has the shape of a stock set: byte 0 is FF, and the LUTC
 * and the six colour slots (0, 1, 2, 3, 5, 6) all have the same non-zero
 * length. The two spare slots (4 and 7) may match or be empty: the research's
 * 7.3in panel fills them, the reTerminal E1002's leaves them empty. A
 * read-back that fails this is a bad read (wrong register, wrong alignment,
 * a floating data line). */
bool s6_lut_is_stock_shaped(const uint8_t *table);

/* Find a stock-shaped table inside a raw register read of `n` bytes, trying
 * every byte offset up to n - 800. Returns the offset, or -1. A read path
 * that returns a dummy byte or two before the data still yields its table. */
int s6_lut_locate(const uint8_t *raw, size_t n);

/* The four weak-rail codes of a stock set (header bytes 1..4, decoded), in
 * PWR order: VSH_LV, VSL_LV, VSH_LV2, VSL_LV2. In custom mode the controller
 * ignores the header and takes these from PWR data bytes 2..5, so a table
 * built from this set is written with exactly these values. */
void s6_lut_header_rails(const uint8_t *table, uint8_t out[4]);

/* The VCOM code of a stock set (header byte 5, decoded): the value VDCS
 * (0x82) needs in custom mode to keep the stock VCOM. And its frame-rate
 * byte (header byte 6, decoded): 0..7 is a fixed rate code, 8 means the rate
 * comes from the LUTC rows. It is reported, not used: a custom table runs at
 * the PLL value the board's own init already writes. */
uint8_t s6_lut_header_vcom(const uint8_t *table);
uint8_t s6_lut_header_rate(const uint8_t *table);

/* Empty slot k in place: no frames, no drive, which on the 7.3in is a hold
 * (pixels with that code keep their colour). Byte 87 of the slot is kept
 * because it is the repeat count of the NEXT block's first row. */
void s6_lut_blank_slot(uint8_t *table, int k);

/* Remove row `row` (1..7) from EVERY block, the LUTC included, and close the
 * gap: the rows after it move up one place, so the blocks stay the same
 * length as each other. Row 0 cannot be removed this way: its repeat count
 * lives in the previous block.
 *
 * The rows MUST be closed up. Zeroing a row's repeat count instead does not
 * skip the row: measured on a reTerminal E1002, the controller ends the block
 * there and never runs the rows after it. */
void s6_lut_drop_row(uint8_t *table, int row);

/* Building a table from nothing. s6_lut_blank() makes every block empty
 * (all FF) and copies the first seven header bytes from `header7`, or FF when
 * NULL; custom mode ignores them. s6_lut_put_row() writes row `row` of block
 * `blk` (0 = LUTC, 1 + k = slot k) as one phase: `frames` (1..255) at `level`
 * (S6_LV_*), run once. Rows must be written in order with no gaps. */
enum { S6_LV_0 = 0, S6_LV_S = 1, S6_LV_W = 2, S6_LV_SW = 3,
       S6_LV_K = 4, S6_LV_SK = 5, S6_LV_WK = 6 };
void s6_lut_blank(uint8_t *table, const uint8_t *header7);
void s6_lut_put_row(uint8_t *table, int blk, int row, unsigned level, unsigned frames);

typedef enum {
    S6_GATE_OK = 0,
    S6_GATE_HEADER,        /* all-zero header (hangs the controller) */
    S6_GATE_ZERO_RUN,      /* eight 00 bytes in a row (hangs the controller) */
    S6_GATE_TOO_LONG,      /* a block longer than the caller's frame cap */
    S6_GATE_EMPTY,         /* no block has any frames */
    S6_GATE_ROW_GAP,       /* a live row after a dead one: it would not run */
    S6_GATE_CHARGE,        /* a driven slot is not DC balanced */
    S6_GATE_VCOM_SWING,    /* the LUTC swings VCOM */
    S6_GATE_BORDER,        /* the slot that drives the border is empty */
    S6_GATE_PWR,           /* PWR prefix or weak rails outside the envelope */
    S6_GATE_VDCS,          /* VCOM setting outside the envelope */
} s6_gate_t;

/* Everything the driver is about to write next to the table. The envelope is
 * the range of values this panel's OWN stock sets use: the device fills it
 * from what it has read back, never from the server. */
typedef struct {
    uint8_t pwr[6];            /* PWR (0x01) data bytes, as written */
    uint8_t pwr_prefix[2];     /* required pwr[0..1] for this panel */
    uint8_t rail_min[4];       /* envelope for pwr[2..5] */
    uint8_t rail_max[4];
    uint8_t vdcs;              /* VDCS (0x82) data byte, as written */
    uint8_t vdcs_min, vdcs_max;
    uint8_t cdi;               /* CDI (0x50): bits 7-5 pick the border slot */
    uint32_t max_frames;       /* longest refresh the caller will wait for */
    /* This panel's own stock set (800 bytes), or NULL. Some stock sets swing
     * VCOM in their LUTC (the E1002's does). A table may do so only when its
     * LUTC is byte for byte the stock one; any other VCOM swing is refused. */
    const uint8_t *own_stock;
} s6_gate_params_t;

typedef struct {
    uint32_t frames[S6_LUT_BLOCKS];
    uint32_t refresh_frames;
    /* Net charge per slot in thousandths of an S-frame (one frame at the
     * strong negative rail = +1000). The gate allows |q| <= 1000. */
    int32_t  q_milli[S6_LUT_SLOTS];
    int      bad_slot;         /* slot behind a CHARGE / BORDER / ROW_GAP verdict
                                * (-1 also for a ROW_GAP in the LUTC) */
    int      zero_run_at;      /* byte offset behind a ZERO_RUN verdict, else -1 */
} s6_gate_report_t;

/* The gate. `rep` may be NULL. Returns S6_GATE_OK only when the table and the
 * register values are safe to send by every rule above. */
s6_gate_t s6_lut_gate(const uint8_t *table, const s6_gate_params_t *p,
                      s6_gate_report_t *rep);

const char *s6_gate_name(s6_gate_t v);
