/*
 * s6_lut.c: see s6_lut.h. A C port of the S6 table decode and charge gate
 * from "E-paper LUT research" by Jonas Niesner
 * (https://github.com/jonasniesner/epaper-lut-research, tools/epdlut, MIT).
 *
 * Layout of the 800 bytes:
 *   0..7      header; byte 7 is the repeat count M of LUTC row 0
 *   8..95     LUTC, 8 rows x 11 bytes (shared timeline, VCOM and rate bits)
 *   96 + 88k  slot k, 8 rows x 11 bytes, drives pixels whose code is k
 * A row is b0 b1 (level bits) | b2 b3 b4 (times A1..A3) | b5 (R_A) |
 * b6 b7 b8 (times B1..B3) | b9 (R_B) | b10 (M of the NEXT row), and runs
 * M x [ R_A x (A1 A2 A3) then R_B x (B1 B2 B3) ] frames.
 */
#include "s6_lut.h"

#include <string.h>

#define LUTC_OFF 8
#define ROW_BYTES 11
#define ROWS 8
#define BLOCK_BYTES 88

static size_t block_offset(int blk)       /* 0 = LUTC, 1 + k = slot k */
{
    return blk == 0 ? LUTC_OFF : (size_t)(96 + BLOCK_BYTES * (blk - 1));
}

uint8_t s6_lut_val(uint8_t x, bool skip5)
{
    /* value = 1*b4 + 2*b7 + 4*b6 + 8*b1 + 16*b0 + 32*b3 + 64*b2 + 128*b5,
     * where bk means "bit k is clear". */
    static const uint8_t weight[8] = {16, 8, 64, 32, 1, 128, 4, 2};
    uint8_t v = (uint8_t)~x, out = 0;
    for (int b = 0; b < 8; b++) {
        if (skip5 && b == 5) continue;
        if (v & (1u << b)) out = (uint8_t)(out + weight[b]);
    }
    return out;
}

/* The six phases of a row: which byte holds the time, and where the S, W and
 * K level bits sit (byte index within the row, bit). All active low. */
typedef struct { uint8_t tp, sby, sbit, wby, wbit, kby, kbit; } phase_map_t;
static const phase_map_t PHASE[6] = {
    {2, 0, 2, 0, 5, 0, 3},   /* A1 */
    {3, 0, 1, 0, 0, 0, 6},   /* A2 */
    {4, 0, 4, 0, 7, 4, 5},   /* A3: K sits in bit 5 of its own time byte */
    {6, 1, 2, 1, 5, 1, 3},   /* B1 */
    {7, 1, 1, 1, 0, 1, 6},   /* B2 */
    {8, 1, 4, 1, 7, 8, 5},   /* B3 */
};

static uint8_t phase_time(const uint8_t *row, int ph)
{
    const uint8_t i = PHASE[ph].tp;
    return s6_lut_val(row[i], i == 4 || i == 8);
}

/* Level of a phase as a 3-bit mask: 1 = S, 2 = W, 4 = K. */
static unsigned phase_level(const uint8_t *row, int ph)
{
    const phase_map_t *m = &PHASE[ph];
    unsigned lv = 0;
    if (!((row[m->sby] >> m->sbit) & 1)) lv |= 1;
    if (!((row[m->wby] >> m->wbit) & 1)) lv |= 2;
    if (!((row[m->kby] >> m->kbit) & 1)) lv |= 4;
    return lv;
}

static uint32_t row_frames(const uint8_t *table, size_t row_off)
{
    const uint8_t *row = table + row_off;
    const uint32_t m  = s6_lut_val(table[row_off - 1], false);
    const uint32_t ra = s6_lut_val(row[5], false);
    const uint32_t rb = s6_lut_val(row[9], false);
    const uint32_t a = (uint32_t)phase_time(row, 0) + phase_time(row, 1) + phase_time(row, 2);
    const uint32_t b = (uint32_t)phase_time(row, 3) + phase_time(row, 4) + phase_time(row, 5);
    return m * (ra * a + rb * b);
}

void s6_lut_block_frames(const uint8_t *table, uint32_t out[S6_LUT_BLOCKS])
{
    for (int blk = 0; blk < S6_LUT_BLOCKS; blk++) {
        const size_t o = block_offset(blk);
        uint32_t n = 0;
        for (int r = 0; r < ROWS; r++) n += row_frames(table, o + (size_t)ROW_BYTES * r);
        out[blk] = n;
    }
}

uint32_t s6_lut_refresh_frames(const uint8_t *table)
{
    uint32_t f[S6_LUT_BLOCKS], longest = 0;
    s6_lut_block_frames(table, f);
    for (int i = 0; i < S6_LUT_BLOCKS; i++) if (f[i] > longest) longest = f[i];
    return longest;
}

bool s6_lut_is_stock_shaped(const uint8_t *table)
{
    if (table[0] != 0xFF) return false;
    uint32_t f[S6_LUT_BLOCKS];
    s6_lut_block_frames(table, f);
    /* 20000 frames is the research's own "corrupt read" bound. */
    if (f[0] == 0 || f[0] > 20000) return false;
    for (int k = 0; k < S6_LUT_SLOTS; k++) {
        const bool spare = (k == 4 || k == 7);
        if (f[1 + k] != f[0] && !(spare && f[1 + k] == 0)) return false;
    }
    return true;
}

int s6_lut_locate(const uint8_t *raw, size_t n)
{
    if (n < S6_LUT_BYTES) return -1;
    for (size_t off = 0; off + S6_LUT_BYTES <= n; off++)
        if (s6_lut_is_stock_shaped(raw + off)) return (int)off;
    return -1;
}

void s6_lut_header_rails(const uint8_t *table, uint8_t out[4])
{
    for (int i = 0; i < 4; i++) out[i] = s6_lut_val(table[1 + i], false);
}

uint8_t s6_lut_header_vcom(const uint8_t *table) { return s6_lut_val(table[5], false); }
uint8_t s6_lut_header_rate(const uint8_t *table) { return s6_lut_val(table[6], false); }

void s6_lut_blank_slot(uint8_t *table, int k)
{
    if (k < 0 || k >= S6_LUT_SLOTS) return;
    memset(table + block_offset(1 + k), 0xFF, BLOCK_BYTES - 1);
}

void s6_lut_drop_row(uint8_t *table, int row)
{
    if (row < 1 || row >= ROWS) return;
    for (int blk = 0; blk < S6_LUT_BLOCKS; blk++) {
        uint8_t *b = table + block_offset(blk);
        const uint8_t next_block_m = b[BLOCK_BYTES - 1];
        /* A row's repeat count M is byte 10 of the row before it, so the row
         * before the gap takes over the M of the row that moves into it. */
        b[ROW_BYTES * (row - 1) + 10] = b[ROW_BYTES * row + 10];
        memmove(b + ROW_BYTES * row, b + ROW_BYTES * (row + 1),
                (size_t)ROW_BYTES * (ROWS - 1 - row));
        memset(b + ROW_BYTES * (ROWS - 1), 0xFF, ROW_BYTES);
        /* The row now last-but-one carried the next block's M in its byte 10;
         * that belongs at the end of the block, and the new last row is dead. */
        if (row < ROWS - 1) b[ROW_BYTES * (ROWS - 2) + 10] = 0xFF;
        b[BLOCK_BYTES - 1] = next_block_m;
    }
}

/* Inverse of s6_lut_val for a plain (8-bit) byte. */
static uint8_t enc8(unsigned v)
{
    static const uint8_t weight[8] = {16, 8, 64, 32, 1, 128, 4, 2};
    uint8_t x = 0xFF;
    for (int b = 0; b < 8; b++)
        if (v & weight[b]) x = (uint8_t)(x & ~(1u << b));
    return x;
}

void s6_lut_blank(uint8_t *table, const uint8_t *header7)
{
    memset(table, 0xFF, S6_LUT_BYTES);
    if (header7) memcpy(table, header7, 7);
}

void s6_lut_put_row(uint8_t *table, int blk, int row, unsigned level, unsigned frames)
{
    if (blk < 0 || blk >= S6_LUT_BLOCKS || row < 0 || row >= ROWS || frames > 255) return;
    const size_t ro = block_offset(blk) + (size_t)ROW_BYTES * row;
    uint8_t *r = table + ro;
    memset(r, 0xFF, ROW_BYTES - 1);               /* byte 10 is the next row's M */
    if (level & 1) r[0] = (uint8_t)(r[0] & ~(1u << 2));   /* phase A1: S */
    if (level & 2) r[0] = (uint8_t)(r[0] & ~(1u << 5));   /*           W */
    if (level & 4) r[0] = (uint8_t)(r[0] & ~(1u << 3));   /*           K */
    r[2] = enc8(frames);
    r[5] = enc8(1);                               /* R_A */
    table[ro - 1] = enc8(1);                      /* this row's M */
}

/* True when the block has a row that runs AFTER a row that does not (repeat
 * count 0, or no frames). The format notes do not say what the controller
 * does with such a row; on the E1002 it ends the block at the dead row, so the
 * frames and the charge of everything after it are not what the table says. */
static bool block_has_gap(const uint8_t *table, int blk)
{
    const size_t o = block_offset(blk);
    bool dead_seen = false;
    for (int r = 0; r < ROWS; r++) {
        const bool live = row_frames(table, o + (size_t)ROW_BYTES * r) != 0;
        if (live && dead_seen) return true;
        if (!live) dead_seen = true;
    }
    return false;
}

/* Rail voltage of each level in tenths of a millivolt, from the weak-rail
 * codes actually written to PWR. Index is the S|W|K mask. Level 0 is driven
 * to about 0 V; S+W+K floats the source and is booked as 0, as upstream. */
static void level_volts(const uint8_t pwr[6], int32_t v[8])
{
    v[0] = 0;
    v[1] = -150000;                                 /* S   VSL             */
    v[2] = -(30000 + 1000 * (int32_t)pwr[3]);       /* W   VSL_LV          */
    v[3] = -(30400 + 992 * (int32_t)pwr[5]);        /* SW  VSL_LV2         */
    v[4] = 150000;                                  /* K   VSH             */
    v[5] = 30000 + 1000 * (int32_t)pwr[2];          /* SK  VSH_LV          */
    v[6] = 30000 + 1000 * (int32_t)pwr[4];          /* WK  VSH_LV2         */
    v[7] = 0;
}

/* Net charge of a slot in thousandths of an S-frame. */
static int32_t slot_q_milli(const uint8_t *table, int k, const int32_t v[8])
{
    const size_t o = block_offset(1 + k);
    int64_t sum = 0;                                /* tenth-mV x frames */
    for (int r = 0; r < ROWS; r++) {
        const size_t ro = o + (size_t)ROW_BYTES * r;
        const uint8_t *row = table + ro;
        const int64_t m  = s6_lut_val(table[ro - 1], false);
        const int64_t ra = s6_lut_val(row[5], false);
        const int64_t rb = s6_lut_val(row[9], false);
        int64_t a = 0, b = 0;
        for (int ph = 0; ph < 3; ph++) a += (int64_t)v[phase_level(row, ph)] * phase_time(row, ph);
        for (int ph = 3; ph < 6; ph++) b += (int64_t)v[phase_level(row, ph)] * phase_time(row, ph);
        sum += m * (ra * a + rb * b);
    }
    /* q = sum / V(S), and V(S) is negative: S counts +1, K counts -1. */
    return (int32_t)((sum * 1000) / -150000);
}

s6_gate_t s6_lut_gate(const uint8_t *table, const s6_gate_params_t *p,
                      s6_gate_report_t *rep)
{
    s6_gate_report_t local;
    if (!rep) rep = &local;
    memset(rep, 0, sizeof *rep);
    rep->bad_slot = -1;
    rep->zero_run_at = -1;

    /* Hang patterns first: these leave BUSY low until a reset. */
    bool header_zero = true;
    for (int i = 0; i < 8; i++) if (table[i]) header_zero = false;
    if (header_zero) return S6_GATE_HEADER;
    for (int i = 0, run = 0; i < S6_LUT_BYTES; i++) {
        run = table[i] ? 0 : run + 1;
        if (run >= 8) { rep->zero_run_at = i - 7; return S6_GATE_ZERO_RUN; }
    }

    s6_lut_block_frames(table, rep->frames);
    for (int i = 0; i < S6_LUT_BLOCKS; i++)
        if (rep->frames[i] > rep->refresh_frames) rep->refresh_frames = rep->frames[i];
    if (rep->refresh_frames == 0) return S6_GATE_EMPTY;
    for (int blk = 0; blk < S6_LUT_BLOCKS; blk++)
        if (block_has_gap(table, blk)) { rep->bad_slot = blk - 1; return S6_GATE_ROW_GAP; }
    if (rep->refresh_frames > p->max_frames) return S6_GATE_TOO_LONG;

    /* Registers written next to the table: the panel's own stock values only. */
    if (p->pwr[0] != p->pwr_prefix[0] || p->pwr[1] != p->pwr_prefix[1]) return S6_GATE_PWR;
    for (int i = 0; i < 4; i++)
        if (p->pwr[2 + i] < p->rail_min[i] || p->pwr[2 + i] > p->rail_max[i]) return S6_GATE_PWR;
    if (p->vdcs < p->vdcs_min || p->vdcs > p->vdcs_max) return S6_GATE_VDCS;

    /* The LUTC may carry frame-rate bits (b0 bits 4 and 7, b1 bit 4) and
     * nothing else: any other cleared bit swings VCOM by about +-15 V... */
    bool swings = false;
    for (int r = 0; r < ROWS; r++) {
        const uint8_t *row = table + LUTC_OFF + ROW_BYTES * r;
        if ((row[0] | 0x90) != 0xFF || (row[1] | 0x10) != 0xFF) swings = true;
    }
    /* ...unless it is this panel's own stock LUTC, untouched (bytes 7..95:
     * the row-0 repeat and the block). */
    if (swings && !(p->own_stock &&
                    memcmp(table + 7, p->own_stock + 7, 1 + BLOCK_BYTES) == 0))
        return S6_GATE_VCOM_SWING;

    /* Charge. Upstream gates the slots a table declares as used; here every
     * slot that has frames must balance, which is stricter and needs no
     * declaration to trust. */
    int32_t v[8];
    level_volts(p->pwr, v);
    for (int k = 0; k < S6_LUT_SLOTS; k++)
        rep->q_milli[k] = rep->frames[1 + k] ? slot_q_milli(table, k, v) : 0;
    for (int k = 0; k < S6_LUT_SLOTS; k++) {
        const int32_t q = rep->q_milli[k];
        if (q > 1000 || q < -1000) { rep->bad_slot = k; return S6_GATE_CHARGE; }
    }

    /* The border electrode is driven by the slot CDI bits 7-5 select (7 = no
     * border drive); an empty slot there leaves the border floating. */
    const int vbd = (p->cdi >> 5) & 7;
    if (vbd != 7 && rep->frames[1 + vbd] == 0) { rep->bad_slot = vbd; return S6_GATE_BORDER; }

    return S6_GATE_OK;
}

const char *s6_gate_name(s6_gate_t v)
{
    switch (v) {
    case S6_GATE_OK:         return "ok";
    case S6_GATE_HEADER:     return "all-zero header";
    case S6_GATE_ZERO_RUN:   return "run of eight 00 bytes";
    case S6_GATE_TOO_LONG:   return "refresh too long";
    case S6_GATE_EMPTY:      return "empty table";
    case S6_GATE_ROW_GAP:    return "live row after a dead row";
    case S6_GATE_CHARGE:     return "slot not charge balanced";
    case S6_GATE_VCOM_SWING: return "LUTC swings VCOM";
    case S6_GATE_BORDER:     return "border slot empty";
    case S6_GATE_PWR:        return "PWR outside the stock envelope";
    case S6_GATE_VDCS:       return "VDCS outside the stock envelope";
    }
    return "?";
}
