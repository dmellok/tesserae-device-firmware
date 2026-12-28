/* Host tests for the Spectra 6 waveform-table decode and safety gate.
 *
 *   sh tools/test_s6_lut.sh
 *
 * Every table here is built in this file from plain (level, frames) rows, so
 * no vendor waveform data and none of the published research tables live in
 * this repository. What is tested is what stands between a download and the
 * glass: the byte code, the frame count, the charge sum per slot, and each
 * rule that turns a table away.
 */
#include <stdio.h>
#include <string.h>

#include "s6_lut.h"

static int checks;
static int failures;

#define CHECK(cond)                                                          \
    do {                                                                     \
        checks++;                                                            \
        if (!(cond)) {                                                       \
            failures++;                                                      \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);           \
        }                                                                    \
    } while (0)

/* ---- a tiny encoder, the inverse of the decode under test -------------- */

enum { LV_0 = 0, LV_S = 1, LV_W = 2, LV_SW = 3, LV_K = 4, LV_SK = 5, LV_WK = 6 };

static uint8_t enc(unsigned v, int skip5)
{
    static const uint8_t weight[8] = {16, 8, 64, 32, 1, 128, 4, 2};
    uint8_t x = 0xFF;
    for (int b = 0; b < 8; b++) {
        if (skip5 && b == 5) continue;
        if (v & weight[b]) x = (uint8_t)(x & ~(1u << b));
    }
    return x;
}

static size_t slot_off(int k) { return (size_t)(96 + 88 * k); }

static void blank(uint8_t *t)
{
    memset(t, 0xFF, S6_LUT_BYTES);
}

/* Write one single-phase row (A1 only): `frames` at `level`, repeated `ra`
 * times. `block` is the block's byte offset, `r` the row index. */
static void put_row(uint8_t *t, size_t block, int r, unsigned level, unsigned frames, unsigned ra)
{
    uint8_t *row = t + block + 11 * (size_t)r;
    memset(row, 0xFF, 10);
    if (level & 1) row[0] = (uint8_t)(row[0] & ~(1u << 2));
    if (level & 2) row[0] = (uint8_t)(row[0] & ~(1u << 5));
    if (level & 4) row[0] = (uint8_t)(row[0] & ~(1u << 3));
    row[2] = enc(frames, 0);
    row[5] = enc(ra, 0);
    t[block + 11 * (size_t)r - 1] = enc(1, 0);     /* this row's M */
}

/* K16, 0 x 6, S16: the balanced "home" track the research uses for a border. */
static void put_home(uint8_t *t, int k)
{
    put_row(t, slot_off(k), 0, LV_K, 16, 1);
    put_row(t, slot_off(k), 1, LV_0, 6, 1);
    put_row(t, slot_off(k), 2, LV_S, 16, 1);
}

static s6_gate_params_t params(void)
{
    s6_gate_params_t p = {
        .pwr = {0x3F, 0x00, 0x1E, 0x18, 0x23, 0x3E},
        .pwr_prefix = {0x3F, 0x00},
        .rail_min = {0x1E, 0x18, 0x23, 0x3E},
        .rail_max = {0x1E, 0x18, 0x23, 0x3E},
        .vdcs = 0x0F, .vdcs_min = 0x0F, .vdcs_max = 0x0F,
        .cdi = 0x3F,                 /* border = slot 1 */
        .max_frames = 2500,
    };
    return p;
}

int main(void)
{
    /* ---- the byte code, from the format notes ---- */
    CHECK(s6_lut_val(0xFF, false) == 0);
    CHECK(s6_lut_val(0xEF, false) == 1);
    CHECK(s6_lut_val(0x7F, false) == 2);
    CHECK(s6_lut_val(0xBF, false) == 4);
    CHECK(s6_lut_val(0xAF, false) == 5);
    CHECK(s6_lut_val(0x3F, false) == 6);
    CHECK(s6_lut_val(0x00, false) == 255);
    CHECK(s6_lut_val(0x00, true) == 127);     /* bit 5 is a level bit there */
    for (unsigned v = 0; v < 256; v++) CHECK(s6_lut_val(enc(v, 0), false) == v);

    uint8_t t[S6_LUT_BYTES];
    s6_gate_report_t rep;
    s6_gate_params_t p = params();

    /* ---- a balanced two-slot table passes, with the right frame counts ---- */
    blank(t);
    put_home(t, 1);
    put_row(t, slot_off(5), 0, LV_S, 10, 1);
    put_row(t, slot_off(5), 1, LV_K, 10, 1);
    CHECK(s6_lut_gate(t, &p, &rep) == S6_GATE_OK);
    CHECK(rep.frames[1 + 1] == 38);
    CHECK(rep.frames[1 + 5] == 20);
    CHECK(rep.frames[0] == 0);
    CHECK(rep.refresh_frames == 38);
    CHECK(rep.q_milli[1] == 0 && rep.q_milli[5] == 0);
    CHECK(s6_lut_refresh_frames(t) == 38);

    /* ---- repeats multiply ---- */
    blank(t);
    put_home(t, 1);
    put_row(t, slot_off(0), 0, LV_S, 7, 3);
    put_row(t, slot_off(0), 1, LV_K, 21, 1);
    CHECK(s6_lut_gate(t, &p, &rep) == S6_GATE_OK);
    CHECK(rep.frames[1 + 0] == 42);

    /* ---- one frame too many at the strong rail is still inside the gate,
     *      two are not ---- */
    blank(t);
    put_home(t, 1);
    put_row(t, slot_off(2), 0, LV_S, 11, 1);
    put_row(t, slot_off(2), 1, LV_K, 10, 1);
    CHECK(s6_lut_gate(t, &p, &rep) == S6_GATE_OK);
    CHECK(rep.q_milli[2] == 1000);
    put_row(t, slot_off(2), 0, LV_S, 12, 1);
    CHECK(s6_lut_gate(t, &p, &rep) == S6_GATE_CHARGE);
    CHECK(rep.bad_slot == 2);
    put_row(t, slot_off(2), 0, LV_S, 10, 1);
    put_row(t, slot_off(2), 1, LV_K, 12, 1);
    CHECK(s6_lut_gate(t, &p, &rep) == S6_GATE_CHARGE);
    CHECK(rep.q_milli[2] == -2000);

    /* ---- weak rails are booked with the PWR codes actually written:
     *      W = -(3.0 + 0.1 x 0x18) = -5.4 V, so 25 W frames = 9 S-frames ---- */
    blank(t);
    put_home(t, 1);
    put_row(t, slot_off(3), 0, LV_W, 25, 1);
    put_row(t, slot_off(3), 1, LV_K, 9, 1);
    CHECK(s6_lut_gate(t, &p, &rep) == S6_GATE_OK);
    CHECK(rep.q_milli[3] == 0);
    /* the same table is unbalanced once PWR names a stronger weak rail */
    s6_gate_params_t hot = p;
    hot.pwr[3] = 0x3C; hot.rail_max[1] = 0x3C;      /* -9.0 V */
    CHECK(s6_lut_gate(t, &hot, &rep) == S6_GATE_CHARGE);

    /* ---- an unused, unbalanced slot is refused too: nothing is "unused"
     *      on trust ---- */
    blank(t);
    put_home(t, 1);
    put_row(t, slot_off(7), 0, LV_K, 30, 1);
    CHECK(s6_lut_gate(t, &p, &rep) == S6_GATE_CHARGE);
    CHECK(rep.bad_slot == 7);

    /* ---- the border slot must be driven; CDI F7-style "no border" is fine ---- */
    blank(t);
    put_row(t, slot_off(5), 0, LV_S, 10, 1);
    put_row(t, slot_off(5), 1, LV_K, 10, 1);
    CHECK(s6_lut_gate(t, &p, &rep) == S6_GATE_BORDER);
    CHECK(rep.bad_slot == 1);
    s6_gate_params_t nb = p;
    nb.cdi = 0xF7;
    CHECK(s6_lut_gate(t, &nb, NULL) == S6_GATE_OK);

    /* ---- hang patterns ---- */
    blank(t);
    put_home(t, 1);
    memset(t + 400, 0x00, 8);
    CHECK(s6_lut_gate(t, &p, &rep) == S6_GATE_ZERO_RUN);
    CHECK(rep.zero_run_at == 400);
    memset(t + 400, 0xFF, 8);
    memset(t + 400, 0x00, 7);                       /* seven is not a hang */
    CHECK(s6_lut_gate(t, &p, &rep) != S6_GATE_ZERO_RUN);
    blank(t);
    memset(t, 0x00, 8);
    CHECK(s6_lut_gate(t, &p, NULL) == S6_GATE_HEADER);

    /* ---- empty, and too long ---- */
    blank(t);
    CHECK(s6_lut_gate(t, &p, NULL) == S6_GATE_EMPTY);
    blank(t);
    put_home(t, 1);
    put_row(t, slot_off(0), 0, LV_0, 250, 20);      /* 5000 idle frames */
    CHECK(s6_lut_gate(t, &p, NULL) == S6_GATE_TOO_LONG);

    /* ---- the LUTC may set rate bits, never VCOM bits ---- */
    blank(t);
    put_home(t, 1);
    put_row(t, 8, 0, LV_0, 38, 1);                  /* plain level-0 timeline */
    CHECK(s6_lut_gate(t, &p, NULL) == S6_GATE_OK);
    t[8] = (uint8_t)(t[8] & ~(1u << 4));            /* rate bit 0 */
    t[8] = (uint8_t)(t[8] & ~(1u << 7));            /* rate bit 1 */
    t[9] = (uint8_t)(t[9] & ~(1u << 4));            /* rate bit 2 */
    CHECK(s6_lut_gate(t, &p, NULL) == S6_GATE_OK);
    t[8] = (uint8_t)(t[8] & ~(1u << 2));            /* a VCOM bit */
    CHECK(s6_lut_gate(t, &p, NULL) == S6_GATE_VCOM_SWING);

    /* ---- registers outside the panel's own values ---- */
    blank(t);
    put_home(t, 1);
    s6_gate_params_t bad = p;
    bad.pwr[2] = 0x1F;
    CHECK(s6_lut_gate(t, &bad, NULL) == S6_GATE_PWR);
    bad = p; bad.pwr[0] = 0x0F;
    CHECK(s6_lut_gate(t, &bad, NULL) == S6_GATE_PWR);
    bad = p; bad.vdcs = 0x1E;
    CHECK(s6_lut_gate(t, &bad, NULL) == S6_GATE_VDCS);

    /* ---- stock shape, and finding it in a read with leading dummy bytes ---- */
    blank(t);
    for (int k = 0; k < 8; k++) {
        put_row(t, slot_off(k), 0, LV_S, 20, 1);
        put_row(t, slot_off(k), 1, LV_K, 20, 1);
    }
    CHECK(!s6_lut_is_stock_shaped(t));              /* LUTC still empty */
    put_row(t, 8, 0, LV_0, 40, 1);
    CHECK(s6_lut_is_stock_shaped(t));
    t[1] = enc(0x1E, 0); t[2] = enc(0x18, 0); t[3] = enc(0x23, 0); t[4] = enc(0x3E, 0);
    t[5] = enc(0x0F, 0); t[6] = enc(3, 0);
    uint8_t rails[4];
    s6_lut_header_rails(t, rails);
    CHECK(rails[0] == 0x1E && rails[1] == 0x18 && rails[2] == 0x23 && rails[3] == 0x3E);
    CHECK(s6_lut_header_vcom(t) == 0x0F);
    CHECK(s6_lut_header_rate(t) == 3);
    t[6] = enc(8, 0);                               /* "rate from the LUTC" */
    CHECK(s6_lut_header_rate(t) == 8);

    /* the two spare slots may be empty (the E1002's stock set), no other */
    uint8_t spare[S6_LUT_BYTES];
    memcpy(spare, t, S6_LUT_BYTES);
    s6_lut_blank_slot(spare, 4);
    s6_lut_blank_slot(spare, 7);
    CHECK(s6_lut_is_stock_shaped(spare));
    s6_lut_blank_slot(spare, 5);
    CHECK(!s6_lut_is_stock_shaped(spare));

    /* a stock LUTC that swings VCOM passes only untouched, as this panel's own */
    uint8_t own[S6_LUT_BYTES];
    memcpy(own, t, S6_LUT_BYTES);
    own[8] = (uint8_t)(own[8] & ~(1u << 2));
    s6_gate_params_t op = params();
    CHECK(s6_lut_gate(own, &op, NULL) == S6_GATE_VCOM_SWING);
    op.own_stock = own;
    CHECK(s6_lut_gate(own, &op, NULL) == S6_GATE_OK);
    uint8_t edited[S6_LUT_BYTES];
    memcpy(edited, own, S6_LUT_BYTES);
    s6_lut_blank_slot(edited, 5);                   /* slots may change... */
    CHECK(s6_lut_gate(edited, &op, NULL) == S6_GATE_OK);
    edited[8 + 2] = enc(41, 0);                     /* ...the LUTC may not */
    CHECK(s6_lut_gate(edited, &op, NULL) == S6_GATE_VCOM_SWING);

    uint8_t raw[S6_LUT_BYTES + 16];
    memset(raw, 0x00, sizeof raw);
    memcpy(raw + 2, t, S6_LUT_BYTES);
    CHECK(s6_lut_locate(raw, sizeof raw) == 2);
    memset(raw, 0x00, sizeof raw);
    CHECK(s6_lut_locate(raw, sizeof raw) == -1);
    memset(raw, 0xFF, sizeof raw);                  /* a floating data line */
    CHECK(s6_lut_locate(raw, sizeof raw) == -1);
    CHECK(s6_lut_locate(raw, 100) == -1);

    /* ---- blanking a slot empties it and leaves its neighbours whole ---- */
    uint32_t f[S6_LUT_BLOCKS];
    s6_lut_blank_slot(t, 5);
    s6_lut_block_frames(t, f);
    CHECK(f[1 + 5] == 0);
    CHECK(f[1 + 4] == 40 && f[1 + 6] == 40 && f[0] == 40);
    CHECK(s6_lut_refresh_frames(t) == 40);

    /* ---- dropping a row closes the gap: every block shortens alike, the
     *      rows after it still run, and a VCOM swing in that LUTC row goes
     *      with it ---- */
    blank(t);
    put_row(t, 8, 0, LV_0, 20, 1);
    put_row(t, 8, 1, LV_0, 30, 1);
    t[8 + 11] = (uint8_t)(t[8 + 11] & ~(1u << 2));  /* LUTC row 1 swings VCOM */
    put_row(t, 8, 2, LV_0, 20, 1);
    for (int k = 0; k < 8; k++) {
        put_row(t, slot_off(k), 0, LV_S, 20, 1);
        put_row(t, slot_off(k), 1, LV_K, 15, 1);    /* balanced inside the row... */
        uint8_t *row = t + slot_off(k) + 11;        /* ...by an S half in group B */
        row[1] = (uint8_t)(row[1] & ~(1u << 2));
        row[6] = enc(15, 0);
        row[9] = enc(1, 0);
        put_row(t, slot_off(k), 2, LV_K, 20, 1);
    }
    CHECK(s6_lut_refresh_frames(t) == 70);
    p = params();
    CHECK(s6_lut_gate(t, &p, NULL) == S6_GATE_VCOM_SWING);
    uint8_t gap[S6_LUT_BYTES];
    memcpy(gap, t, S6_LUT_BYTES);
    s6_lut_drop_row(t, 1);
    s6_lut_block_frames(t, f);
    for (int i = 0; i < S6_LUT_BLOCKS; i++) CHECK(f[i] == 40);
    CHECK(s6_lut_gate(t, &p, &rep) == S6_GATE_OK);
    CHECK(rep.q_milli[0] == 0);                     /* S20 then K20: both rows ran */
    CHECK(t[slot_off(0) + 87] == gap[slot_off(0) + 87]);   /* next block's M kept */
    CHECK(t[8 + 87] == gap[8 + 87]);
    s6_lut_drop_row(t, 0);                          /* refused: no effect */
    CHECK(s6_lut_refresh_frames(t) == 40);
    s6_lut_drop_row(t, 7);                          /* an already dead last row */
    CHECK(s6_lut_refresh_frames(t) == 40);
    CHECK(s6_lut_gate(t, &p, NULL) == S6_GATE_OK);

    /* ---- the mistake this rule exists for: zeroing a row's repeat count
     *      does NOT skip it. The controller ends the block there, so the rows
     *      after it never run. A table shaped like that is refused. ---- */
    for (int blk_off = 8; blk_off < S6_LUT_BYTES - 88; blk_off += 88)
        gap[blk_off + 10] = 0xFF;                   /* M of row 1 := 0, rows 2+ left */
    gap[8 + 11] = 0xFF;                             /* and no VCOM bits */
    CHECK(s6_lut_gate(gap, &p, &rep) == S6_GATE_ROW_GAP);

    /* ---- a table built from nothing with the library's own row writer:
     *      the two-state "home / mark" pair from the research notes ---- */
    uint8_t hm[S6_LUT_BYTES];
    s6_lut_blank(hm, NULL);
    s6_lut_put_row(hm, 1 + 1, 0, S6_LV_K, 19);
    s6_lut_put_row(hm, 1 + 1, 1, S6_LV_0, 7);
    s6_lut_put_row(hm, 1 + 1, 2, S6_LV_S, 19);
    s6_lut_put_row(hm, 1 + 5, 0, S6_LV_S, 12);
    s6_lut_put_row(hm, 1 + 5, 1, S6_LV_K, 12);
    p = params();
    CHECK(s6_lut_gate(hm, &p, &rep) == S6_GATE_OK);
    CHECK(rep.frames[1 + 1] == 45 && rep.frames[1 + 5] == 24 && rep.frames[0] == 0);
    CHECK(rep.refresh_frames == 45);
    CHECK(rep.q_milli[1] == 0 && rep.q_milli[5] == 0);
    CHECK(rep.frames[1 + 4] == 0);                  /* the hold code stays empty */
    s6_lut_put_row(hm, 1 + 5, 1, S6_LV_K, 14);      /* two frames off balance */
    CHECK(s6_lut_gate(hm, &p, NULL) == S6_GATE_CHARGE);

    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
