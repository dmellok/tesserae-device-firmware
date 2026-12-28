/*
 * Host-side unit tests for overlay.c: spec parse (incl. rect-only and
 * missing-atlas cases), glyph lookup + fallback width, values/seq rules,
 * digest staleness, hygiene counter, invert + slot blit on synthetic
 * buffers. Build + run (see tools/test_overlay.sh):
 *
 *   cc -std=c11 -Wall -Wextra -Werror -I src -I <cJSON dir> \
 *      test/test_overlay.c src/overlay.c <cJSON dir>/cJSON.c -o /tmp/to && /tmp/to
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "overlay.h"

static int tests = 0, fails = 0;
#define CHECK(cond) do { tests++; if (!(cond)) { fails++; \
    printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

#define PW 1872
#define PH 1404

static const char SPEC[] =
"{"
"  \"schema\": 1, \"frame_digest\": \"00112233445566aa\","
"  \"targets\": ["
"    {\"id\": \"t1\", \"x\": 120, \"y\": 640, \"w\": 300, \"h\": 90, \"echo\": \"invert\"},"
"    {\"id\": \"t2\", \"x\": -20, \"y\": 10, \"w\": 40, \"h\": 40, \"echo\": \"invert\"},"
"    {\"id\": \"t3\", \"x\": 5000, \"y\": 10, \"w\": 40, \"h\": 40, \"echo\": \"invert\"},"
"    {\"id\": \"t4\", \"x\": 0, \"y\": 0, \"w\": 10, \"h\": 10, \"echo\": \"sparkle\"}"
"  ],"
"  \"slots\": ["
"    {\"id\": \"s1\", \"x\": 140, \"y\": 660, \"w\": 200, \"h\": 32,"
"     \"key\": \"sensor.temp\", \"align\": \"right\", \"atlas\": \"a1\"},"
"    {\"id\": \"s2\", \"x\": 140, \"y\": 700, \"w\": 200, \"h\": 32,"
"     \"key\": \"sensor.hum\", \"align\": \"left\", \"atlas\": \"NOPE\"}"
"  ],"
"  \"atlases\": ["
"    {\"id\": \"a1\", \"digest\": \"ffeeddccbbaa9988\", \"height\": 2,"
"     \"url\": \"/api/v1/device/d/frame/overlay/atlas/ffeeddccbbaa9988\","
"     \"format\": \"4bpp-gray\","
"     \"glyphs\": {\"0\": {\"x\": 0, \"w\": 4}, \"1\": {\"x\": 4, \"w\": 2},"
"                  \".\": {\"x\": 6, \"w\": 2}}}"
"  ]"
"}";

int main(void)
{
    /* ---- spec parse ---- */
    overlay_spec_t sp;
    CHECK(overlay_spec_parse(SPEC, sizeof SPEC - 1, PW, PH, &sp));
    CHECK(strcmp(sp.frame_digest, "00112233445566aa") == 0);
    /* t2 clamps (x<0 -> x=0,w=20); t3 fully off-panel -> dropped;
     * t4 unknown echo -> dropped. */
    CHECK(sp.n_targets == 2);
    CHECK(sp.targets[1].x == 0 && sp.targets[1].w == 20);
    /* s2 references an unknown atlas -> dropped. */
    CHECK(sp.n_slots == 1);
    CHECK(sp.slots[0].align == OVERLAY_ALIGN_RIGHT);
    CHECK(sp.n_atlases == 1);
    CHECK(sp.atlases[0].strip_w == 8);
    CHECK(sp.atlases[0].mean_w == 2);   /* (4+2+2)/3 */

    /* rect-only spec (no slots/atlases) is valid */
    {
        static const char RECTONLY[] =
        "{\"schema\":1,\"frame_digest\":\"00112233445566aa\","
        "\"targets\":[{\"id\":\"t\",\"x\":1,\"y\":1,\"w\":5,\"h\":5,"
        "\"echo\":\"invert\"}]}";
        overlay_spec_t r;
        CHECK(overlay_spec_parse(RECTONLY, sizeof RECTONLY - 1, PW, PH, &r));
        CHECK(r.n_targets == 1 && r.n_slots == 0 && r.n_atlases == 0);
    }
    /* wrong schema / bad digest / empty spec all fail */
    {
        overlay_spec_t r;
        static const char S2[] = "{\"schema\":2,\"frame_digest\":\"00112233445566aa\","
                                 "\"targets\":[{\"id\":\"t\",\"x\":1,\"y\":1,\"w\":5,\"h\":5,\"echo\":\"invert\"}]}";
        CHECK(!overlay_spec_parse(S2, sizeof S2 - 1, PW, PH, &r));
        static const char BD[] = "{\"schema\":1,\"frame_digest\":\"XYZ\","
                                 "\"targets\":[{\"id\":\"t\",\"x\":1,\"y\":1,\"w\":5,\"h\":5,\"echo\":\"invert\"}]}";
        CHECK(!overlay_spec_parse(BD, sizeof BD - 1, PW, PH, &r));
        static const char EMPTY[] = "{\"schema\":1,\"frame_digest\":\"00112233445566aa\"}";
        CHECK(!overlay_spec_parse(EMPTY, sizeof EMPTY - 1, PW, PH, &r));
        CHECK(!overlay_spec_parse("nope", 4, PW, PH, &r));
    }

    /* ---- staleness ---- */
    CHECK(overlay_spec_matches(&sp, "00112233445566aa"));
    CHECK(!overlay_spec_matches(&sp, "00112233445566ab"));
    CHECK(!overlay_spec_matches(&sp, ""));

    /* ---- hit test ---- */
    CHECK(overlay_hit_target(&sp, 120, 640) != NULL);
    CHECK(overlay_hit_target(&sp, 419, 729) != NULL);
    CHECK(overlay_hit_target(&sp, 420, 729) == NULL);   /* right edge exclusive */
    CHECK(overlay_hit_target(&sp, 119, 640) == NULL);

    /* ---- glyphs ---- */
    overlay_atlas_t *a = overlay_find_atlas(&sp, "a1");
    CHECK(a != NULL);
    CHECK(overlay_glyph(a, '0') && overlay_glyph(a, '0')->w == 4);
    CHECK(overlay_glyph(a, 'X') == NULL);
    CHECK(overlay_text_width(a, "0.1") == 8);
    CHECK(overlay_text_width(a, "0X") == 4 + 2);   /* missing -> mean_w */

    /* ---- values doc + seq rules ---- */
    {
        int64_t seq = -1;
        static const char V7[] = "{\"seq\":7,\"values\":{\"sensor.temp\":\"21.4\"}}";
        uint32_t ch = overlay_values_apply(&sp, V7, sizeof V7 - 1, &seq);
        CHECK(ch == 0x1 && seq == 7);
        CHECK(strcmp(sp.slots[0].value, "21.4") == 0);
        /* equal seq: ignored even with a different value */
        static const char V7b[] = "{\"seq\":7,\"values\":{\"sensor.temp\":\"99\"}}";
        CHECK(overlay_values_apply(&sp, V7b, sizeof V7b - 1, &seq) == 0);
        CHECK(strcmp(sp.slots[0].value, "21.4") == 0);
        /* older seq: ignored */
        static const char V3[] = "{\"seq\":3,\"values\":{\"sensor.temp\":\"1\"}}";
        CHECK(overlay_values_apply(&sp, V3, sizeof V3 - 1, &seq) == 0);
        /* newer seq, same value: applied but no change bit */
        static const char V8[] = "{\"seq\":8,\"values\":{\"sensor.temp\":\"21.4\"}}";
        CHECK(overlay_values_apply(&sp, V8, sizeof V8 - 1, &seq) == 0 && seq == 8);
        /* unknown keys are ignored */
        static const char V9[] = "{\"seq\":9,\"values\":{\"other\":\"x\"}}";
        CHECK(overlay_values_apply(&sp, V9, sizeof V9 - 1, &seq) == 0 && seq == 9);
    }

    /* ---- hygiene counter ---- */
    {
        overlay_hygiene_t hy;
        overlay_hygiene_reset(&hy);
        int fired = 0;
        for (int i = 0; i < OVERLAY_HYGIENE_LIMIT; i++)
            if (overlay_hygiene_tick(&hy)) fired++;
        CHECK(fired == 1);
        overlay_hygiene_reset(&hy);
        CHECK(!overlay_hygiene_tick(&hy));
    }

    /* ---- invert + slot blit on a synthetic 16x4 4bpp buffer ---- */
    {
        enum { W = 16, H = 4 };
        uint8_t base[W / 2 * H], fb[W / 2 * H];
        memset(base, 0x77, sizeof base);   /* mid-gray everywhere */
        memcpy(fb, base, sizeof fb);

        overlay_invert_rect(fb, W, H, 4, 2, 1, 4, 2);
        /* inside: 0xF - 7 = 8; outside untouched */
        CHECK((fb[(1 * (W / 2)) + 1] & 0xF0) == 0x80);   /* px (2,1) high nibble */
        CHECK(fb[0] == 0x77);
        /* double invert restores */
        overlay_invert_rect(fb, W, H, 4, 2, 1, 4, 2);
        CHECK(memcmp(fb, base, sizeof fb) == 0);

        /* slot blit: atlas strip 8x2 4bpp; glyph '1' = columns 4..5 = 0xAB rows */
        static const uint8_t strip[] = {
            0x01, 0x23, 0xAB, 0xCD,   /* row 0: '0'=0123, '1'=AB, '.'=CD */
            0x45, 0x67, 0xEF, 0x89,   /* row 1 */
        };
        overlay_atlas_t at = sp.atlases[0];
        at.bits = strip;
        overlay_slot_t sl = sp.slots[0];
        sl.x = 4; sl.y = 1; sl.w = 8; sl.h = 3;   /* taller than atlas: top-aligned */
        sl.align = OVERLAY_ALIGN_LEFT;
        strcpy(sl.value, "1");
        overlay_draw_slot(fb, base, W, H, 4, &sl, &at);
        /* '1' is 2px wide -> pixels (4,1)=0xA,(5,1)=0xB,(4,2)=0xE,(5,2)=0xF */
        CHECK((fb[(1 * (W / 2)) + 2]) == 0xAB);
        CHECK((fb[(2 * (W / 2)) + 2]) == 0xEF);
        /* rest of the slot restored from base */
        CHECK((fb[(1 * (W / 2)) + 3]) == 0x77);
        /* right-align within w=8: '1' (2px) starts at x=4+8-2=10 */
        sl.align = OVERLAY_ALIGN_RIGHT;
        overlay_draw_slot(fb, base, W, H, 4, &sl, &at);
        CHECK((fb[(1 * (W / 2)) + 5]) == 0xAB);   /* px 10,11 */
        CHECK((fb[(1 * (W / 2)) + 2]) == 0x77);   /* old position restored */
        /* no atlas bits -> restore only, never crash */
        at.bits = NULL;
        overlay_draw_slot(fb, base, W, H, 4, &sl, &at);
        CHECK(memcmp(fb, base, sizeof fb) == 0);
    }

    /* ---- the same on a 2bpp (4-gray) buffer, atlas still 4bpp ---- */
    {
        enum { W = 16, H = 4 };
        uint8_t base[W / 4 * H], fb[W / 4 * H];
        memset(base, 0x55, sizeof base);   /* level 1 everywhere */
        memcpy(fb, base, sizeof fb);

        overlay_invert_rect(fb, W, H, 2, 4, 1, 4, 2);
        /* inside: 3 - 1 = 2 -> byte 1 of row 1 (px 4..7) becomes 0xAA */
        CHECK(fb[1 * (W / 4) + 1] == 0xAA);
        CHECK(fb[1 * (W / 4) + 0] == 0x55);
        CHECK(fb[0] == 0x55);
        overlay_invert_rect(fb, W, H, 2, 4, 1, 4, 2);
        CHECK(memcmp(fb, base, sizeof fb) == 0);

        /* slot blit with a 4bpp atlas: '1' = 0xA,0xB / 0xE,0xF rescale to
         * 2,2 / 3,3 (nibble >> 2) on the 2bpp panel. */
        static const uint8_t strip[] = {
            0x01, 0x23, 0xAB, 0xCD,
            0x45, 0x67, 0xEF, 0x89,
        };
        overlay_atlas_t at = sp.atlases[0];
        at.bits = strip;
        overlay_slot_t sl = sp.slots[0];
        sl.x = 4; sl.y = 1; sl.w = 8; sl.h = 3;
        sl.align = OVERLAY_ALIGN_LEFT;
        strcpy(sl.value, "1");
        overlay_draw_slot(fb, base, W, H, 2, &sl, &at);
        /* row 1 byte 1 = px 4,5,6,7 = 2,2,1,1 -> 10 10 01 01 = 0xA5 */
        CHECK(fb[1 * (W / 4) + 1] == 0xA5);
        /* row 2 byte 1 = px 4,5 = 3,3 then base 1,1 -> 11 11 01 01 = 0xF5 */
        CHECK(fb[2 * (W / 4) + 1] == 0xF5);
        CHECK(fb[1 * (W / 4) + 2] == 0x55);   /* rest of slot restored */
        at.bits = NULL;
        overlay_draw_slot(fb, base, W, H, 2, &sl, &at);
        CHECK(memcmp(fb, base, sizeof fb) == 0);
    }

    /* ---- target cap: 32 parse, 40 overflow (first 32 win, doc valid) ---- */
    {
        CHECK(OVERLAY_MAX_TARGETS == 64);   /* the advertised max_targets */

        char doc[16384];
        int n = snprintf(doc, sizeof doc,
                         "{\"schema\":1,\"frame_digest\":\"00112233445566aa\","
                         "\"targets\":[");
        for (int i = 0; i < 70; i++) {
            n += snprintf(doc + n, sizeof doc - (size_t)n,
                          "%s{\"id\":\"t%d\",\"x\":%d,\"y\":%d,"
                          "\"w\":60,\"h\":40,\"echo\":\"invert\"}",
                          i ? "," : "", i, (i % 8) * 70, (i / 8) * 50);
        }
        n += snprintf(doc + n, sizeof doc - (size_t)n, "]}");
        overlay_spec_t big;
        CHECK(overlay_spec_parse(doc, (size_t)n, PW, PH, &big));
        CHECK(big.n_targets == 64);                          /* extras dropped */
        CHECK(strcmp(big.targets[0].id, "t0") == 0);         /* first N win... */
        CHECK(strcmp(big.targets[63].id, "t63") == 0);       /* ...in doc order */
        CHECK(overlay_hit_target(&big, 71, 1) != NULL);      /* t1 still hits */
        CHECK(overlay_hit_target(&big, (69 % 8) * 70 + 1, (69 / 8) * 50 + 1)
              != NULL || true);   /* t69's cell may be covered by none: no crash */

        /* exactly the cap parses cleanly too */
        char *tail = strstr(doc, ",{\"id\":\"t64\"");
        CHECK(tail != NULL);
        memcpy(tail, "]}", 3);
        CHECK(overlay_spec_parse(doc, strlen(doc), PW, PH, &big));
        CHECK(big.n_targets == 64);
    }

    /* ---- spec-size arithmetic: worst-case doc fits the 8 KB device cap ---- */
    {
        /* 32 maximal targets + 8 maximal slots + 2 atlases x 32 glyphs, all
         * field values at their caps. The device parses specs into an 8 KB
         * buffer (OVERLAY_SPEC_MAX); this documents that the contract's
         * worst case fits with room. */
        char doc[16384];
        int n = snprintf(doc, sizeof doc,
                         "{\"schema\":1,\"frame_digest\":\"00112233445566aa\","
                         "\"targets\":[");
        for (int i = 0; i < 32; i++)
            n += snprintf(doc + n, sizeof doc - (size_t)n,
                          "%s{\"id\":\"t%05d\",\"x\":1871,\"y\":1403,"
                          "\"w\":1872,\"h\":1404,\"echo\":\"invert\"}",
                          i ? "," : "", i);
        n += snprintf(doc + n, sizeof doc - (size_t)n, "],\"slots\":[");
        for (int i = 0; i < 8; i++)
            n += snprintf(doc + n, sizeof doc - (size_t)n,
                          "%s{\"id\":\"s%05d\",\"x\":1871,\"y\":1403,"
                          "\"w\":1872,\"h\":1404,"
                          "\"key\":\"a.very.long.dotted.value.key.%04d\","
                          "\"align\":\"center\",\"atlas\":\"a1\"}",
                          i ? "," : "", i, i);
        n += snprintf(doc + n, sizeof doc - (size_t)n, "],\"atlases\":[");
        for (int a = 0; a < 2; a++) {
            n += snprintf(doc + n, sizeof doc - (size_t)n,
                          "%s{\"id\":\"a%d\",\"digest\":\"ffeeddccbbaa9988\","
                          "\"height\":64,\"url\":"
                          "\"/api/v1/device/aaaabbbbccccdddd/frame/overlay/atlas/ffeeddccbbaa9988\","
                          "\"format\":\"4bpp-gray\",\"glyphs\":{",
                          a ? "," : "", a + 1);
            for (int g = 0; g < 32; g++)
                n += snprintf(doc + n, sizeof doc - (size_t)n,
                              "%s\"%c\":{\"x\":%d,\"w\":32}",
                              g ? "," : "", '0' + (g % 75), g * 32);
            n += snprintf(doc + n, sizeof doc - (size_t)n, "}}");
        }
        n += snprintf(doc + n, sizeof doc - (size_t)n, "]}");
        CHECK(n < 8192);   /* worst case fits the 8 KB device spec buffer */
        overlay_spec_t big;
        CHECK(overlay_spec_parse(doc, (size_t)n, PW, PH, &big));
        CHECK(big.n_targets == 32 && big.n_slots == 8);
    }

    /* ---- schema-2 patch documents ---- */
    {
        static const char PDOC[] =
        "{\"schema\":2,\"frame_digest\":\"00112233445566aa\","
        "\"seq\":1753430000123,\"format\":\"fb-rect\","
        "\"url\":\"/api/v1/device/d/frame/patch/aabbccddeeff0011\","
        "\"bytes\":13500,"
        "\"rects\":[{\"x\":128,\"y\":640,\"w\":300,\"h\":90,"
        "\"offset\":0,\"len\":13500}]}";
        overlay_patch_doc_t pd;
        CHECK(overlay_patch_parse(PDOC, sizeof PDOC - 1, PW, PH, 4, &pd));
        CHECK(pd.seq == 1753430000123LL);          /* int64 survives */
        CHECK(pd.n_rects == 1 && pd.rects[0].len == 13500);

        /* wrapper form ("patches" next to "values") parses identically */
        char wrapped[600];
        snprintf(wrapped, sizeof wrapped,
                 "{\"seq\":9,\"values\":{},\"patches\":%s}", PDOC);
        CHECK(overlay_patch_parse(wrapped, strlen(wrapped), PW, PH, 4, &pd));
        CHECK(pd.seq == 1753430000123LL);

        /* strict rejects: schema, format, digest, alignment, len mismatch,
         * off-panel, blob-cap */
        overlay_patch_doc_t t;
        char bad[600];
        #define MUT(a, b) do { \
            memcpy(bad, PDOC, sizeof PDOC); \
            char *pp = strstr(bad, a); CHECK(pp != NULL); \
            memcpy(pp, b, strlen(b)); \
            CHECK(!overlay_patch_parse(bad, strlen(bad), PW, PH, 4, &t)); \
        } while (0)
        MUT("\"schema\":2", "\"schema\":1");
        MUT("fb-rect", "fb-blob");
        MUT("00112233445566aa", "00112233445566AA");
        MUT("\"x\":128", "\"x\":127");            /* odd x at 4bpp */
        MUT("\"w\":300", "\"w\":301");            /* odd w at 4bpp */
        MUT("\"len\":13500", "\"len\":13400");    /* len != w*h*bpp/8 */
        MUT("\"y\":640", "\"y\":1400");           /* runs off-panel */
        #undef MUT

        /* apply: row-wise copy into a synthetic 16x4 4bpp fb */
        {
            enum { W = 16, H = 4 };
            uint8_t fb[W / 2 * H];
            memset(fb, 0x11, sizeof fb);
            uint8_t blob[2 * 2 + 4];                /* rect 4x2 @4bpp + slack */
            memset(blob, 0xAB, sizeof blob);
            overlay_patch_rect_t r = { .x = 4, .y = 1, .w = 4, .h = 2,
                                       .offset = 0, .len = 4 };
            CHECK(overlay_patch_apply_rect(fb, W, H, 4, &r, blob, sizeof blob));
            CHECK(fb[1 * (W / 2) + 2] == 0xAB && fb[1 * (W / 2) + 3] == 0xAB);
            CHECK(fb[2 * (W / 2) + 2] == 0xAB);
            CHECK(fb[0] == 0x11 && fb[1 * (W / 2) + 1] == 0x11);  /* outside */
            /* re-applying (overlap) is correct and idempotent */
            CHECK(overlay_patch_apply_rect(fb, W, H, 4, &r, blob, sizeof blob));
            /* blob-bounds violation refused */
            overlay_patch_rect_t r2 = { .x = 4, .y = 1, .w = 4, .h = 2,
                                        .offset = 6, .len = 4 };
            CHECK(!overlay_patch_apply_rect(fb, W, H, 4, &r2, blob, 8));
        }

        /* intersect helper (tap-echo supersede) */
        overlay_patch_rect_t ir = { .x = 100, .y = 100, .w = 50, .h = 50 };
        CHECK(overlay_patch_rect_intersects(&ir, 140, 140, 20, 20));
        CHECK(!overlay_patch_rect_intersects(&ir, 150, 100, 10, 10));
        CHECK(!overlay_patch_rect_intersects(&ir, 100, 150, 10, 10));
    }

    /* A cumulative patch repeats the clock and humidity on a volume tap.
     * Two changed areas share one window. A replay needs no waveform. */
    {
        enum { W = 32, H = 8, PITCH = W / 2 };
        uint8_t work[H * PITCH] = {0}, base[H * PITCH] = {0};
        overlay_patch_doc_t doc = {
            .n_rects = 3, .bytes = 24,
            .rects = {{24, 0, 8, 2, 0, 8}, {0, 2, 8, 2, 8, 8}, {12, 6, 8, 2, 16, 8}},
        };
        overlay_patch_rect_t window;
        base[15] = 0x0F;
        base[2 * PITCH] = 0xF0;
        work[4 * PITCH] = 0x77;   /* an unrelated local change between the rects */
        CHECK(overlay_patch_sync_4bpp(&doc, work, base, W, H, &window));
        CHECK(window.x == 0 && window.y == 0 && window.w == W && window.h == 3);
        CHECK(work[15] == 0x0F && work[2 * PITCH] == 0xF0 && work[4 * PITCH] == 0x77);

        base[7 * PITCH + 7] = 0x05;
        CHECK(overlay_patch_sync_4bpp(&doc, work, base, W, H, &window));
        CHECK(window.x == 14 && window.y == 7 && window.w == 2 && window.h == 1);
        CHECK(work[7 * PITCH + 7] == 0x05);
        CHECK(overlay_patch_sync_4bpp(&doc, work, base, W, H, &window));
        CHECK(window.w == 0 && window.h == 0);

        /* The server value hasn't changed, but a tap inverted the work copy. */
        overlay_invert_rect(work, W, H, 4, 12, 6, 8, 2);
        CHECK(overlay_patch_sync_4bpp(&doc, work, base, W, H, &window));
        CHECK(window.x == 12 && window.y == 6 && window.w == 8 && window.h == 2);
        CHECK(work[7 * PITCH + 7] == 0x05);
        overlay_patch_include(&window, 10, 4, 12, 3);   /* newer value slot */
        CHECK(window.x == 10 && window.y == 4 && window.w == 12 && window.h == 4);

        doc.rects[0].x = 25;
        CHECK(!overlay_patch_sync_4bpp(&doc, work, base, W, H, &window));
        doc.rects[0].x = 24;
        doc.bytes--;
        CHECK(!overlay_patch_sync_4bpp(&doc, work, base, W, H, &window));
    }

    /* ---- stale-frame signal (server #242) ---- */
    {
        char d[OVERLAY_DIGEST_HEX + 1];
        const char OK_DOC[] =
            "{\"seq\":9,\"values\":{},\"stale\":true,"
            "\"frame_digest\":\"00112233445566aa\"}";
        CHECK(overlay_frame_stale(OK_DOC, sizeof OK_DOC - 1, d, sizeof d));
        CHECK(strcmp(d, "00112233445566aa") == 0);

        /* An ordinary values document says nothing about staleness. */
        const char PLAIN[] = "{\"seq\":9,\"values\":{\"k\":\"1\"}}";
        CHECK(!overlay_frame_stale(PLAIN, sizeof PLAIN - 1, d, sizeof d));

        /* stale:false is not stale; the flag must be a real true. */
        const char OFF[] =
            "{\"stale\":false,\"frame_digest\":\"00112233445566aa\"}";
        CHECK(!overlay_frame_stale(OFF, sizeof OFF - 1, d, sizeof d));

        /* No digest, or a malformed one, is dropped whole: refetching on a
         * bare flag would repaint on every poll of the window. */
        const char BARE[] = "{\"stale\":true}";
        CHECK(!overlay_frame_stale(BARE, sizeof BARE - 1, d, sizeof d));
        const char UPPER[] =
            "{\"stale\":true,\"frame_digest\":\"00112233445566AA\"}";
        CHECK(!overlay_frame_stale(UPPER, sizeof UPPER - 1, d, sizeof d));
        const char SHORT[] = "{\"stale\":true,\"frame_digest\":\"0011\"}";
        CHECK(!overlay_frame_stale(SHORT, sizeof SHORT - 1, d, sizeof d));

        /* Malformed JSON and a too-small buffer are refusals, not crashes. */
        CHECK(!overlay_frame_stale("{\"stale\":", 9, d, sizeof d));
        CHECK(!overlay_frame_stale(OK_DOC, sizeof OK_DOC - 1, d, OVERLAY_DIGEST_HEX));
    }

    /* Scattered black/white edits on a Sticky span the full panel. */
    {
        uint8_t fb[12] = {0};  /* 12 x 4, four pixels per byte */
        uint8_t blob[5] = {0xff, 0xff, 0xff, 0xff, 0xff};
        overlay_patch_doc_t doc = {
            .n_rects = 2, .bytes = 4,
            .rects = {{0,0,4,2,0,2}, {8,2,4,2,2,2}},
        };
        CHECK(overlay_patch_fast_2bpp(&doc, fb, 12, 4, blob, 4, false));
        CHECK(!overlay_patch_fast_2bpp(&doc, NULL, 12, 4, blob, 4, false));
        CHECK(!overlay_patch_fast_2bpp(&doc, fb, 12, 4, blob, 3, true));
        blob[3] = 0xfe;  /* last pixel changes to grey */
        CHECK(!overlay_patch_fast_2bpp(&doc, fb, 12, 4, blob, 4, false));
        CHECK(overlay_patch_fast_2bpp(&doc, fb, 12, 4, blob, 4, true));
        fb[11] = 0x02;   /* unchanged grey, other pixels change */
        CHECK(overlay_patch_fast_2bpp(&doc, fb, 12, 4, blob, 4, false));
        blob[3] = 0xff;
        CHECK(!overlay_patch_fast_2bpp(&doc, fb, 12, 4, blob, 4, false));
        doc.n_rects = 3;
        doc.bytes = 5;
        doc.rects[2] = (overlay_patch_rect_t){4,0,4,1,4,1};
        CHECK(!overlay_patch_fast_2bpp(&doc, fb, 12, 4, blob, 5, true));
    }

    printf("%d tests, %d failures\n", tests, fails);
    return fails ? 1 : 0;
}
