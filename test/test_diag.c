#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "diag.h"

static diag_state_t fresh(uint32_t seed)
{
    diag_state_t s;
    memset(&s, 0xC3, sizeof s);   /* power-on garbage */
    diag_boot(&s, DIAG_RESET_NONE, seed, 0);
    return s;
}

static void test_power_on_starts_clean_with_seeded_ids(void)
{
    diag_state_t s = fresh(1000);
    assert(s.magic == DIAG_MAGIC && s.next_id == 1000);
    assert(!diag_get(&s, NULL));
}

static void test_abnormal_reset_latches_on_boot(void)
{
    diag_state_t s;
    memset(&s, 0, sizeof s);
    diag_boot(&s, DIAG_RESET_BROWNOUT, 500, 1790000000u);
    diag_report_t r;
    assert(diag_get(&s, &r));
    assert(r.id == 500 && r.reset == DIAG_RESET_BROWNOUT);
    assert(r.paint == DIAG_PAINT_NONE && r.at == 1790000000u);
}

static void test_paint_latch_reports_once_per_change(void)
{
    diag_state_t s = fresh(7);
    assert(diag_latch_paint(&s, DIAG_PAINT_READY_TIMEOUT, 0));
    /* A wait loop timing out on every command: no further changes. */
    assert(!diag_latch_paint(&s, DIAG_PAINT_READY_TIMEOUT, 5));
    /* The first failure of a report is the one it keeps. */
    assert(!diag_latch_paint(&s, DIAG_PAINT_REFRESH_TIMEOUT, 6));
    assert(!diag_latch_paint(&s, DIAG_PAINT_NONE, 6));
    diag_report_t r;
    assert(diag_get(&s, &r));
    assert(r.id == 7 && r.paint == DIAG_PAINT_READY_TIMEOUT && r.reset == DIAG_RESET_NONE);
    /* Clock unknown at the latch, known later: the later time fills in. */
    assert(r.at == 5);
}

static void test_clear_needs_the_delivered_id(void)
{
    diag_state_t s = fresh(41);
    diag_latch_paint(&s, DIAG_PAINT_INIT_FAILED, 100);
    diag_clear(&s, 40);
    assert(diag_get(&s, NULL));
    diag_clear(&s, 41);
    assert(!diag_get(&s, NULL));

    /* The next failure is a new report with a new id. */
    diag_latch_paint(&s, DIAG_PAINT_REFRESH_TIMEOUT, 200);
    diag_report_t r;
    assert(diag_get(&s, &r));
    assert(r.id == 42 && r.paint == DIAG_PAINT_REFRESH_TIMEOUT && r.at == 200);
}

static void test_report_survives_reboots_until_delivered(void)
{
    diag_state_t s = fresh(9);
    diag_latch_paint(&s, DIAG_PAINT_REFRESH_TIMEOUT, 300);

    /* Deep-sleep wake: kept as is. */
    diag_boot(&s, DIAG_RESET_NONE, 12345, 400);
    diag_report_t r;
    assert(diag_get(&s, &r) && r.id == 9 && r.at == 300);

    /* A brownout before it was delivered joins the same report. */
    diag_boot(&s, DIAG_RESET_BROWNOUT, 12345, 500);
    assert(diag_get(&s, &r));
    assert(r.id == 9 && r.paint == DIAG_PAINT_REFRESH_TIMEOUT);
    assert(r.reset == DIAG_RESET_BROWNOUT && r.at == 300);

    diag_clear(&s, 9);
    diag_boot(&s, DIAG_RESET_WATCHDOG, 12345, 600);
    assert(diag_get(&s, &r) && r.id == 10 && r.reset == DIAG_RESET_WATCHDOG);
    assert(r.paint == DIAG_PAINT_NONE);
}

static void test_corrupt_fields_restart_the_state(void)
{
    diag_state_t s = fresh(3);
    diag_latch_paint(&s, DIAG_PAINT_INIT_FAILED, 1);
    s.paint = 9;
    assert(!diag_get(&s, NULL));
    diag_boot(&s, DIAG_RESET_NONE, 77, 0);
    assert(!diag_get(&s, NULL) && s.next_id == 77);
}

static void test_contract_names(void)
{
    assert(strcmp(diag_paint_name(DIAG_PAINT_INIT_FAILED), "init_failed") == 0);
    assert(strcmp(diag_paint_name(DIAG_PAINT_READY_TIMEOUT), "ready_timeout") == 0);
    assert(strcmp(diag_paint_name(DIAG_PAINT_REFRESH_TIMEOUT), "refresh_timeout") == 0);
    assert(diag_paint_name(DIAG_PAINT_NONE) == NULL);
    assert(strcmp(diag_reset_name(DIAG_RESET_BROWNOUT), "brownout") == 0);
    assert(strcmp(diag_reset_name(DIAG_RESET_PANIC), "panic") == 0);
    assert(strcmp(diag_reset_name(DIAG_RESET_WATCHDOG), "watchdog") == 0);
    assert(diag_reset_name(DIAG_RESET_NONE) == NULL);
}

static diag_memory_t some_memory(void)
{
    diag_memory_t m = { .free = 6000000, .least = 1048576, .internal_free = 61234,
                        .internal_largest = 30720, .psram_free = 5900000,
                        .psram_largest = 1900000 };
    return m;
}

static void test_restart_note_survives_the_restart_until_delivered(void)
{
    diag_restart_t r;
    memset(&r, 0xC3, sizeof r);   /* power-on garbage */
    diag_restart_boot(&r, true);
    assert(!diag_restart_get(&r, NULL));

    diag_memory_t m = some_memory();
    diag_restart_note(&r, 4242, 1790000000u, &m, true);
    /* The software restart that follows keeps it. */
    diag_restart_boot(&r, false);
    diag_restart_t got;
    assert(diag_restart_get(&r, &got));
    assert(got.id == 4242 && got.at == 1790000000u && got.has_psram == 1);
    assert(got.memory.free == 6000000 && got.memory.least == 1048576);
    assert(got.memory.internal_free == 61234 && got.memory.internal_largest == 30720);
    assert(got.memory.psram_free == 5900000 && got.memory.psram_largest == 1900000);

    /* Not delivered yet: a later boot (a wake, a crash) still has it. */
    diag_restart_boot(&r, false);
    assert(diag_restart_get(&r, NULL));
    /* Only the id that was sent clears it. */
    diag_restart_clear(&r, 4241);
    assert(diag_restart_get(&r, NULL));
    diag_restart_clear(&r, 4242);
    assert(!diag_restart_get(&r, NULL));
    diag_restart_boot(&r, false);
    assert(!diag_restart_get(&r, NULL));
}

static void test_restart_note_is_dropped_by_power_on_and_corruption(void)
{
    diag_restart_t r;
    diag_memory_t m = some_memory();
    diag_restart_note(&r, 1, 0, &m, true);
    diag_restart_boot(&r, true);
    assert(!diag_restart_get(&r, NULL));

    diag_restart_note(&r, 2, 0, &m, true);
    r.pending = 7;
    assert(!diag_restart_get(&r, NULL));
    diag_restart_boot(&r, false);
    assert(!diag_restart_get(&r, NULL) && r.magic == 0);
}

static void test_restart_note_without_psram_and_a_newer_note(void)
{
    diag_restart_t r;
    memset(&r, 0, sizeof r);
    diag_memory_t m = some_memory();
    diag_restart_note(&r, 10, 5, &m, false);
    diag_restart_t got;
    assert(diag_restart_get(&r, &got));
    assert(got.has_psram == 0 && got.memory.psram_free == 0 && got.memory.psram_largest == 0);
    assert(got.memory.internal_free == 61234);
    /* A second restart before the first was delivered: the newest is kept. */
    m.free = 123;
    diag_restart_note(&r, 11, 6, &m, true);
    assert(diag_restart_get(&r, &got) && got.id == 11 && got.memory.free == 123);
    diag_restart_clear(&r, 10);
    assert(diag_restart_get(&r, NULL));
}

int main(void)
{
    test_power_on_starts_clean_with_seeded_ids();
    test_abnormal_reset_latches_on_boot();
    test_paint_latch_reports_once_per_change();
    test_clear_needs_the_delivered_id();
    test_report_survives_reboots_until_delivered();
    test_corrupt_fields_restart_the_state();
    test_contract_names();
    test_restart_note_survives_the_restart_until_delivered();
    test_restart_note_is_dropped_by_power_on_and_corruption();
    test_restart_note_without_psram_and_a_newer_note();
    puts("diag: all tests passed");
    return 0;
}
