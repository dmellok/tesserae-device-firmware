/* Host tests for the custom-waveform decision logic (src/waveform.c).
 *
 *   sh tools/test_waveform.sh
 *
 * Every case here is a way for the device and the server to disagree about
 * what is on the glass or which waveform set is live. Each must end on the
 * stock waveform.
 */
#include <stdio.h>
#include <string.h>

#include "waveform.h"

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

#define FULL                                                                 \
    "{\"schema\":1,\"mode\":\"fast_full\",\"table\":\"00112233445566aa\","   \
    "\"base_set\":\"f1814b0932eed55a\",\"table_url\":\"/api/v1/device/d/waveform/table/00112233445566aa\"," \
    "\"pwr\":\"3f002a343450\",\"vdcs\":30,\"budget\":10}"

#define PARTIAL                                                              \
    "{\"schema\":1,\"mode\":\"partial\",\"table\":\"00112233445566aa\","     \
    "\"base_set\":\"f1814b0932eed55a\",\"table_url\":\"/t\","                \
    "\"pwr\":\"3F002A343450\",\"vdcs\":30,\"budget\":10,"                    \
    "\"frame_url\":\"/f\",\"over\":\"aaaabbbbccccdddd\"}"

static bool parse(const char *json, wf_offer_t *o) { return wf_offer_parse(json, strlen(json), o); }

static wf_state_t good_state(void)
{
    wf_state_t st = { .have_set = true, .have_temp = true, .temp_x2 = 44, .count = 0 };
    strcpy(st.set, "f1814b0932eed55a");
    strcpy(st.glass, "aaaabbbbccccdddd");
    return st;
}

int main(void)
{
    wf_offer_t o;

    /* ---- parsing ---- */
    CHECK(parse(FULL, &o));
    CHECK(o.mode == WF_MODE_FAST_FULL);
    CHECK(strcmp(o.table, "00112233445566aa") == 0);
    CHECK(strcmp(o.base_set, "f1814b0932eed55a") == 0);
    CHECK(o.pwr[0] == 0x3f && o.pwr[1] == 0x00 && o.pwr[2] == 0x2a && o.pwr[5] == 0x50);
    CHECK(o.vdcs == 30 && o.budget == 10);
    CHECK(o.frame_url[0] == '\0' && o.over[0] == '\0');

    CHECK(parse(PARTIAL, &o));
    CHECK(o.mode == WF_MODE_PARTIAL);
    CHECK(o.pwr[2] == 0x2a);                       /* upper-case hex is fine */
    CHECK(strcmp(o.over, "aaaabbbbccccdddd") == 0);

    static const char *const bad[] = {
        "",
        "[]",
        "{\"schema\":2,\"mode\":\"fast_full\"}",
        /* unknown mode */
        "{\"schema\":1,\"mode\":\"turbo\",\"table\":\"00112233445566aa\",\"base_set\":\"f1814b0932eed55a\",\"table_url\":\"/t\",\"pwr\":\"3f002a343450\",\"vdcs\":30,\"budget\":10}",
        /* digest too short */
        "{\"schema\":1,\"mode\":\"fast_full\",\"table\":\"0011\",\"base_set\":\"f1814b0932eed55a\",\"table_url\":\"/t\",\"pwr\":\"3f002a343450\",\"vdcs\":30,\"budget\":10}",
        /* digest not hex */
        "{\"schema\":1,\"mode\":\"fast_full\",\"table\":\"zz112233445566aa\",\"base_set\":\"f1814b0932eed55a\",\"table_url\":\"/t\",\"pwr\":\"3f002a343450\",\"vdcs\":30,\"budget\":10}",
        /* PWR five bytes */
        "{\"schema\":1,\"mode\":\"fast_full\",\"table\":\"00112233445566aa\",\"base_set\":\"f1814b0932eed55a\",\"table_url\":\"/t\",\"pwr\":\"3f002a3434\",\"vdcs\":30,\"budget\":10}",
        /* PWR not hex */
        "{\"schema\":1,\"mode\":\"fast_full\",\"table\":\"00112233445566aa\",\"base_set\":\"f1814b0932eed55a\",\"table_url\":\"/t\",\"pwr\":\"3f002a3434zz\",\"vdcs\":30,\"budget\":10}",
        /* VDCS out of a byte */
        "{\"schema\":1,\"mode\":\"fast_full\",\"table\":\"00112233445566aa\",\"base_set\":\"f1814b0932eed55a\",\"table_url\":\"/t\",\"pwr\":\"3f002a343450\",\"vdcs\":300,\"budget\":10}",
        /* budget zero */
        "{\"schema\":1,\"mode\":\"fast_full\",\"table\":\"00112233445566aa\",\"base_set\":\"f1814b0932eed55a\",\"table_url\":\"/t\",\"pwr\":\"3f002a343450\",\"vdcs\":30,\"budget\":0}",
        /* no table URL */
        "{\"schema\":1,\"mode\":\"fast_full\",\"table\":\"00112233445566aa\",\"base_set\":\"f1814b0932eed55a\",\"pwr\":\"3f002a343450\",\"vdcs\":30,\"budget\":10}",
        /* partial without the image it edits */
        "{\"schema\":1,\"mode\":\"partial\",\"table\":\"00112233445566aa\",\"base_set\":\"f1814b0932eed55a\",\"table_url\":\"/t\",\"pwr\":\"3f002a343450\",\"vdcs\":30,\"budget\":10,\"frame_url\":\"/f\"}",
        /* partial without its frame */
        "{\"schema\":1,\"mode\":\"partial\",\"table\":\"00112233445566aa\",\"base_set\":\"f1814b0932eed55a\",\"table_url\":\"/t\",\"pwr\":\"3f002a343450\",\"vdcs\":30,\"budget\":10,\"over\":\"aaaabbbbccccdddd\"}",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        memset(&o, 0x5a, sizeof o);
        CHECK(!parse(bad[i], &o));
        CHECK(o.mode == WF_MODE_NONE && o.table[0] == '\0');   /* zeroed on failure */
    }
    CHECK(!wf_offer_parse(NULL, 0, &o));

    /* ---- the decision ---- */
    wf_offer_t full, part, none;
    CHECK(parse(FULL, &full) && parse(PARTIAL, &part));
    memset(&none, 0, sizeof none);
    wf_state_t st = good_state();

    CHECK(wf_decide(&full, &st) == WF_USE);
    CHECK(wf_decide(&part, &st) == WF_USE);
    CHECK(wf_decide(&none, &st) == WF_STOCK_NO_OFFER);
    CHECK(wf_decide(NULL, &st) == WF_STOCK_NO_OFFER);

    st = good_state(); st.have_set = false;
    CHECK(wf_decide(&full, &st) == WF_STOCK_NO_SET);

    /* the panel moved to another temperature band: another stock set is live */
    st = good_state(); strcpy(st.set, "0000000000000000");
    CHECK(wf_decide(&full, &st) == WF_STOCK_SET_MISMATCH);

    st = good_state(); st.have_temp = false;
    CHECK(wf_decide(&full, &st) == WF_STOCK_TEMPERATURE);
    st = good_state(); st.temp_x2 = 39;             /* 19.5 C */
    CHECK(wf_decide(&full, &st) == WF_STOCK_TEMPERATURE);
    st.temp_x2 = 40;                                /* 20.0 C */
    CHECK(wf_decide(&full, &st) == WF_USE);
    st.temp_x2 = 60;                                /* 30.0 C */
    CHECK(wf_decide(&full, &st) == WF_USE);
    st.temp_x2 = 61;
    CHECK(wf_decide(&full, &st) == WF_STOCK_TEMPERATURE);

    /* the budget, and the cap a server cannot raise */
    st = good_state(); st.count = 9;
    CHECK(wf_decide(&full, &st) == WF_USE);
    st.count = 10;
    CHECK(wf_decide(&full, &st) == WF_STOCK_BUDGET);
    wf_offer_t greedy = full; greedy.budget = 1000;
    st.count = WF_BUDGET_CAP - 1;
    CHECK(wf_decide(&greedy, &st) == WF_USE);
    st.count = WF_BUDGET_CAP;
    CHECK(wf_decide(&greedy, &st) == WF_STOCK_BUDGET);
    wf_offer_t tight = full; tight.budget = 3;
    st.count = 3;
    CHECK(wf_decide(&tight, &st) == WF_STOCK_BUDGET);

    /* a custom refresh that did not finish outranks everything else */
    st = good_state(); st.dirty = true;
    CHECK(wf_decide(&full, &st) == WF_STOCK_DIRTY);
    CHECK(wf_decide(&part, &st) == WF_STOCK_DIRTY);

    /* a partial edits one particular image; a full refresh does not care */
    st = good_state(); strcpy(st.glass, "1111222233334444");
    CHECK(wf_decide(&part, &st) == WF_STOCK_GLASS);
    CHECK(wf_decide(&full, &st) == WF_USE);
    st.glass[0] = '\0';
    CHECK(wf_decide(&part, &st) == WF_STOCK_GLASS);
    CHECK(wf_decide(&full, &st) == WF_USE);

    /* ---- temperature register ---- */
    CHECK(wf_temp_x2((const uint8_t[]){0x16, 0x00}) == 44);    /* 22.0 */
    CHECK(wf_temp_x2((const uint8_t[]){0x15, 0x80}) == 43);    /* 21.5 */
    CHECK(wf_temp_x2((const uint8_t[]){0xFB, 0x00}) == -10);   /* -5.0 */
    CHECK(wf_temp_x2((const uint8_t[]){0x00, 0x00}) == 0);

    CHECK(strcmp(wf_decision_name(WF_USE), "custom") == 0);
    CHECK(strcmp(wf_decision_name(WF_STOCK_BUDGET), "budget") == 0);

    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
